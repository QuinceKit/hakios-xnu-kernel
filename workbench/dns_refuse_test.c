/*
 * The names the virtual network card refuses (drivers/board/dns_refuse.h): right questions, others, and broken frames,
 * each on the heap at its exact length, so that the sanitizer sees a byte read or written past it.
 *
 *   dns_refuse_test SCENARIO
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../drivers/board/dns_refuse.h"

#define LIST "updates.example.com,mesu.example.com"

static int failures;
#define CHECK(cond) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

static uint8_t *
question(const char *name, bool six, size_t *length)
{
	size_t ip = 14, udp = ip + (six ? 40 : 20), at = udp + 8 + 12;
	uint8_t *f = calloc(1, 512), *exact;

	for (int i = 0; i < 12; i++) {
		f[i] = (uint8_t)(i + 1);
	}
	f[12] = six ? 0x86 : 8;
	f[13] = six ? 0xdd : 0;
	f[ip] = six ? 0x60 : 0x45;
	f[ip + (six ? 6 : 9)] = 17;
	for (int i = 0; i < (six ? 32 : 8); i++) {
		f[ip + (six ? 8 : 12) + i] = (uint8_t)(100 + i);
	}
	f[udp] = 0xc0; f[udp + 1] = 1; f[udp + 3] = 53;
	f[udp + 8] = 0xab; f[udp + 9] = 0xcd; f[udp + 10] = 1; f[udp + 13] = 1;
	while (*name) {
		size_t n = strcspn(name, ".");

		f[at++] = (uint8_t)n;
		memcpy(f + at, name, n);
		at += n;
		name += n + (name[n] == '.');
	}
	at++;
	f[at + 1] = 1; f[at + 3] = 1;
	at += 4;
	f[udp + 4] = (uint8_t)((at - udp) >> 8); f[udp + 5] = (uint8_t)(at - udp);
	exact = malloc(at);
	memcpy(exact, f, at);
	free(f);
	*length = at;
	return exact;
}

static bool
refused(const char *name, bool six)
{
	size_t n;
	uint8_t *f = question(name, six, &n), *was = malloc(n);
	bool is;

	memcpy(was, f, n);
	is = dns_refuse(f, n, LIST);
	CHECK(is || memcmp(f, was, n) == 0);
	free(f);
	free(was);
	return is;
}

int
main(int argc, char **argv)
{
	const char *what = argc > 1 ? argv[1] : "";
	size_t n;

	if (!strcmp(what, "names")) {
		CHECK(refused("updates.example.com", false) && refused("mesu.example.com", true));
		CHECK(refused("Updates.EXAMPLE.com", false));
		CHECK(!refused("example.com", false) && !refused("a.updates.example.com", false));
		CHECK(!refused("updates.example.co", false) && !refused("updates.example.comm", false) && !refused("", false));
	} else if (!strcmp(what, "answer")) {
		for (int six = 0; six < 2; six++) {
			uint8_t *f = question("mesu.example.com", six, &n);
			size_t ip = 14, udp = ip + (six ? 40 : 20);

			CHECK(dns_refuse(f, n, LIST));
			CHECK(f[0] == 7 && f[6] == 1);
			CHECK(f[udp + 1] == 53 && f[udp + 2] == 0xc0 && f[udp + 3] == 1);
			CHECK(f[udp + 8] == 0xab && f[udp + 9] == 0xcd && f[udp + 10] == 0x81 && (f[udp + 11] & 15) == 3);
			CHECK(f[ip + (six ? 8 : 12)] == 100 + (six ? 16 : 4));
			if (six) {
				uint32_t sum = 17 + (uint32_t)(n - udp);

				for (size_t i = ip + 8; i < n; i += 2) {
					sum += (uint32_t)f[i] << 8 | (i + 1 < n ? f[i + 1] : 0);
				}
				while (sum >> 16) {
					sum = (sum & 0xffff) + (sum >> 16);
				}
				CHECK(sum == 0xffff);
			}
			/* and an answer is no question */
			CHECK(!dns_refuse(f, n, LIST));
			free(f);
		}
	} else if (!strcmp(what, "broken")) {
		srand(1);
		for (int i = 0; i < 200000; i++) {
			uint8_t *f = question("updates.example.com", i & 1, &n), *cut;
			size_t m = i % 3 == 0 ? (size_t)rand() % (n + 1) : n;

			cut = malloc(m ? m : 1);
			memcpy(cut, f, m);
			for (int k = rand() % 4; m && k > 0; k--) {
				cut[(size_t)rand() % m] = (uint8_t)rand();
			}
			(void)dns_refuse(cut, m, LIST);
			free(cut);
			free(f);
		}
	} else {
		printf("names answer broken\n");
		return 0;
	}
	printf("%s: %s\n", what, failures ? "FAILED" : "ok");
	return failures != 0;
}
