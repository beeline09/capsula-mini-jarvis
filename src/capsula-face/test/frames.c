/* Распечатать кадры протокола плагина (u32le длина + JSON) построчно. */
#include <stdio.h>
#include <stdlib.h>

int main(void)
{
	unsigned char h[4];

	while (fread(h, 1, 4, stdin) == 4) {
		size_t n = (size_t)h[0] | (size_t)h[1] << 8 | (size_t)h[2] << 16 | (size_t)h[3] << 24;
		char *b;

		if (!n || n > (1u << 20) || !(b = malloc(n + 1))) {
			fputs("frames: неверная длина кадра\n", stderr);
			return 1;
		}
		if (fread(b, 1, n, stdin) != n) {
			fputs("frames: обрыв кадра\n", stderr);
			return 1;
		}
		b[n] = '\0';
		puts(b);
		free(b);
	}
	return 0;
}
