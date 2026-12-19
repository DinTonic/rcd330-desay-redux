/* Settings taken from a card (card_conf.h). */
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "card_conf.h"

int card_value(const char *path, const char *key, char *out, size_t n) {
    char b[4097], *line, *next;
    size_t klen = strlen(key);
    ssize_t r;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    r = read(fd, b, sizeof b - 1);
    close(fd);
    if (r <= 0) return -1;
    b[r] = 0;
    for (line = b; line; line = next) {
        char *v, *end;
        next = strchr(line, '\n');
        if (next) *next++ = 0;
        while (*line == ' ' || *line == '\t') line++;
        if (strncmp(line, key, klen) || line[klen] != '=') continue;
        v = line + klen + 1;
        end = v + strlen(v);
        while (end > v && (end[-1] == '\r' || end[-1] == ' ' || end[-1] == '\t')) end--;
        if (end - v >= 2 && ((*v == '"' && end[-1] == '"') || (*v == '\'' && end[-1] == '\''))) { v++; end--; }
        if (end == v || (size_t)(end - v) >= n) return -1;
        memcpy(out, v, (size_t)(end - v));
        out[end - v] = 0;
        return 0;
    }
    return -1;
}

int card_number(const char *s, long lo, long hi, long *v) {
    char *e;
    long x;
    if (!s || *s < '0' || *s > '9') return -1;
    errno = 0;
    x = strtol(s, &e, 10);
    if (*e || errno || x < lo || x > hi) return -1;
    *v = x;
    return 0;
}
