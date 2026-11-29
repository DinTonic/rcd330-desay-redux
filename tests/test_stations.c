/* Host test for the station-list parser (src/libwcp-radio/stations.h, docs/radio-stations.md).
 *   cc -Wall -Wextra -I src/libwcp-radio -o /tmp/test_stations tests/test_stations.c && /tmp/test_stations */
#include <stdio.h>
#include "stations.h"

static int fails;
#define CHECK(c, what) do { if (c) printf("ok   %s\n", what); else { printf("FAIL %s\n", what); fails++; } } while (0)

int main(void) {
    struct station_list l; const struct station *s; char big[STATIONS_MAX_FILE]; int i;
    const char *fm =
        "# freq | RDS name | name | tile | logo\n"
        "99.7  | BBC R1  | BBC Radio 1 | BBC R1 | BBC-Radio-1.png\n"
        "97.0  |         | Heart       |        | Heart.png\r\n"
        "  \n"
        "101.10| CLASSIC | Classic FM\n"
        "88.1 | | Radio X | | ../etc/passwd.png\n"      /* path: refused */
        "89.1 | | Radio Y | | logo.jpg\n"               /* not a PNG: refused */
        "120.0 | | Too high\n"                          /* out of band */
        "95.8 | CAPITAL\n"                              /* no name */
        "96.1 | a | b | c | d.png | extra\n"            /* too many fields */
        "93.2 | THISISTOOLONG | Long RDS\n"            /* RDS over 8 */
        "90.0 | | x | | ok.PNG";                        /* no newline at the end */

    stations_parse(fm, BAND_FM, &l);
    CHECK(l.n == 4, "four good FM lines");
    CHECK(l.bad == 6, "six bad FM lines counted");
    CHECK(stations_freq("99.7", BAND_FM) == 9970 && stations_freq("101.10", BAND_FM) == 10110, "FM frequencies in 10 kHz");
    CHECK(stations_freq("1215", BAND_AM) == 1215 && stations_freq("12.5", BAND_AM) == -1, "AM frequencies in kHz");
    CHECK(stations_freq("99.7x", BAND_FM) == -1 && stations_freq("", BAND_FM) == -1, "junk is not a frequency");
    s = stations_lookup(&l, 9970, NULL);
    CHECK(s && !strcmp(s->name, "BBC Radio 1") && !strcmp(s->tile, "BBC R1") && !strcmp(s->logo, "BBC-Radio-1.png"), "99.7 is BBC Radio 1");
    s = stations_lookup(&l, 9700, NULL);
    CHECK(s && !strcmp(s->tile, "Heart") && !strcmp(s->logo, "Heart.png"), "tile defaults to the name; CRLF trimmed");
    s = stations_lookup(&l, 9820, "BBC R1  ");
    CHECK(s && s->freq == 9970, "RDS name finds BBC R1 on another frequency");
    s = stations_lookup(&l, 9820, "bbc r1");
    CHECK(s && s->freq == 9970, "RDS name match ignores case");
    s = stations_lookup(&l, 9700, "BBC R1");
    CHECK(s && !strcmp(s->name, "Heart"), "frequency wins over the RDS name");
    CHECK(!stations_lookup(&l, 9580, "CAPITAL"), "unknown station: none");
    CHECK(!stations_lookup(&l, 9580, ""), "unknown, no RDS: none");
    s = stations_lookup(&l, 10110, NULL);
    CHECK(s && !strcmp(s->tile, "CLASSIC") && !s->logo[0], "no logo is allowed; tile defaults to the RDS name");

    stations_parse("* | HEART | Heart | | Heart.png\n* | | No RDS\n97.4 | COOL FM | Cool FM | | Cool-FM.png\n", BAND_FM, &l);
    CHECK(l.n == 2 && l.bad == 1, "'*' lines need an RDS name");
    s = stations_lookup(&l, 9580, "Heart");
    CHECK(s && !s->freq && !strcmp(s->name, "Heart"), "'*' station found by RDS name on any frequency");
    CHECK(!stations_lookup(&l, 9580, NULL), "'*' station not found by frequency alone");
    s = stations_lookup(&l, 9740, NULL);
    CHECK(s && !strcmp(s->name, "Cool FM"), "frequency lines still found by frequency");

    stations_parse("1215 | | Absolute Radio | Absolute | Absolute-Radio.png\n909 | | BBC 5 Live\n", BAND_AM, &l);
    CHECK(l.n == 2 && !l.bad, "AM list");
    s = stations_lookup(&l, 909, "x");
    CHECK(s && !strcmp(s->name, "BBC 5 Live"), "AM by frequency");

    big[0] = 0;
    for (i = 0; i < 150; i++) snprintf(big + strlen(big), sizeof big - strlen(big), "%d.%d | | S%d\n", 88 + i / 10, i % 10, i);
    stations_parse(big, BAND_FM, &l);
    CHECK(l.n == STATIONS_MAX && l.bad == 150 - STATIONS_MAX, "at most 128 stations");
    memset(big, 'a', 400); big[400] = 0; memcpy(big, "99.7 | | ", 9);
    stations_parse(big, BAND_FM, &l);
    CHECK(l.n == 0 && l.bad == 1, "an over-long line is refused");

    printf("RESULT %s\n", fails ? "FAIL" : "PASS");
    return fails != 0;
}
