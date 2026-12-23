#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
mkdir -p "$TMP/data"
cc -std=gnu11 -Wall -Wextra -I"$ROOT/include" \
  "$ROOT/tests/test_concurrency_acid.c" "$ROOT/src/utils.c" "$ROOT/src/transaction.c" \
  -pthread -lm -o "$TMP/test_concurrency_acid"
(cd "$TMP" && ./test_concurrency_acid)
