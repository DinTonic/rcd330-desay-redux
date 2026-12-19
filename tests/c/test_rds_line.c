/* SPDX-License-Identifier: GPL-3.0-or-later
 * Host test for the RDS text line's file parser, text rule and settings reader (src/libwcp-radio/rds_line.h,
 * docs/radio-stations.md). tests/c/run.sh builds and runs it. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "rds_line.h"

static int fails, checks;
#define CHECK(c, what)                                                                                                 \
    do {                                                                                                               \
        checks++;                                                                                                      \
        if (c) printf("ok   %s\n", what);                                                                              \
        else { printf("FAIL %s\n", what); fails++; }                                                                   \
    } while (0)

static int parse(const char *s, struct rds_record *r) { return rds_parse(s, strlen(s), r); }

static void line(int fm, const char *ps, const char *rec, char *out, size_t n) {
    struct rds_record r;
    int ok = rec && parse(rec, &r);
    rds_line_text(fm, ps, ok ? &r : NULL, out, n);
}

static void put_file(const char *path, const char *text) {
    FILE *f = fopen(path, "w");
    if (!f) { perror(path); exit(2); }
    fputs(text, f);
    fclose(f);
}

int main(void) {
    struct rds_record r;
    char out[RDS_LINE_MAX], dir[] = "/tmp/test_rds_line.XXXXXX", path[256], big[RDS_MAX_FILE + 16];
    /* what the writer (wcp-car, or the add-on's rdsfile.rs) writes */
    const char *full = "AARDS1\nseq=7\npi=C201\npty=10\nps=TESTFM\nrt=Now playing: Jungle - The Wave\n"
                       "artist=Jungle\ntitle=The Wave\n";

    /* the file */
    CHECK(parse(full, &r) && r.seq == 7 && !strcmp(r.ps, "TESTFM") && !strcmp(r.rt, "Now playing: Jungle - The Wave") &&
              !strcmp(r.artist, "Jungle") && !strcmp(r.title, "The Wave"),
          "a whole record: every field");
    CHECK(!parse("", &r) && !parse("AARDS", &r) && !parse("AARDS2\nrt=x\n", &r) && !parse("rt=x\nAARDS1\n", &r) &&
              !parse("AARDS1x\nrt=x\n", &r),
          "no record without the AARDS1 line first");
    CHECK(parse("AARDS1\n", &r) && r.seq == 0 && !r.rt[0], "the magic alone: a record with nothing in it");
    CHECK(parse("AARDS1\r\nseq=3\r\nrt=  Hello  \r\n", &r) && r.seq == 3 && !strcmp(r.rt, "Hello"),
          "CR LF line ends, and spaces trimmed");
    CHECK(parse("AARDS1\nrt=last line, no newline", &r) && !strcmp(r.rt, "last line, no newline"),
          "a last line without its newline");
    CHECK(parse("AARDS1\nfoo=bar\nnoequals\nrtx=no\nrt=yes\nrt=again\nartistx=no\n", &r) && !strcmp(r.rt, "again") &&
              !r.artist[0],
          "unknown keys and lines ignored, the last of a key wins");
    CHECK(parse("AARDS1\nrt=a=b=c\n", &r) && !strcmp(r.rt, "a=b=c"), "a value may hold '='");
    CHECK(parse("AARDS1\nrt=a\tb\x01" "c\x7f" "d\xc2\x85" "e\n", &r) && !strcmp(r.rt, "a b c d e"),
          "control characters (C0, DEL, C1) as spaces");
    CHECK(parse("AARDS1\nrt=Caf\xc3\xa9 \xe2\x82\xac 1\n", &r) && !strcmp(r.rt, "Caf\xc3\xa9 \xe2\x82\xac 1"),
          "UTF-8 kept");
    CHECK(parse("AARDS1\nrt=a\xff" "b\xc3" "c\xe2\x82" "d\xc0\xaf" "e\xed\xa0\x80" "f\n", &r) &&
              !strcmp(r.rt, "a?b?c??d??e???f"),
          "malformed UTF-8 (stray, short, overlong, surrogate) as '?'");
    {
        char t[700];
        memset(t, 0, sizeof t);
        strcpy(t, "AARDS1\nrt=");
        for (int i = 0; i < 200; i++) strcat(t, "\xe2\x82\xac"); /* 600 bytes of euro signs; the field holds 255 */
        strcat(t, "\n");
        CHECK(parse(t, &r) && strlen(r.rt) == 255 && strlen(r.rt) % 3 == 0, "a long value cut between characters");
    }
    CHECK(parse("AARDS1\nseq=4294967295\nps= BBC R1 \n", &r) && r.seq == 4294967295u && !strcmp(r.ps, "BBC R1"),
          "seq as unsigned, the PS trimmed");
    CHECK(parse("AARDS1\nseq=junk\n", &r) && r.seq == 0, "a seq that is not a number reads 0");

    /* the line */
    line(1, "TESTFM", full, out, sizeof out);
    CHECK(!strcmp(out, "Jungle - The Wave"), "artist and title tagged: \"artist - title\"");
    line(1, "TESTFM", "AARDS1\nrt=Now playing: X\nartist=Jungle\ntitle=\n", out, sizeof out);
    CHECK(!strcmp(out, "Now playing: X"), "only the artist tagged: the RadioText");
    line(1, "TESTFM", "AARDS1\nrt=Now playing: X\ntitle=The Wave\n", out, sizeof out);
    CHECK(!strcmp(out, "Now playing: X"), "only the title tagged: the RadioText");
    line(1, "TESTFM", "AARDS1\nps=TESTFM\n", out, sizeof out);
    CHECK(!out[0], "no RadioText and no tags: nothing");
    line(1, "OTHER", full, out, sizeof out);
    CHECK(!strcmp(out, "Jungle - The Wave"), "another PS on screen (dynamic PS): shown all the same");
    line(1, "", full, out, sizeof out);
    CHECK(!out[0], "no PS on screen: nothing");
    line(1, "        ", full, out, sizeof out);
    CHECK(!out[0], "a PS of spaces: nothing");
    line(1, NULL, full, out, sizeof out);
    CHECK(!out[0], "no PS known: nothing");
    line(0, "TESTFM", full, out, sizeof out);
    CHECK(!out[0], "AM: nothing");
    line(1, "TESTFM", NULL, out, sizeof out);
    CHECK(!out[0], "no file: nothing");
    line(1, "TESTFM", "not a record\n", out, sizeof out);
    CHECK(!out[0], "not a record: nothing");
    {
        char small[8];
        line(1, "TESTFM", "AARDS1\nrt=ab\xe2\x82\xac\xe2\x82\xac\n", small, sizeof small);
        CHECK(!strcmp(small, "ab\xe2\x82\xac"), "a line cut to its buffer is cut between characters");
    }

    /* the file on disk */
    if (!mkdtemp(dir)) { perror("mkdtemp"); return 2; }
    snprintf(path, sizeof path, "%s/rds", dir);
    CHECK(!rds_read(path, &r), "no file: no record");
    put_file(path, full);
    CHECK(rds_read(path, &r) && r.seq == 7 && !strcmp(r.title, "The Wave"), "a file read whole");
    memset(big, 'x', sizeof big - 1);
    big[sizeof big - 1] = 0;
    memcpy(big, "AARDS1\nrt=", 10);
    put_file(path, big);
    CHECK(!rds_read(path, &r), "a file of RDS_MAX_FILE bytes or more is not a record");
    unlink(path);

    /* the switch, as the shell scripts read the settings files */
    {
        char a[256], b[256], c[256], v[64];
        const char *files[4];
        snprintf(a, sizeof a, "%s/wcp.conf", dir);
        snprintf(b, sizeof b, "%s/50-addon.conf", dir);
        snprintf(c, sizeof c, "%s/local.conf", dir);
        put_file(a, "# defaults\nWCP_RADIO=1\nWCP_RDS_LINE=1          # a comment\nWCP_RDS_LINEX=7\n");
        put_file(b, "  WCP_RDS_LINE=\"0\"\n#WCP_RDS_LINE=1\n");
        files[0] = a; files[1] = b; files[2] = c; files[3] = "/nonexistent/wcp.conf";
        CHECK(rds_conf_value(files, 1, "WCP_RDS_LINE", v, sizeof v) && !strcmp(v, "1"), "the default, comment left out");
        CHECK(rds_conf_value(files, 4, "WCP_RDS_LINE", v, sizeof v) && !strcmp(v, "0"),
              "an add-on's file after it wins; quotes and a commented line handled; a missing file skipped");
        put_file(c, "WCP_RDS_LINE='1'\n");
        CHECK(rds_conf_value(files, 3, "WCP_RDS_LINE", v, sizeof v) && !strcmp(v, "1"), "the local copy wins over both");
        CHECK(!rds_conf_value(files, 4, "WCP_RDS", v, sizeof v) && !rds_conf_value(files, 4, "RDS_LINE", v, sizeof v),
              "only the whole key, at the start of a line");
        unlink(a);
        unlink(b);
        unlink(c);
    }
    rmdir(dir);
    printf("test_rds_line: %d checks, %d failed\n", checks, fails);
    return fails != 0;
}
