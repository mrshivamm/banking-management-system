#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
mkdir -p "$TMP/data"
cc -std=gnu11 -Wall -I"$ROOT/include" \
  "$ROOT/tests/test_transaction_recovery.c" "$ROOT/src/transaction.c" \
  -o "$TMP/test_transaction_recovery"
(cd "$TMP" && ./test_transaction_recovery)
