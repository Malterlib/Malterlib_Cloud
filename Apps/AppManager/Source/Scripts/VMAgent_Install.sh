#!/bin/sh
# Copyright © Unbroken AB
# SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

# Keep the registration ticket in a private staged file so it stays out of command-line arguments. Report MalterlibAgentKept
# if the existing service stays loaded.

set -e
StageDir="$1"
AgentDir="$2"
ConnectIdentity="$3"
ServiceLabel="$4"
DaemonName="$5"
Executable="$6"
shift 6

NewDir="$AgentDir.bootstrap"
rm -rf "$NewDir"
mkdir -p "$NewDir"

# The archive has the owners of the host, whose numbers can belong to accounts of applications in the guest
tar --no-same-owner -xf "$StageDir/AgentFiles.tar" -C "$NewDir"
rm -f "$StageDir/AgentFiles.tar"

mkdir -p "$AgentDir"

# If the files and the connect identity match and launchd still has the service loaded, refresh the connect file without reinstalling the service.
MalterlibSame=1
for MalterlibFile in "$@"; do
	if ! cmp -s "$NewDir/$MalterlibFile" "$AgentDir/$MalterlibFile"; then
		MalterlibSame=0
	fi
done
if [ "$(cat "$AgentDir/AppManagerAgentConnectIdentity" 2>/dev/null || true)" != "$ConnectIdentity" ]; then
	MalterlibSame=0
fi
if [ "$MalterlibSame" = "1" ] && launchctl print "system/$ServiceLabel" >/dev/null 2>&1; then
	rm -rf "$NewDir"
	umask 077
	cp "$StageDir/AgentConnect.json" "$AgentDir/AppManagerAgentConnect.json.new"
	mv -f "$AgentDir/AppManagerAgentConnect.json.new" "$AgentDir/AppManagerAgentConnect.json"
	echo MalterlibAgentKept
	exit 0
fi

if [ -x "$AgentDir/$Executable" ]; then
	"$AgentDir/$Executable" --daemon-stop --mode global "$DaemonName" >/dev/null 2>&1 || true
fi
for MalterlibFile in "$@"; do
	mv -f "$NewDir/$MalterlibFile" "$AgentDir/$MalterlibFile"
done
rm -rf "$NewDir"
umask 077
cp "$StageDir/AgentConnect.json" "$AgentDir/AppManagerAgentConnect.json"
printf '%s' "$ConnectIdentity" > "$AgentDir/AppManagerAgentConnectIdentity"
cd "$AgentDir"
"./$Executable" --daemon-add --mode global --run-as-user root --run-as-group wheel --no-fail-if-added "$DaemonName"
