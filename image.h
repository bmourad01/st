/* See LICENSE for license details. */
#include <stddef.h>
#include <stdint.h>

/* decode PNG, JPEG or WebP into BGRA (not premultiplied), NULL on failure */
uint8_t *imgdecode(const uint8_t *, size_t, int *, int *);
/* scale BGRA to the given size, premultiplying alpha */
uint8_t *imgscale(const uint8_t *, int, int, int, int);
