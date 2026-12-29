#ifndef SHA256_H
#define SHA256_H

#include <stdint.h>

struct sha256 {
	uint32_t h[8], n; /* n：已处理的字节数 */
	uint8_t  buf[64];
};

void sha256_init(struct sha256 *s);
void sha256_add(struct sha256 *s, const uint8_t *p, uint32_t n);
void sha256_end(struct sha256 *s, uint8_t out[32]);

#endif
