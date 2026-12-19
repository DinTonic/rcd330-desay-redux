/* Settings taken from a card (src/libwcp-carplay/card_conf.c): the values the CarPlay hook reads from card.conf. */
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "card_conf.h"

static int checks, fails;
#define CHECK(c) do { checks++; if (!(c)) { fails++; fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

int main(void) {
    char path[64], v[16];
    long x;
    FILE *f;
    snprintf(path, sizeof path, "/tmp/test_card_conf.%d", (int)getpid());
    CHECK(card_value(path, "WCP_MAX_FPS", v, sizeof v) == -1); /* no file */
    f = fopen(path, "w");
    fputs("# from /media/sdcard0/wcp.conf\nWCP_MAX_FPS=30\r\n  WCP_AUDIO_BUFFER_MS=\"400\" \nWCP_MAX_FPSX=9\nEMPTY=\n"
          "LONG=12345678901234567890\n", f);
    fclose(f);
    CHECK(card_value(path, "WCP_MAX_FPS", v, sizeof v) == 0 && !strcmp(v, "30"));
    CHECK(card_value(path, "WCP_AUDIO_BUFFER_MS", v, sizeof v) == 0 && !strcmp(v, "400"));
    CHECK(card_value(path, "WCP_MAX", v, sizeof v) == -1);      /* a prefix is not a key */
    CHECK(card_value(path, "EMPTY", v, sizeof v) == -1);
    CHECK(card_value(path, "LONG", v, sizeof v) == -1);         /* longer than the space for it */
    CHECK(card_value(path, "MISSING", v, sizeof v) == -1);
    CHECK(card_number("30", 1, 60, &x) == 0 && x == 30);
    CHECK(card_number("0", 0, 1000, &x) == 0 && x == 0);
    CHECK(card_number("61", 1, 60, &x) == -1);
    CHECK(card_number("-5", 0, 60, &x) == -1);
    CHECK(card_number("3x", 1, 60, &x) == -1);
    CHECK(card_number("", 1, 60, &x) == -1);
    CHECK(card_number(" 30", 1, 60, &x) == -1);
    unlink(path);
    printf("%d checks, %d failed\n", checks, fails);
    return fails != 0;
}
