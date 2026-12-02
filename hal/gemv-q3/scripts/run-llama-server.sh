#!/usr/bin/env bash
# Optional course benchmark launcher for the binary with Q3 board defaults.
set -euo pipefail
here=$(cd -- "$(dirname -- "$0")/.." && pwd)
server=${Q3_LLAMA_SERVER:-$here/llama-bins/llama-server}
[[ -x "$server" ]] || { echo "Missing executable: $server" >&2; exit 1; }
# The binary supplies accelerator, validation, thread and affinity defaults.
# Forward the benchmark's arguments unchanged; preserve deliberate env overrides.
exec "$server" "$@"
