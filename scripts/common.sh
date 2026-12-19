# Shared settings for the build scripts. Source this file; do not run it.
set -euo pipefail
ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
. "$ROOT/config/pins.env"
WORK_VOLUME=${WCP_WORK_VOLUME:-rcd330-wcp-work}
FIRMWARE=${FIRMWARE:-$ROOT/firmware/6RD_035_187B_TR7247_SW0317_20200303.bin}
mkdir -p "$ROOT/out"
# Shown in Settings > System information ("Wireless CarPlay: 330 Air <version>"): the last commit's date and hash, with
# "-dev" when the tree has changes since; with no commit, the build date. Letters, digits and . - _ ( ) only
# (src/libwcp-info/wcp_info.c). Set WCP_VERSION to choose it.
if [ -z "${WCP_VERSION:-}" ]; then
    if WCP_VERSION=$(git -C "$ROOT" log -1 --date=format:%Y.%m.%d --format=%cd-%h 2>/dev/null); then
        git -C "$ROOT" diff --quiet HEAD 2>/dev/null || WCP_VERSION=$WCP_VERSION-dev
    else
        WCP_VERSION=$(date -u +%Y.%m.%d)
    fi
fi
export WCP_VERSION
# WCP_RADIO_BIN=1 also puts the radio MCU firmware with the CAN bridge into the update (docs/radio-mcu.md). Unset or 0:
# the update keeps the stock radio.bin.
WCP_RADIO_BIN=${WCP_RADIO_BIN:-0}
case $WCP_RADIO_BIN in 0|1) export WCP_RADIO_BIN ;; *) echo "WCP_RADIO_BIN is 0 (stock radio.bin, the default) or 1" >&2; exit 2 ;; esac
in_tools()  { docker run --rm -e WCP_VERSION -e WCP_RADIO_BIN -v "$ROOT":/p:ro -v "$ROOT/out":/out -v "$WORK_VOLUME":/w -v "$(dirname "$FIRMWARE")":/fw:ro rcd330-wcp-tools "$@"; }
# VP_SPEED_LOCK=0 builds vp-player without its speed lock (src/video-player/vp_player.c, "speed lock").
in_kernel() { docker run --rm --platform linux/amd64 -e VP_SPEED_LOCK -v "$ROOT":/p:ro -v "$WORK_VOLUME":/w rcd330-wcp-kernel "$@"; }
# The radio MCU tools (tools/radio-bin): Python with Unicorn and Capstone, and clang. Native platform.
in_mcu()    { docker run --rm -v "$ROOT":/p:ro -v "$ROOT/out":/out -v "$(dirname "$FIRMWARE")":/fw:ro rcd330-mcu "$@"; }
# With WCP_RADIO_BIN=1: out/radio.bin from the firmware's own radio.bin, after every gate (scripts/build_radio_bin.sh).
build_radio_bin() {
    [ "$WCP_RADIO_BIN" = 1 ] || return 0
    docker build -q -t rcd330-mcu -f "$ROOT/docker/mcu.Dockerfile" "$ROOT/docker" >/dev/null
    in_mcu bash /p/scripts/build_radio_bin.sh "/fw/$(basename "$FIRMWARE")"
}
