#!/bin/sh
set -e
ROOT="$(cd "$(dirname "$0")" && pwd)"
KDIR="${KDIR:-$(cd "$ROOT/.." && pwd)/kernel}"
export KDIR
cd "$ROOT/nb9"
exec make "$@"
