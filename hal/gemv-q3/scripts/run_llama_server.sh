#!/usr/bin/env bash
# Compatibility name for existing benchmark commands.
set -euo pipefail
here=$(cd -- "$(dirname -- "$0")" && pwd)
exec bash "$here/run-llama-server.sh" "$@"
