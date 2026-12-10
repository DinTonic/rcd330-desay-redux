#!/bin/bash
# Checks vp_mp4.c on index-at-end MP4s: the virtual file must decode to the same frames as the original.
# Needs cc and ffmpeg. Usage: tests/vp_mp4_test.sh file.mp4 ... (none: makes its own test files)
set -euo pipefail
cd "$(dirname "$0")/.."
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
cc -O2 -Wall -Wextra -o "$T/t" tests/vp_mp4_test.c
files=("$@")
if [ ${#files[@]} = 0 ]; then
    ffmpeg -hide_banner -loglevel error -nostdin -f lavfi -i testsrc2=size=640x360:rate=25 -f lavfi -i sine=f=440 -t 4 \
        -c:v libx264 -c:a aac -shortest "$T/end.mp4"                       # ffmpeg's default: index at the end
    ffmpeg -hide_banner -loglevel error -nostdin -i "$T/end.mp4" -c copy -movflags +faststart "$T/front.mp4"
    files=("$T/end.mp4" "$T/front.mp4")
fi
fail=0
for f in "${files[@]}"; do
    set +e; "$T/t" "$f" "$T/v.mp4"; r=$?; set -e
    if [ $r = 3 ]; then echo "  left alone"; continue; fi
    [ $r = 0 ] || { echo "FAIL: $f"; fail=1; continue; }
    a=$(ffmpeg -hide_banner -loglevel error -nostdin -i "$f" -map 0 -f framemd5 - | grep -v '^#' | md5)
    b=$(ffmpeg -hide_banner -loglevel error -nostdin -i "$T/v.mp4" -map 0 -f framemd5 - | grep -v '^#' | md5)
    first=$(python3 -I -c 'import sys,struct;d=open(sys.argv[1],"rb").read();o=0;r=[]
while o+8<=len(d):
    s,t=struct.unpack(">I4s",d[o:o+8]);s=struct.unpack(">Q",d[o+8:o+16])[0] if s==1 else s;r.append(t.decode());o+=s
print(" ".join(r))' "$T/v.mp4")
    echo "  atoms: $first"
    if [ "$a" = "$b" ]; then echo "  OK: same decoded frames"; else echo "FAIL: frames differ"; fail=1; fi
done
exit $fail
