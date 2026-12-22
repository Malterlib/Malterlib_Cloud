#!/bin/sh
# Copyright © Unbroken AB
# SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

# Install the requested Homebrew formulae if any are missing. Formulae must support a normal brew install. If a third-party tap is stale,
# the administrator may need to refresh it before Homebrew can find a newer formula.

set -e
BrewExecutable="$(command -v brew || true)"
if [ -z "$BrewExecutable" ]; then
	for Candidate in /opt/homebrew/bin/brew /usr/local/bin/brew; do
		if [ -x "$Candidate" ]; then
			BrewExecutable="$Candidate"
			break
		fi
	done
fi
if [ -z "$BrewExecutable" ]; then
	echo "Homebrew is not installed" >&2
	exit 1
fi

# Homebrew refuses root. A root AppManager runs it as the owner of the brew executable. Keep Homebrew from updating itself or upgrading the declared
# formulae that are installed, which other applications and the administrator use. Installing a missing formula can still upgrade the installed
# formulae it depends on, and Homebrew then upgrades or reinstalls their dependents, as for any brew install.
if [ "$(id -u)" = "0" ]; then
	BrewUser="$(stat -L -f %Su "$BrewExecutable")"
	RunWithBrewSettings() {
		sudo -u "$BrewUser" -H env HOMEBREW_NO_AUTO_UPDATE=1 HOMEBREW_NO_INSTALL_UPGRADE=1 "$@"
	}
else
	RunWithBrewSettings() {
		env HOMEBREW_NO_AUTO_UPDATE=1 HOMEBREW_NO_INSTALL_UPGRADE=1 "$@"
	}
fi

# The check matches formulae by name: the administrator doesn't install a formula of the same name from another tap. A formula counts as installed
# when it lists a version: an interrupted install can leave its directory without one, which Homebrew lists as the name and a space. Formulae that are
# present count as installed, also one that another formula installed as its dependency and an install that brew was stopped in: administrators don't
# remove declared formulae and finish installs they interrupt. A present formula isn't marked as installed on request, so once no formula depends on
# it brew autoremove, or the cleanup that a later brew install runs, can remove it; administrators keep declared formulae installed, and the next
# AppManager start installs a removed one again.
if Listed="$(RunWithBrewSettings "$BrewExecutable" list --versions "$@" 2>/dev/null)" && ! printf '%s\n' "$Listed" | grep -qvE '^[^ ]+ +[^ ]'; then
	exit 0
fi

# An install refreshes the formula metadata, which can predate a formula that an application needs. brew install skips the installed formulae; a
# declared formula that the administrator unlinked or keeps at an older version can then be linked or upgraded, so administrators don't unlink or hold
# back declared formulae.
RunWithBrewSettings HOMEBREW_FORCE_API_AUTO_UPDATE=1 "$BrewExecutable" install "$@"
