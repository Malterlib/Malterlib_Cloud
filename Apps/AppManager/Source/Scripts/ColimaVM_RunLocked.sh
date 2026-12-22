#!/bin/sh
# Copyright © Unbroken AB
# SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

# A guest script can survive its host client. Wait for its process group to exit before allowing new work on the same volume.

set -e
Lock="$1"
LockAttempts="$2"
LockSeconds="$3"
Script="$4"
shift 4

# A holder records itself only after it got the lock, so read the recorded holder again at every attempt.
exec 9>"$Lock"
LockWaited=0
while ! flock -n 9; do
	Previous="$(cat "$Lock.pid" 2>/dev/null || true)"
	if [ -n "$Previous" ] && [ "$(readlink "/proc/$Previous/fd/9" 2>/dev/null || true)" = "$Lock" ]; then
		kill -KILL "-$Previous" 2>/dev/null || true
	fi
	LockWaited=$((LockWaited + 1))
	if [ $LockWaited -gt "$LockAttempts" ]; then
		echo "Another script held $Lock for $LockSeconds seconds" >&2
		exit 1
	fi
	sleep 0.1
done
Previous="$(cat "$Lock.pid" 2>/dev/null || true)"
if [ -n "$Previous" ]; then
	Waited=0
	while kill -0 "-$Previous" 2>/dev/null; do
		Waited=$((Waited + 1))
		if [ $Waited -gt "$LockAttempts" ]; then
			echo "The process group $Previous of a killed script that held $Lock did not exit within $LockSeconds seconds" >&2
			exit 1
		fi
		sleep 0.1
	done
fi
echo $$ > "$Lock.pid"

# The commands of the script don't hold the lock, so a service that one of them starts doesn't keep later scripts waiting. The subshell is needed: dash
# closes the descriptor of a command without one in this shell too, and the next run identifies the recorded holder by its descriptor 9.
set +e
(
	exec /bin/sh -ec "$Script" /bin/sh "$@"
) 9>&-
Status=$?
: > "$Lock.pid"
exit $Status
