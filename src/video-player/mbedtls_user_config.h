/* mbedTLS settings for vp-player on the RCD330 (Linux 3.14.57, glibc 2.15).
 * First car run, 2 December 2026: psa_crypto_init() never returned on the radio, though the same binary ran under ARM
 * emulation on a modern kernel. mbedTLS's platform entropy source asks the kernel first (getrandom, which 3.14 does not
 * have), so randomness comes from /dev/urandom here instead, read by vp_player.c: */
#define MBEDTLS_NO_PLATFORM_ENTROPY         /* no getrandom, no mbedtls_platform_entropy_poll */
#define MBEDTLS_PSA_CRYPTO_EXTERNAL_RNG     /* PSA's random numbers: mbedtls_psa_external_get_random() in vp_player.c */
