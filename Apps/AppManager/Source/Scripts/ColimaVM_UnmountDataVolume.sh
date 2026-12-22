#!/bin/sh
# Copyright © Unbroken AB
# SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

# Unmount the volume inside the Colima VM before AppManager removes its backing image.
# Print MalterlibDataVolumeStillMounted if the unmount fails so the caller can retain the image.
#
# Pass the guest mount point.

set -e
Mount="$1"

if mountpoint -q "$Mount" && ! umount "$Mount"; then
	echo MalterlibDataVolumeStillMounted
	exit 1
fi
rmdir "$Mount" 2>/dev/null || true
