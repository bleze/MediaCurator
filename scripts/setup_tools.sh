#!/usr/bin/env bash
#
# Downloads and stages ffprobe, mkvtoolnix, and dovi_tool into tools/<platform>/.
# Run once after cloning, and whenever PINNED_VERSIONS changes.
#
# Usage:
#   bash scripts/setup_tools.sh [--force]
#
# --force  Re-download even if the tools are already present.

set -euo pipefail

FORCE=false
[[ "${1:-}" == "--force" ]] && FORCE=true

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"

# Pinned versions - keep in sync with setup_tools.ps1.
# mkvtoolnix is not pinned here: it comes from Homebrew (macOS) or apt (Linux),
# which install whatever version they currently carry.
DOVI_TOOL_VERSION="2.3.4"

# ffprobe 9.1 on every platform.
#   Linux: LGPL static build from FFmpeg-Builds (moved from BtbN/FFmpeg-Builds
#   in Nov 2026). Only the current release branch is on the "latest" tag, and
#   the asset is rebuilt as that branch gets point releases, so this pins the
#   branch, not an exact patch.
#   macOS: Homebrew's ffmpeg formula (alias ffmpeg@9). GitHub-hosted
#   runners set HOMEBREW_NO_AUTO_UPDATE, so the install below updates
#   Homebrew first; otherwise it pours the image's older bottle. The
#   version check refuses anything that is not this version.
FFMPEG_VERSION="9.1"
FFMPEG_BUILDS_REPO="FFmpeg-Builds/FFmpeg-Builds"

case "$(uname)" in
    Darwin) PLATFORM="macos" ;;
    *)      PLATFORM="linux" ;;
esac

TOOLS_DIR="$ROOT/tools/$PLATFORM"
FFPROBE_BIN="$TOOLS_DIR/ffprobe"
MKV_DIR="$TOOLS_DIR/mkvtoolnix"
MKV_BIN="$MKV_DIR/mkvmerge"
DOVI_DIR="$TOOLS_DIR/dovi_tool"
DOVI_BIN="$DOVI_DIR/dovi_tool"

DOVI_BASE_URL="https://github.com/quietvoid/dovi_tool/releases/download/$DOVI_TOOL_VERSION"
if [[ "$PLATFORM" == "macos" ]]; then
    DOVI_URL="$DOVI_BASE_URL/dovi_tool-$DOVI_TOOL_VERSION-universal-macOS.zip"
else
    case "$(uname -m)" in
        aarch64|arm64) DOVI_ARCH="aarch64" ;;
        *)             DOVI_ARCH="x86_64" ;;
    esac
    DOVI_URL="$DOVI_BASE_URL/dovi_tool-$DOVI_TOOL_VERSION-$DOVI_ARCH-unknown-linux-musl.tar.gz"
fi

mkdir -p "$TOOLS_DIR"

echo "MediaCurator - tool setup ($PLATFORM)"
echo "  Target: $TOOLS_DIR"
echo ""

# ─────────────────────────────────────────────────────────────────────────────
# 1. ffprobe
# ─────────────────────────────────────────────────────────────────────────────
if [[ ! -f "$FFPROBE_BIN" ]] || $FORCE; then
    echo "[ffprobe $FFMPEG_VERSION]"

    if [[ "$PLATFORM" == "macos" ]]; then
        echo "  Installing ffmpeg $FFMPEG_VERSION via Homebrew..."
        # Without this, a runner image whose tap still lists 9.0.x pours that
        # bottle and the version check below fails.
        brew update --quiet
        if brew list ffmpeg >/dev/null 2>&1; then
            brew upgrade --quiet ffmpeg
        else
            brew install --quiet ffmpeg
        fi
        BREW_FFPROBE="$(brew --prefix ffmpeg)/bin/ffprobe"
        GOT="$("$BREW_FFPROBE" -version | awk 'NR==1 { print $3 }')"
        case "$GOT" in
            "${FFMPEG_VERSION}"*) ;;
            *)
                echo "Homebrew ffmpeg is $GOT; expected $FFMPEG_VERSION" >&2
                exit 1
                ;;
        esac
        cp "$BREW_FFPROBE" "$FFPROBE_BIN"
    else
        echo "  Downloading from ${FFMPEG_BUILDS_REPO} (GitHub)..."
        TMP_TAR=$(mktemp /tmp/ffprobe-XXXXXX.tar.xz)
        TMP_DIR=$(mktemp -d /tmp/ffprobe-XXXXXX)
        curl -fsSL "https://github.com/${FFMPEG_BUILDS_REPO}/releases/download/latest/ffmpeg-n${FFMPEG_VERSION}-latest-linux64-lgpl-${FFMPEG_VERSION}.tar.xz" \
            -o "$TMP_TAR"
        # Archive layout: ffmpeg-n<branch>-latest-linux64-lgpl-<branch>/bin/{ffmpeg,ffprobe,...}
        tar -xf "$TMP_TAR" -C "$TMP_DIR" --strip-components=1
        cp "$TMP_DIR/bin/ffprobe" "$FFPROBE_BIN"
        rm -rf "$TMP_TAR" "$TMP_DIR"
    fi

    chmod +x "$FFPROBE_BIN"
    echo "  OK"
