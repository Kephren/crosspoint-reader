#!/usr/bin/env bash
set -euo pipefail

# Build a Boox Picco release binary named:
#   crosspoint-<base_version>-kephren-picco-<YYYY-MM-DD>.bin
# Outputs to build/releases/ (gitignored) by default.
#
# Usage:
#   scripts/build_picco_release.sh [--date YYYY-MM-DD] [--out-dir DIR] [--publish] [--skip-build]

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"

BUILD_DATE="$(date +%Y-%m-%d)"
OUT_DIR="$REPO_ROOT/build/releases"
PUBLISH=0
SKIP_BUILD=0
GH_REPO="${GH_REPO:-Kephren/crosspoint-reader}"

while [[ $# -gt 0 ]]; do
  case "$1" in
    --date)
      BUILD_DATE="${2:?--date requires YYYY-MM-DD}"
      shift 2
      ;;
    --out-dir)
      OUT_DIR="${2:?--out-dir requires a directory path}"
      shift 2
      ;;
    --publish)
      PUBLISH=1
      shift
      ;;
    --skip-build)
      SKIP_BUILD=1
      shift
      ;;
    -h|--help)
      sed -n '3,10p' "${BASH_SOURCE[0]}"
      exit 0
      ;;
    *)
      echo "Unknown argument: $1" >&2
      exit 1
      ;;
  esac
done

if [[ ! "$BUILD_DATE" =~ ^[0-9]{4}-[0-9]{2}-[0-9]{2}$ ]]; then
  echo "Invalid date '$BUILD_DATE' (expected YYYY-MM-DD)" >&2
  exit 1
fi

BASE_VERSION="$(sed -n 's/^version = //p' "$REPO_ROOT/platformio.ini" | head -n1 | tr -d '\r')"
if [[ -z "$BASE_VERSION" ]]; then
  echo "Failed to read [crosspoint] version from $REPO_ROOT/platformio.ini" >&2
  exit 1
fi

FW_VERSION="${BASE_VERSION}-kephren-picco-${BUILD_DATE}"
RELEASE_TAG="crosspoint-${FW_VERSION}"
ASSET_NAME="${RELEASE_TAG}.bin"

find_pio() {
  if [[ -n "${PIO:-}" && -x "${PIO}" ]]; then
    printf '%s\n' "$PIO"
  elif [[ -x "$HOME/.platformio/penv/bin/pio" ]]; then
    printf '%s\n' "$HOME/.platformio/penv/bin/pio"
  elif [[ -x "$REPO_ROOT/.venv/bin/pio" ]]; then
    printf '%s\n' "$REPO_ROOT/.venv/bin/pio"
  elif command -v pio >/dev/null 2>&1; then
    command -v pio
  else
    echo "Could not find PlatformIO ('pio'). Set PIO=/path/to/pio." >&2
    exit 1
  fi
}

echo "==> Running fork feature guards..."
python3 "$REPO_ROOT/test/test_fork_features.py"

LOCAL_INI="$REPO_ROOT/platformio.local.ini"
BACKUP_INI=""
cleanup() {
  if [[ -n "$BACKUP_INI" && -f "$BACKUP_INI" ]]; then
    mv "$BACKUP_INI" "$LOCAL_INI"
  elif [[ -n "$BACKUP_INI" ]]; then
    rm -f "$LOCAL_INI"
  fi
}
trap cleanup EXIT

if [[ "$SKIP_BUILD" -eq 0 ]]; then
  PIO_BIN="$(find_pio)"
  if [[ -f "$LOCAL_INI" ]]; then
    BACKUP_INI="$(mktemp)"
    cp "$LOCAL_INI" "$BACKUP_INI"
    if grep -q '^version = ' "$LOCAL_INI"; then
      sed -i "s/^version = .*/version = ${FW_VERSION}/" "$LOCAL_INI"
    else
      printf '\n[crosspoint]\nversion = %s\n' "$FW_VERSION" >> "$LOCAL_INI"
    fi
  else
    BACKUP_INI="__REMOVE_ON_EXIT__"
    printf '[crosspoint]\nversion = %s\n' "$FW_VERSION" > "$LOCAL_INI"
  fi

  echo "==> Building picco-gh_release (${FW_VERSION})..."
  "$PIO_BIN" run -d "$REPO_ROOT" -e picco-gh_release -s
fi

SRC_BIN="$REPO_ROOT/.pio/build/picco-gh_release/firmware.bin"
if [[ ! -f "$SRC_BIN" ]]; then
  echo "Expected firmware binary not found: $SRC_BIN" >&2
  exit 1
fi

mkdir -p "$OUT_DIR"
OUT_BIN="$OUT_DIR/$ASSET_NAME"
OUT_SHA="${OUT_BIN}.sha256"

cp "$SRC_BIN" "$OUT_BIN"
(cd "$OUT_DIR" && sha256sum "$ASSET_NAME" > "$(basename "$OUT_SHA")")

SIZE_BYTES="$(stat -c '%s' "$OUT_BIN")"
SHA256="$(awk '{print $1}' "$OUT_SHA")"

echo ""
echo "==> Release binary ready:"
echo "    File:    $OUT_BIN"
echo "    Size:    ${SIZE_BYTES} bytes"
echo "    SHA-256: ${SHA256}"
echo ""
echo "==> Flash to Boox Picco:"
echo "    sudo ${HOME}/.platformio/penv/bin/esptool --chip esp32s3 --port /dev/ttyACM0 --baud 921600 write-flash 0xE0000 ${OUT_BIN}"

if [[ "$PUBLISH" -eq 1 ]]; then
  if ! command -v gh >/dev/null 2>&1; then
    echo "GitHub CLI ('gh') is required for --publish." >&2
    exit 1
  fi
  BRANCH="$(git -C "$REPO_ROOT" branch --show-current)"
  TITLE="CrossPoint ${BASE_VERSION} (Kephren Boox Picco — ${BUILD_DATE})"
  NOTES="Custom Boox Picco fork based on CrossPoint ${BASE_VERSION} (commit $(git -C "$REPO_ROOT" rev-parse --short HEAD)).

Highlights:
- Single-pass non-flicker anti-aliasing across Boox Picco panels (SSD2677 & SSD1677)
- Zero-flash inline book graphics with full 4-level grayscale EPUB Image Viewer (1x-5x zoom)
- PSRAM surrounding-page pre-render cache & image pre-decoding
- Fast single-refresh cached-plane sleep screen
- Built-in countdown timer with SD preset persistence

SHA-256 (\`${ASSET_NAME}\`): \`${SHA256}\`

Flash at \`0xE0000\`:
\`\`\`bash
sudo esptool --chip esp32s3 --port /dev/ttyACM0 --baud 921600 write-flash 0xE0000 ${ASSET_NAME}
\`\`\`"

  echo ""
  echo "==> Publishing GitHub Release ${RELEASE_TAG} to ${GH_REPO}..."
  if gh release view "$RELEASE_TAG" --repo "$GH_REPO" >/dev/null 2>&1; then
    gh release upload "$RELEASE_TAG" "$OUT_BIN" "$OUT_SHA" --repo "$GH_REPO" --clobber
  else
    gh release create "$RELEASE_TAG" "$OUT_BIN" "$OUT_SHA" \
      --repo "$GH_REPO" \
      --target "$BRANCH" \
      --title "$TITLE" \
      --notes "$NOTES"
  fi
fi
