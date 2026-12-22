#!/bin/sh
# Copyright © Unbroken AB
# SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

# Repair interrupted dpkg work before checking dependencies. Mark installed packages and providers as manual where needed so
# automatic removal keeps them.

set -e
export DEBIAN_FRONTEND=noninteractive
export NEEDRESTART_MODE=l

# apt fails immediately on a held lock by default. Its lock timeout does not cover the apt-get update list lock, so retry that lock separately.
UpdateIndexes() (
	Attempt=0
	while ! Output="$(apt-get -o DPkg::Lock::Timeout=600 update -qq 2>&1)"; do
		Attempt=$((Attempt + 1))
		case "$Output" in
			*/var/lib/apt/lists/lock*) ;;
			*) printf '%s\n' "$Output" >&2; exit 1;;
		esac
		if [ $Attempt -ge 60 ]; then
			printf '%s\n' "$Output" >&2
			exit 1
		fi
		sleep 10
	done
)

# Check dpkg's numbered journal entries as well as its audit output. apt-get can refuse a package operation even when dpkg reports a
# clean audit. Retry configuration lock failures, using the C locale so the script can recognize the lock message.
Attempt=0
Repair=
while [ -n "$(dpkg --audit 2>&1)" ] || ls -A /var/lib/dpkg/updates 2>/dev/null | grep -qx '[0-9][0-9]*'; do
	Repair=1
	if Output="$(LC_ALL=C dpkg --force-confdef --force-confold --configure -a </dev/null 2>&1)"; then
		printf '%s\n' "$Output"
		break
	fi
	case "$Output" in
		*"locked by "*) ;;
		*) printf '%s\n' "$Output" >&2; break;;
	esac
	Attempt=$((Attempt + 1))
	if [ $Attempt -ge 60 ]; then
		printf '%s\n' "$Output" >&2
		exit 1
	fi
	sleep 10
done

# apt-get -f install also runs when the configuration fails, as for a package whose dependency the ended run hadn't unpacked yet, which apt-get
# installs. When it fails, as on indexes that name versions the mirror no longer has, the indexes are updated and the repair runs once more. The
# repair is the one of apt and dpkg alone: a state that they don't repair, as a package that dpkg left half-installed in an unpack, is left to the
# administrator.
Fix="apt-get -o DPkg::Lock::Timeout=600 -o Dpkg::Options::=--force-confdef -o Dpkg::Options::=--force-confold -f install -y -qq --no-remove"
if [ -n "$Repair" ] && ! $Fix </dev/null; then
	UpdateIndexes
	$Fix </dev/null
fi

# List the names that each installed package satisfies, with the name that apt-mark uses for the package. The second status character identifies
# installed packages. A qualified package name matches its installed architecture, with all packages also matching the native architecture. A bare
# name, real or virtual, matches native, all or Multi-Arch: foreign packages, as a bare dependency does. A virtual name can also be qualified with
# the provider's architecture, using the native architecture for all providers.
Installed="$(
	dpkg-query -W -f='${db:Status-Abbrev}${Architecture}|${Multi-Arch}|${Package}|${Provides}\n' | grep '^.i ' | cut -c4- | awk -v Native="$(dpkg --print-architecture)" '
		BEGIN { FS = "|" }
		{
			Package = ($1 == Native || $1 == "all") ? $3 : ($3 ":" $1);
			print $3 ":" $1 " " Package;
			if ($1 == "all")
				print $3 ":" Native " " Package;
			Bare = ($1 == Native || $1 == "all" || $2 == "foreign");
			if (Bare)
				print $3 " " Package;
			Count = split($4, Provides, ",");
			for (i = 1; i <= Count; ++i) {
				Name = Provides[i];
				sub(/\(.*/, "", Name);
				gsub(/ /, "", Name);
				if (Name != "") {
					if (Bare)
						print Name " " Package;
					print Name ":" ($1 == "all" ? Native : $1) " " Package;
				}
			}
		}
	'
)"
Missing=
Satisfying=
for Package in "$@"; do
	Providers="$(printf '%s\n' "$Installed" | awk -v Name="$Package" '$1 == Name { print $2 }')"
	if [ -z "$Providers" ]; then
		Missing="$Missing $Package"
	else
		Satisfying="$Satisfying $Providers"
	fi
done

# Mark installed packages and providers of virtual names as manual so autoremove keeps them. A failed mark only warns. Automatic patching in the
# same AppManager, which runs autoremove, waits for these installations, so only another apt run, like an administrator's or the host's patching
# while a Local agent installs, can remove a package between the query and the mark.
Automatic=
if [ -n "$Satisfying" ]; then
	Automatic="$(apt-mark showauto $Satisfying 2>/dev/null || true)"
fi
if [ -n "$Automatic" ] && ! apt-mark manual $Automatic >/dev/null; then
	echo "Failed to mark $Automatic as installed manually, so apt-get autoremove can remove them" >&2
fi

if [ -z "$Missing" ]; then
	exit 0
fi
UpdateIndexes

# Check missing names and architectures explicitly because apt-get can interpret an unknown name as a pattern. Declarations qualify a name only with
# a concrete architecture that the package exists for, not with an alias like native. A bare name means the package of the native architecture, or
# one that is Multi-Arch: foreign: a package that exists only for another architecture is declared with that architecture.
Architectures="$(dpkg --print-architecture; dpkg --print-foreign-architectures)"
for Package in $Missing; do
	Name="$(printf '%s\n' "$Package" | cut -d: -f1)"
	Architecture="$(printf '%s\n' "$Package" | cut -s -d: -f2-)"
	if [ "$Name" != "$Package" ] && ! printf '%s\n' all $Architectures | grep -Fxq -- "$Architecture"; then
		echo "dpkg has no architecture named $Architecture for $Name" >&2
		exit 1
	fi
	if ! apt-cache --all-names pkgnames "$Name" | grep -Fxq -- "$Name"; then
		echo "No package or virtual package is named $Name" >&2
		exit 1
	fi
done

# Use dpkg's default response to configuration prompts and keep the local file when there is no default.
apt-get -o DPkg::Lock::Timeout=600 -o Dpkg::Options::=--force-confdef -o Dpkg::Options::=--force-confold install -y -qq --no-install-recommends --no-remove $Missing
