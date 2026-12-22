#!/bin/sh
# Copyright © Unbroken AB
# SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

set -e
if apk info -e "$@" >/dev/null 2>&1; then
	exit 0
fi

# Alpine images can omit repository indexes. --no-cache fetches them without persisting them.
apk add --no-cache "$@"
