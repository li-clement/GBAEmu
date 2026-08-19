#!/bin/bash
set -euo pipefail

SCRIPT_DIR="$(cd -- "$(dirname -- "$0")" && pwd)"
EXECUTABLE="$SCRIPT_DIR/bin/GBAEmu"

if [[ ! -x "$EXECUTABLE" ]]; then
  printf 'GBAEmu executable not found: %s\nRun `make` first.\n' "$EXECUTABLE" >&2
  exit 1
fi

exec "$EXECUTABLE" "$@"
