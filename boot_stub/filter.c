// SPDX-License-Identifier: 0BSD
#include <stdio.h>
#include <stdlib.h>
#include "filter.h"
#define MAX_IMAGE_BYTES (52u * 1024u * 1024u)
static uint32_t words[MAX_IMAGE_BYTES / 4];
int main(int argc, char **argv) {
	if (argc != 2)
		return 2;
	size_t n = fread(words, 1, sizeof(words), stdin);
	if (n < 64 || (n & 3u) || fgetc(stdin) != EOF)
		return 2;
	filter(words, n / 4, argv[1][0] == 'e');
	return fwrite(words, 1, n, stdout) != n;
}
