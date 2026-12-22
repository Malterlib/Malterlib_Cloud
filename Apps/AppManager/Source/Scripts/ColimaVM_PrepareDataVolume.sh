#!/bin/sh
# Copyright © Unbroken AB
# SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

# Create the environment's XFS backing image if absent and mount it inside the Colima VM.
#
# Pass the image path, mount point, XFS tool installation lock timeout in seconds and initial image size in GiB.

set -e
Image="$1"
Mount="$2"
InstallLockSeconds="$3"
SizeGB="$4"

if [ ! -f "$Image" ]; then
	# Each volume has a separate lock. Serialize XFS tool installation across volumes with a VM-wide lock and recheck after acquiring it.
	if ! command -v mkfs.xfs >/dev/null 2>&1; then
		exec 8>/run/malterlib-xfsprogs.lock
		if ! flock -w "$InstallLockSeconds" 8; then
			echo "Another script installed the XFS tools for too long" >&2
			exit 1
		fi
		if ! command -v mkfs.xfs >/dev/null 2>&1; then
			export DEBIAN_FRONTEND=noninteractive
			apt-get update -q
			apt-get install -q -y xfsprogs
		fi
		exec 8>&-
	fi
	rm -f "$Image.tmp"
	truncate -s "${SizeGB}G" "$Image.tmp"
	mkfs.xfs -q "$Image.tmp"
	mv "$Image.tmp" "$Image"
fi
mkdir -p "$Mount"
if ! mountpoint -q "$Mount"; then
	mount -t xfs -o loop "$Image" "$Mount"
fi
