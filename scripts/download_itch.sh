#!/usr/bin/env bash
# Download a public NASDAQ TotalView-ITCH 5.0 sample file into gitignored data/.
# NEVER commit or redistribute downloaded market data (proprietary Nasdaq data).
# Usage:
#   ./scripts/download_itch.sh [FILENAME] [--yes-over-2gb]
# Default filename: 12302019.NASDAQ_ITCH50.gz (3.52 GB compressed, smallest v50 sample)
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
DATA_DIR="${ROOT}/data"
FILE="${1:-12302019.NASDAQ_ITCH50.gz}"
CONFIRM="${2:-}"
BASE_URL="https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH"

if [[ "${CONFIRM}" != "--yes-over-2gb" ]]; then
    echo "Refusing to download ${FILE} (public ITCH 5.0 samples are > 2 GB) without --yes-over-2gb."
    echo "Note: Nasdaq sample files carry no explicit open-source LICENSE; use locally for testing only."
    echo "Usage: $0 ${FILE} --yes-over-2gb"
    exit 1
fi

mkdir -p "${DATA_DIR}"
echo "Downloading ${BASE_URL}/${FILE} -> ${DATA_DIR}/${FILE}"
nice -n 10 curl -C - -L --fail --progress-bar -o "${DATA_DIR}/${FILE}" "${BASE_URL}/${FILE}"

if curl -fsSL -o "${DATA_DIR}/${FILE}.md5sum" "${BASE_URL}/${FILE}.md5sum"; then
    echo "Verifying MD5 checksum..."
    EXPECTED="$(awk '{print $1}' "${DATA_DIR}/${FILE}.md5sum")"
    if command -v md5 >/dev/null 2>&1; then
        ACTUAL="$(md5 -q "${DATA_DIR}/${FILE}")"
    else
        ACTUAL="$(md5sum "${DATA_DIR}/${FILE}" | awk '{print $1}')"
    fi
    if [[ "${EXPECTED}" != "${ACTUAL}" ]]; then
        echo "ERROR: MD5 mismatch! expected=${EXPECTED} actual=${ACTUAL}"
        exit 1
    fi
    echo "MD5 OK: ${ACTUAL}"
else
    echo "Warning: no .md5sum file available for ${FILE}"
fi

echo "Done. File is in ${DATA_DIR}/${FILE} (gitignored; do not commit)."
