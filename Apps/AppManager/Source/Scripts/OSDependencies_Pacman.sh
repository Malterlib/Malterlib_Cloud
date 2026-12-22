#!/bin/sh
# Copyright © Unbroken AB
# SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

# A declaration can stay cached while group membership changes. Declare a package explicitly if the application requires it.
# An interrupted pacman run can leave a database lock for the administrator to clear.

set -e

# pacman -T doesn't know package groups, which pacman -S installs, so a group is checked as its members in the sync databases. As pacman -S resolves
# its targets, a name that a sync package has names that package, also when a group has the name too. Before the first sync an image can lack those
# databases, and then the group counts as missing and is installed. Group members are checked with pacman -T too, so a package that provides the
# name of a member counts as it: administrators don't replace members of declared groups with other providers.
fTargets()
(
	for Name in "$@"; do
		if ! pacman -Si "$Name" >/dev/null 2>&1 && Members="$(pacman -Sgq "$Name" 2>/dev/null)" && [ -n "$Members" ]; then
			printf '%s\n' "$Members"
		else
			printf '%s\n' "$Name"
		fi
	done
)

# pacman -T also accepts a dependency that an installed package provides, like java-runtime, and lists the unsatisfied ones with exit code 127.
# Install only those: the sync databases don't have locally built packages, and a provided name would install a second provider. Arch images have
# pacman, which the identity selects, so exit code 127 is its report of unsatisfied dependencies. A declared package is a dependency like the others,
# so an installed provider satisfies it, as nodejs-lts-jod does nodejs: installing the package would conflict with the provider, and an administrator
# who installs a provider in place of a package chooses it for the applications that declare the package.
Missing="$(pacman -T $(fTargets "$@") || [ $? -eq 127 ])"
if [ -z "$Missing" ]; then
	exit 0
fi

# Arch does not support refreshing package databases without upgrading the system. The system upgrade refreshes the sync databases, which can give a
# group new members or drop ones that cached databases list, and can replace installed packages with ones that don't provide them, so it runs without
# targets, what is missing after it is installed in a second step, and then the dependencies are checked again. A declared name that the refreshed
# databases don't have fails the install after the system upgrade, which every install runs: a check before it would read the cached databases, which
# can lack new packages.
pacman -Syu --noconfirm
Missing="$(pacman -T $(fTargets "$@") || [ $? -eq 127 ])"
if [ -n "$Missing" ]; then
	pacman -S --noconfirm --needed $Missing
fi
if ! Missing="$(pacman -T $(fTargets "$@"))"; then
	echo "Dependencies that the installed packages don't provide: $Missing" >&2
	exit 1
fi
