#!/bin/sh
# Copyright © Unbroken AB
# SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

# Pipe a tar archive to the command run by SSH.
#
# Pass the source directory, a newline-separated list of relative file names and then the SSH arguments.

# Report a file that tar can't read
set -o pipefail

Directory="$1"
Files="$2"
shift 2

printf '%s\n' "$Files" | tar -cf - -C "$Directory" -T - | exec /usr/bin/ssh "$@"
