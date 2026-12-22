#!/bin/sh
# Copyright © Unbroken AB
# SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

set -e
if rpm -q "$@" >/dev/null 2>&1; then
	exit 0
fi

# Minimal images can provide microdnf in place of dnf.
Dnf=dnf
if ! command -v dnf >/dev/null 2>&1; then
	Dnf=microdnf
fi
"$Dnf" install -y "$@"
