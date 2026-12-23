#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
mkdir -p "$TMP/data"
cc -std=gnu11 -Wall -Wextra -I"$ROOT/include" \
  "$ROOT/tests/test_atomicity_crash.c" "$ROOT/src/utils.c" "$ROOT/src/transaction.c" \
  -pthread -o "$TMP/test_atomicity_crash"
(cd "$TMP" && ./test_atomicity_crash)
