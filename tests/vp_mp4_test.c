/* Host test for src/video-player/vp_mp4.c: writes the virtual (index-first) file vp-player's relay would serve.
 * cc -O2 -Wall -o /tmp/vp_mp4_test tests/vp_mp4_test.c && /tmp/vp_mp4_test in.mp4 out.mp4
 * Exit 0 rewritten, 3 left alone, 1 error. tests/vp_mp4_test.sh compares decoded frames with ffmpeg. */
#include <stdio.h>
#include "../src/video-player/vp_mp4.c"

static int reads;
static long rd(void *ctx, uint64_t off, uint64_t len, unsigned char *out) {
    FILE *f = ctx;
    reads++;
    if (fseeko(f, (off_t)off, SEEK_SET)) return -1;
    return (long)fread(out, 1, (size_t)len, f);
}
int main(int argc, char **argv) {
    FILE *f, *o; unsigned char first[65536], buf[65536]; uint64_t total, fl; mp4_layout L; const char *why; int r, i;
    if (argc != 3 || !(f = fopen(argv[1], "rb"))) { fprintf(stderr, "usage: vp_mp4_test in.mp4 out.mp4\n"); return 1; }
    fseeko(f, 0, SEEK_END); total = (uint64_t)ftello(f);
    fl = (uint64_t)rd(f, 0, sizeof first, first); reads = 0;
    r = mp4_probe(rd, f, total, first, fl, &L, &why);
    printf("%s: %s (%d), %d read(s) after the first block\n", argv[1], why, r, reads);
    if (r < 0) return 1;
    if (r == 0) return 3;
    if (!(o = fopen(argv[2], "wb"))) return 1;
    for (i = 0; i < L.nseg; i++) {
        uint64_t done = 0;
        printf("  segment %d: virtual %llu +%llu from %s %llu\n", i, (unsigned long long)L.seg[i].voff,
               (unsigned long long)L.seg[i].len, L.seg[i].mem ? "memory" : "origin", (unsigned long long)L.seg[i].ooff);
        if ((uint64_t)ftello(o) != L.seg[i].voff) { fprintf(stderr, "segment gap\n"); return 1; }
        if (L.seg[i].mem) { fwrite(L.seg[i].mem, 1, (size_t)L.seg[i].len, o); continue; }
        while (done < L.seg[i].len) {
            uint64_t n = L.seg[i].len - done < sizeof buf ? L.seg[i].len - done : sizeof buf;
            if (rd(f, L.seg[i].ooff + done, n, buf) != (long)n) return 1;
            fwrite(buf, 1, (size_t)n, o); done += n;
        }
    }
    if ((uint64_t)ftello(o) != total) { fprintf(stderr, "size %lld != %llu\n", (long long)ftello(o), (unsigned long long)total); return 1; }
    fclose(o); fclose(f);
    return 0;
}
