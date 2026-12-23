#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
mkdir -p "$TMP/data"
cc -std=gnu11 -Wall -Wextra -I"$ROOT/include" \
  "$ROOT/tests/test_durability.c" "$ROOT/src/utils.c" "$ROOT/src/transaction.c" \
  -pthread -lm -o "$TMP/test_durability"
(cd "$TMP" && ./test_durability)