else
    echo "[ffprobe] already present  (use --force to re-download)"
fi

# ─────────────────────────────────────────────────────────────────────────────
# 2. mkvtoolnix
# ─────────────────────────────────────────────────────────────────────────────
if [[ "$PLATFORM" == "macos" ]]; then
    if [[ ! -f "$MKV_BIN" ]] || $FORCE; then
        mkdir -p "$MKV_DIR"
        echo "[mkvtoolnix]"
        echo "  Installing via Homebrew..."
        brew install --quiet mkvtoolnix
        BREW_BIN="$(brew --prefix mkvtoolnix)/bin"
        for BIN_NAME in mkvmerge mkvextract mkvpropedit mkvinfo; do
            [[ -f "$BREW_BIN/$BIN_NAME" ]] && \
                cp "$BREW_BIN/$BIN_NAME" "$MKV_DIR/" && \
                chmod +x "$MKV_DIR/$BIN_NAME"
        done
        echo "  OK"
    else
        echo "[mkvtoolnix] already present  (use --force to re-download)"
    fi
else
    # Not bundled on Linux: the distro's mkvmerge is dynamically linked against
    # that distro's own boost/libebml/Qt, so a copy only runs on the release it
    # came from. The .deb declares "Depends: mkvtoolnix" instead (see
    # cmake/Packaging.cmake) and ExternalTools falls back to PATH.
    rm -rf "$MKV_DIR"
    if ! command -v mkvmerge >/dev/null 2>&1 || $FORCE; then
        echo "[mkvtoolnix]"
        echo "  Installing via apt..."
        sudo apt-get install -y --no-install-recommends mkvtoolnix
        echo "  OK"
    else
        echo "[mkvtoolnix] already installed system-wide"
    fi
fi

# ─────────────────────────────────────────────────────────────────────────────
# 3. dovi_tool (MIT) - powers the opt-in "Deep Scan for FEL/MEL" action only.
#    Single static binary on both platforms (musl on Linux, universal on macOS).
# ─────────────────────────────────────────────────────────────────────────────
if [[ ! -f "$DOVI_BIN" ]] || $FORCE; then
    mkdir -p "$DOVI_DIR"
    echo "[dovi_tool $DOVI_TOOL_VERSION]"
    echo "  Downloading from quietvoid/dovi_tool (GitHub)..."

    TMP_DIR=$(mktemp -d /tmp/dovi_tool-XXXXXX)
    TMP_ARCHIVE="$TMP_DIR/${DOVI_URL##*/}"
    curl -fsSL "$DOVI_URL" -o "$TMP_ARCHIVE"
    # Both archives contain just the dovi_tool binary at the top level.
    if [[ "$TMP_ARCHIVE" == *.zip ]]; then
        unzip -q -o "$TMP_ARCHIVE" -d "$TMP_DIR"
    else
        tar -xzf "$TMP_ARCHIVE" -C "$TMP_DIR"
    fi
    cp "$TMP_DIR/dovi_tool" "$DOVI_BIN"
    rm -rf "$TMP_DIR"

    chmod +x "$DOVI_BIN"
    echo "  OK"
else
    echo "[dovi_tool] already present  (use --force to re-download)"
fi

# ─────────────────────────────────────────────────────────────────────────────
# 4. Version manifest
# ─────────────────────────────────────────────────────────────────────────────
if [[ "$PLATFORM" == "macos" ]]; then
    FFPROBE_MANIFEST="{ \"source\": \"brew\", \"version\": \"$FFMPEG_VERSION\" }"
    MKV_MANIFEST='{ "source": "brew" }'
else
    FFPROBE_MANIFEST="{ \"source\": \"ffmpeg-builds-lgpl\", \"branch\": \"$FFMPEG_VERSION\" }"
    MKV_MANIFEST='{ "source": "apt", "bundled": false }'
fi

cat > "$TOOLS_DIR/versions.json" <<EOF
{
  "ffprobe":    $FFPROBE_MANIFEST,
  "mkvtoolnix": $MKV_MANIFEST,
  "dovi_tool":  { "version": "$DOVI_TOOL_VERSION", "url": "$DOVI_URL" }
}
EOF

# ─────────────────────────────────────────────────────────────────────────────
# 5. Status
# ─────────────────────────────────────────────────────────────────────────────
echo ""
echo "Status:"
CHECKS=("$FFPROBE_BIN" "$DOVI_BIN")
[[ "$PLATFORM" == "macos" ]] && CHECKS+=("$MKV_BIN")
for BIN_PATH in "${CHECKS[@]}"; do
    LABEL="${BIN_PATH#$ROOT/}"
    if [[ -f "$BIN_PATH" ]]; then
        echo "  [OK]      $LABEL"
    else
        echo "  [MISSING] $LABEL"
    fi
done
if [[ "$PLATFORM" == "linux" ]]; then
    if command -v mkvmerge >/dev/null 2>&1; then
        echo "  [OK]      mkvmerge (system: $(command -v mkvmerge))"
    else
        echo "  [MISSING] mkvmerge (system)"
    fi
fi

echo ""
echo "To upgrade tools, bump the version variables at the top of this script,"
echo "then re-run with --force."
