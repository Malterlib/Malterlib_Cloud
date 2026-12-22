#!/bin/sh
# Copyright © Unbroken AB
# SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

# Check again under the package manager turn because another installation may have been running at the first check.
# The host monitor uses MalterlibDpkgRepairHadWork as a restart hint when it does not manage the kernel.
if [ -n "$(dpkg --audit 2>&1)" ] || ls -A /var/lib/dpkg/updates 2>/dev/null | grep -qx '[0-9][0-9]*'; then
	# Use the C locale so the retry can recognize dpkg lock errors.
	Attempt=0
	while ! Output="$(LC_ALL=C dpkg --force-confdef --force-confold --configure -a </dev/null 2>&1)"; do
		case "$Output" in
			*"locked by "*) ;;
			*) break;;
		esac
		Attempt=$((Attempt + 1))
		if [ $Attempt -ge 60 ]; then
			break
		fi
		sleep 10
	done
	printf '%s\n' "$Output"
	if [ $Attempt -lt 60 ] && [ -n "$Output" ]; then
		echo MalterlibDpkgRepairHadWork
	fi

	Fix() {
		FixOutput="$(LC_ALL=C apt-get -o DPkg::Lock::Timeout=600 -o Dpkg::Options::=--force-confdef -o Dpkg::Options::=--force-confold \
			-f install --yes --no-remove </dev/null 2>&1)"
		FixStatus=$?
		printf '%s\n' "$FixOutput"
		if [ $FixStatus -ne 0 ]; then
			printf '%s\n' "$FixOutput" | tail -n 20 >&2
		fi
		if printf '%s\n' "$FixOutput" | grep -q -e '^Unpacking ' -e '^Setting up '; then
			echo MalterlibDpkgRepairHadWork
		fi
		return $FixStatus
	}

	# Stale indexes can break dependency repair. Refresh them and retry the repair.
	# Retry package-list lock errors separately because apt-get update does not use the dpkg lock timeout.
	if ! Fix; then
		Attempt=0
		while ! Output="$(apt-get update </dev/null 2>&1)"; do
			Attempt=$((Attempt + 1))
			case "$Output" in
				*/var/lib/apt/lists/lock*) ;;
				*) printf '%s\n' "$Output" | tail -n 20 >&2; exit 1;;
			esac
			if [ $Attempt -ge 60 ]; then
				printf '%s\n' "$Output" | tail -n 20 >&2
				exit 1
			fi
			sleep 10
		done
		printf '%s\n' "$Output"
		Fix
	fi
fi
