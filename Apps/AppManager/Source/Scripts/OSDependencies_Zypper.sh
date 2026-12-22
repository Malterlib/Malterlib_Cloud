#!/bin/sh
# Copyright © Unbroken AB
# SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

set -e
if rpm -q "$@" >/dev/null 2>&1; then
	exit 0
fi
zypper --non-interactive install "$@"
