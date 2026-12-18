/*
 * Settings taken from a card (docs/switches-and-logs.md, "Settings from a card"): wcp-init copies the allowed keys of
 * a card's wcp.conf to /storage/data/wcp/card.conf, and the CarPlay hook reads them at the start of each wireless
 * session. Natively tested (tests/c/test_card_conf.c).
 */
#ifndef CARD_CONF_H
#define CARD_CONF_H
#include <stddef.h>

/* KEY's value in the KEY=VALUE file at path (at most 4 KB; blank lines and # comments skipped; spaces and quotes
 * around the value removed). 0 with the value in out, or -1: no file, no such key, or an empty value. */
int card_value(const char *path, const char *key, char *out, size_t n);
/* A whole number within lo..hi, as text with nothing else: 0 with *v set, or -1. */
int card_number(const char *s, long lo, long hi, long *v);

#endif
