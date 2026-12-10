/* FIPS 180-4 / NIST CSRC example vectors for the oracle's SHA-256. */
#include <stdio.h>
#include <string.h>

#include "sha256.h"

static int check(const char *msg, size_t reps, const char *want)
{
	sha256_ctx c;
	uint8_t d[32];
	char hex[65];
	sha256_init(&c);
	for (size_t i = 0; i < reps; i++)
		sha256_update(&c, msg, strlen(msg));
	sha256_final(&c, d);
	sha256_hex(d, hex);
	if (strcmp(hex, want)) {
		fprintf(stderr, "sha256 mismatch: got %s want %s\n", hex, want);
		return 1;
	}
	return 0;
}

int main(void)
{
	int bad = 0;
	bad |= check("", 1, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
	bad |= check("abc", 1, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
	bad |= check("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq", 1,
	             "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
	bad |= check("a", 1000000, "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
	if (!bad)
		puts("sha256: ok");
	return bad;
}
