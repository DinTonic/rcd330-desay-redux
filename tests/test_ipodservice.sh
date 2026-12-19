#!/bin/sh
# Runs the real src/boot/ipodservice wrapper under busybox sh, with a stub in place of the stock service that notes how
# it was started, and checks when the stock service runs plain and when with libwcp-cpnav.so: the switches (wcp-off,
# WCP_CLUSTER, WCP_CLUSTER_WIRED, WCP_CLUSTER_NOWPLAYING, from the settings files in wcp-init's order), the rejection
# flag, a missing library, the failed-start count and its clearing after a run that lasts. Needs root paths (/svp,
# /storage), so it runs in a throwaway container; ./build.sh and scripts/quick-build.sh run it so:
#
#   docker run --rm -v "$PWD":/p:ro rcd330-wcp-tools sh /p/tests/test_ipodservice.sh /p
set -u
P=${1:-/p}
W=/svp/wcp; D=/storage/data/wcp; RUNS=/tmp/fake/ipod.runs
rm -rf /svp "$D" /tmp/fake
mkdir -p "$W/stock" "$W/wcp.d" /svp/bin "$D" /tmp/fake
cp "$P/src/boot/ipodservice" /svp/bin/
cp "$P/src/boot/wcp.conf" "$W/"
: > "$W/libwcp-cpnav.so"
# The stock service: notes its preload, settings and arguments; stays up for $STAY seconds (as a running service).
cat > "$W/stock/ipodservice" <<'X'
#!/bin/sh
echo "preload=${LD_PRELOAD:-} cluster=${WCP_CLUSTER:-} wired=${WCP_CLUSTER_WIRED:-} np=${WCP_CLUSTER_NOWPLAYING:-} args=$*" >> /tmp/fake/ipod.runs
sleep "${STAY:-0}"
X
chmod +x "$W/stock/ipodservice"
fails=0
ok()  { echo "ok   $*"; }
bad() { echo "FAIL $*"; fails=$((fails + 1)); }
# One start of the service; the count starts at 0 unless COUNT says otherwise (the count's own checks).
start() { rm -f "$RUNS"; [ -n "${COUNT:-}" ] || echo 0 > "$D/ipod-fails"
          sh /svp/bin/ipodservice --debug-output kmsg </dev/null >/dev/null 2>&1; }
last() { tail -n 1 "$RUNS" 2>/dev/null; }
is() { # name, expected run line
    if [ "$(last)" = "$2" ]; then ok "$1"; else bad "$1: '$(last)', not '$2'"; fi
}
LIB="preload=$W/libwcp-cpnav.so cluster=1 wired=1"
STOCK="preload= cluster= wired= np= args=--debug-output kmsg"

start
is "defaults: the stock service with libwcp-cpnav.so, its arguments kept" "$LIB np=1 args=--debug-output kmsg"
[ "$(cat "$D/ipod-fails")" = 1 ] && ok "the start counted" || bad "ipod-fails $(cat "$D/ipod-fails")"
grep -q "\[ipodservice\] with libwcp-cpnav.so (start 1)" "$D/cpnav.log" && ok "noted in cpnav.log" || bad "cpnav.log: $(cat "$D/cpnav.log")"

: > "$D/wcp-off"; start; rm -f "$D/wcp-off"
is "wcp-off: stock" "$STOCK"
grep -q "stock: wcp-off" "$D/cpnav.log" && ok "the reason noted" || bad "no reason in cpnav.log"

printf 'WCP_CLUSTER=0\n' > "$W/wcp.d/50-addon.conf"; start
is "WCP_CLUSTER=0 in an add-on's wcp.d: stock" "$STOCK"
printf 'WCP_CLUSTER=1\n' > "$D/wcp.conf"; start
is "the local wcp.conf wins over wcp.d" "$LIB np=1 args=--debug-output kmsg"
rm -f "$W/wcp.d/50-addon.conf"
printf 'WCP_CLUSTER_WIRED=0\n' > "$D/wcp.conf"; start
is "WCP_CLUSTER_WIRED=0: stock (wireless keeps WCP_CLUSTER)" "$STOCK"
printf 'WCP_CLUSTER_NOWPLAYING=0\n' > "$D/wcp.conf"; start
is "WCP_CLUSTER_NOWPLAYING=0 reaches the library" "$LIB np=0 args=--debug-output kmsg"
rm -f "$D/wcp.conf"

echo "wired: the iPhone rejected" > "$D/cluster-nav.rejected"; start; rm -f "$D/cluster-nav.rejected"
is "cluster-nav.rejected: stock" "$STOCK"
echo "now playing" > "$D/cluster-np.rejected"; start; rm -f "$D/cluster-np.rejected"
is "cluster-np.rejected alone: with the library (route guidance only, its decision)" "$LIB np=1 args=--debug-output kmsg"
rm "$W/libwcp-cpnav.so"; start; : > "$W/libwcp-cpnav.so"
is "the library missing: stock" "$STOCK"

echo 0 > "$D/ipod-fails"
COUNT=1
for i in 1 2 3; do start; done
[ "$(cat "$D/ipod-fails")" = 3 ] && ok "three short starts counted" || bad "ipod-fails $(cat "$D/ipod-fails") after three"
start
is "after three short starts: stock" "$STOCK"
[ "$(cat "$D/ipod-fails")" = 3 ] && ok "a stock start is not counted" || bad "ipod-fails $(cat "$D/ipod-fails")"
grep -q "3 starts in a row" "$D/cpnav.log" && ok "the reason noted" || bad "no reason in cpnav.log"

# A run that lasts clears the count; one that ends first does not.
echo 2 > "$D/ipod-fails"
STAY=4 WCP_IPOD_STABLE_SECS=2 sh /svp/bin/ipodservice </dev/null >/dev/null 2>&1
sleep 1
[ "$(cat "$D/ipod-fails")" = 0 ] && ok "a start that lasts clears the count" || bad "ipod-fails $(cat "$D/ipod-fails") after a lasting run"
echo 1 > "$D/ipod-fails"
STAY=0 WCP_IPOD_STABLE_SECS=2 sh /svp/bin/ipodservice </dev/null >/dev/null 2>&1
sleep 3
[ "$(cat "$D/ipod-fails")" = 2 ] && ok "a start that ends at once stays counted" || bad "ipod-fails $(cat "$D/ipod-fails") after a short run"

echo "test_ipodservice: $fails failed"
[ "$fails" = 0 ]
