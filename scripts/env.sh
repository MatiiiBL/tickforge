#!/usr/bin/env bash
# Source this file to add the local oss-cad-suite install (if present) and .venv to PATH.
TICKFORGE_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
export TICKFORGE_ROOT

if [[ -d "${HOME}/tools/oss-cad-suite/bin" ]]; then
    export PATH="${HOME}/tools/oss-cad-suite/bin:${PATH}"
fi
if [[ -d "${TICKFORGE_ROOT}/.venv/bin" ]]; then
    export PATH="${TICKFORGE_ROOT}/.venv/bin:${PATH}"
fi
