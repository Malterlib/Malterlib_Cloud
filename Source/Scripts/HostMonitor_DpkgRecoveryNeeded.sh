#!/bin/sh
# Copyright © Unbroken AB
# SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

# Print evidence of unfinished dpkg work. A clean dpkg audit can still leave numbered entries in the update journal that block apt-get.
# Ignore temporary files such as tmp.i, which dpkg creates during ordinary changes.

if command -v dpkg >/dev/null 2>&1; then
	dpkg --audit 2>/dev/null || true
	ls -A /var/lib/dpkg/updates 2>/dev/null | grep -x '[0-9][0-9]*' || true
fi
