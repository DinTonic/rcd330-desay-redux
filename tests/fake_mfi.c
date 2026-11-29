/* Emulator-only stand-in for the Apple authentication chip. It is never packaged into the image. */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
static int blob(uint8_t **out, size_t *len, size_t n, int v) {
    *out = malloc(n);
    if (!*out) return -1;
    memset(*out, v, n);
    *len = n;
    return 0;
}
int MFiPlatform_CopyCertificate(uint8_t **out, size_t *len) { return blob(out, len, 908, 0xCE); }
int MFiPlatform_CreateSignature(const void *d, size_t n, uint8_t **out, size_t *len) {
    (void)d;
    return n == 20 ? blob(out, len, 128, 0x51) : -1;
}
