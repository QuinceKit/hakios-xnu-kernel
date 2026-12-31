/*
 * What an emulated device may not reach of the computer it runs on (drivers/board/host_refuse.h): frames made by hand,
 * each on the heap at its exact length, so that the sanitizer sees a byte read past it.
 *
 *   host_refuse_test SCENARIO
 */
#include <arpa/inet.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../drivers/board/host_refuse.h"

#define SYN     0x02
#define ACK     0x10
#define TCP     6
#define UDP     17
#define PING    1000            /* (ICMP's number depends on the address) */

static int failures;
#define CHECK(cond) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

static const struct host_ports none;

/* a frame to `to`; for a ping `port` is the ICMP type (0: an echo request) */
static uint8_t *
frame_to(const char *to, unsigned protocol, unsigned port, unsigned flags, size_t *length)
{
	bool six = strchr(to, ':') != NULL;
	size_t l4 = 14 + (six ? 40 : 20);
	uint8_t *f;

	*length = l4 + (protocol == TCP ? 20 : 12);
	f = calloc(1, *length);
	for (int i = 0; i < 12; i++) {
		f[i] = (uint8_t)(2 * i + 2);
	}
	f[12] = six ? 0x86 : 8;
	f[13] = six ? 0xdd : 0;
	f[14] = six ? 0x60 : 0x45;
	f[six ? 19 : 17] = (uint8_t)(*length - (six ? l4 : 14));
	f[six ? 20 : 23] = (uint8_t)(protocol == PING ? (six ? 58 : 1) : protocol);
	if (inet_pton(six ? AF_INET6 : AF_INET, six ? "fec0::1234" : "10.0.2.15", f + (six ? 22 : 26)) != 1 ||
	    inet_pton(six ? AF_INET6 : AF_INET, to, f + (six ? 38 : 30)) != 1) {
		abort();
	}
	if (protocol == PING) {
		f[l4] = (uint8_t)(port ? port : six ? 128 : 8);
		return f;
	}
	f[l4] = 0xc0;
	f[l4 + 1] = 1;
	f[l4 + 2] = (uint8_t)(port >> 8);
	f[l4 + 3] = (uint8_t)port;
	if (protocol == TCP) {
		memcpy(f + l4 + 4, "\x01\x02\xff\xff", 4);
		f[l4 + 12] = 5 << 4;
		f[l4 + 13] = (uint8_t)flags;
	} else {
		f[l4 + 5] = 12;
	}
	return f;
}

static bool
refused_with(const char *to, unsigned protocol, unsigned port, unsigned flags, const struct host_ports *open)
{
	size_t n;
	uint8_t *f = frame_to(to, protocol, port, flags, &n);
	bool is = host_refused(f, n, open);

	free(f);
	return is;
}

static bool
refused(const char *to, unsigned protocol, unsigned port, unsigned flags)
{
	return refused_with(to, protocol, port, flags, &none);
}

/* the sum over a part with its checksum in place: 0xffff if that is right */
static uint32_t
sum_of(const uint8_t *at, size_t n, uint32_t sum)
{
	for (size_t i = 0; i < n; i++) {
		sum += i % 2 ? at[i] : (uint32_t)at[i] << 8;
	}
	while (sum >> 16) {
		sum = (sum & 0xffff) + (sum >> 16);
	}
	return sum;
}

static void
addresses(void)
{
	static const char *const shut[] = {
		"10.0.2.2", "10.0.2.4", "10.0.2.100", "10.0.2.255", "255.255.255.255", "127.0.0.1", "127.0.1.1", "0.0.0.0",
		"fec0::2", "fec0::", "fec0::abcd:1:2:3", "ff02::1", "::1", "::", "::ffff:127.0.0.1", "::127.0.0.1",
	};
	static const char *const let[] = {
		"10.0.3.2", "10.1.2.2", "11.0.2.2", "192.168.1.10", "1.1.1.1", "224.0.0.251", "255.255.255.254", "128.0.0.1",
		"fec0:0:0:1::2", "fe80::2", "ff02::2", "ff02::fb", "2001:db8::2", "64:ff9b::7f00:1",
	};

	for (size_t i = 0; i < sizeof(shut) / sizeof(shut[0]); i++) {
		if (!refused(shut[i], TCP, 5432, SYN) || !refused(shut[i], UDP, 5432, 0) || !refused(shut[i], PING, 0, 0)) {
			failures++;
			fprintf(stderr, "FAIL: %s is let through\n", shut[i]);
		}
	}
	for (size_t i = 0; i < sizeof(let) / sizeof(let[0]); i++) {
		if (refused(let[i], TCP, 5432, SYN) || refused(let[i], UDP, 5432, 0) || refused(let[i], PING, 0, 0)) {
			failures++;
			fprintf(stderr, "FAIL: %s is refused\n", let[i]);
		}
	}
}

static void
passes(void)
{
	uint8_t arp[42] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, [12] = 8, 6 };

	for (int six = 0; six < 2; six++) {
		const char *host = six ? "fec0::2" : "10.0.2.2", *dns = six ? "fec0::3" : "10.0.2.3";

		/* answers to a connection that came in, over QEMU's hostfwd */
		CHECK(!refused(host, TCP, 40000, SYN | ACK) && !refused(host, TCP, 40000, ACK));
		CHECK(!refused(host, TCP, 40000, ACK | 1) && !refused(host, TCP, 40000, 4));
		/* (a beginning with other flags beside it is one) */
		CHECK(refused(host, TCP, 40000, SYN | 0xc0) && refused(host, TCP, 40000, SYN | 1));
		/* the DNS server, at its port only */
		CHECK(!refused(dns, UDP, 53, 0) && !refused(dns, TCP, 53, SYN));
		CHECK(refused(dns, UDP, 5353, 0) && refused(dns, TCP, 80, SYN));
		CHECK(refused(host, UDP, 53, 0) && refused(host, TCP, 53, SYN));
	}
	CHECK(!refused("10.0.2.2", UDP, 67, 0) && !refused("255.255.255.255", UDP, 67, 0) && !refused("fec0::2", UDP, 547, 0));
	CHECK(refused("10.0.2.2", TCP, 67, SYN) && refused("10.0.2.4", UDP, 67, 0) && refused("127.0.0.1", UDP, 67, 0));
	/* ICMP that is no ping, neighbour discovery with it */
	CHECK(!refused("10.0.2.2", PING, 3, 0) && !refused("fec0::2", PING, 135, 0) && !refused("fec0::2", PING, 136, 0));
	CHECK(!refused("ff02::1", PING, 136, 0) && !refused("fec0::2", PING, 1, 0));
	CHECK(!host_refused(arp, sizeof(arp), &none));
	/* other protocols, and IPv6 with more headers */
	CHECK(refused("10.0.2.2", 47, 0, 0) && refused("fec0::2", 0, 0, 0) && refused("fec0::2", 44, 0, 0));
}

static void
ports(void)
{
	struct host_ports open;
	char list[256] = "";

	CHECK(host_ports_read("", &open) && !open.all && open.count == 0);
	CHECK(host_ports_read("all", &open) && open.all);
	CHECK(!refused_with("10.0.2.2", TCP, 1, SYN, &open) && !refused_with("fec0::2", PING, 0, 0, &open));
	CHECK(host_ports_read("3000,8080,65535", &open) && open.count == 3);
	for (int six = 0; six < 2; six++) {
		const char *host = six ? "fec0::2" : "10.0.2.2";

		CHECK(!refused_with(host, TCP, 3000, SYN, &open) && !refused_with(host, UDP, 8080, 0, &open));
		CHECK(!refused_with(host, TCP, 65535, SYN, &open));
		CHECK(refused_with(host, TCP, 3001, SYN, &open) && refused_with(host, UDP, 80, 0, &open));
		CHECK(refused_with(host, PING, 0, 0, &open));
	}
	static const char *const wrong[] = { "0", "65536", "99999999999", "3000,", ",3000", "3000,,80", "3000 80", "80x", "All", "all,80", "-1" };

	for (size_t i = 0; i < sizeof(wrong) / sizeof(wrong[0]); i++) {
		CHECK(!host_ports_read(wrong[i], &open) && !open.all && open.count == 0);
	}
	for (int i = 0; i < HOST_PORTS_MAX; i++) {
		strcat(list, i ? ",65535" : "65535");
	}
	CHECK(host_ports_read(list, &open) && open.count == HOST_PORTS_MAX);
	strcat(list, ",1");
	CHECK(!host_ports_read(list, &open) && open.count == 0);
}

static void
pieces(void)
{
	size_t n;
	uint8_t *f;

	/* TCP in pieces: never, whatever its flags seem to be */
	for (int which = 0; which < 3; which++) {
		f = frame_to("10.0.2.2", TCP, 5432, ACK, &n);
		f[20] = which == 0 ? 0x20 : 0;
		f[21] = which == 0 ? 0 : (uint8_t)which;
		CHECK(host_refused(f, n, &none));
		free(f);
	}
	/* a datagram's first piece is judged by its port; the rest has none */
	f = frame_to("10.0.2.2", UDP, 5432, 0, &n);
	f[20] = 0x20;
	CHECK(host_refused(f, n, &none));
	f[21] = 1;
	CHECK(!host_refused(f, n, &none));
	free(f);
	/* and elsewhere pieces are nobody's business */
	f = frame_to("1.1.1.1", TCP, 5432, SYN, &n);
	f[20] = 0x20;
	CHECK(!host_refused(f, n, &none));
	free(f);
	/* a header with options: the ports are behind them */
	f = calloc(1, 14 + 24 + 20);
	uint8_t *plain = frame_to("10.0.2.2", TCP, 5432, SYN, &n);
	memcpy(f, plain, 34);
	memcpy(f + 38, plain + 34, 20);
	f[14] = 0x46;
	CHECK(host_refused(f, 14 + 24 + 20, &none));
	f[38 + 13] = SYN | ACK;
	CHECK(!host_refused(f, 14 + 24 + 20, &none));
	f[14] = 0x44;                   /* a header shorter than one */
	CHECK(host_refused(f, 14 + 24 + 20, &none));
	free(plain);
	free(f);
}

static void
answers(void)
{
	uint8_t a[HOST_REFUSAL_MAX];
	size_t n, m;

	for (int six = 0; six < 2; six++) {
		const char *host = six ? "fec0::2" : "10.0.2.2";
		size_t from = six ? 22 : 26, to = six ? 38 : 30, size = six ? 16 : 4, l4 = six ? 54 : 34;

		for (int kind = 0; kind < 3; kind++) {
			unsigned protocol = kind == 0 ? TCP : kind == 1 ? UDP : PING, number = kind == 0 ? TCP : six ? 58 : 1;
			uint8_t *f = frame_to(host, protocol, protocol == PING ? 0 : 5432, SYN, &n);

			m = host_refusal(f, n, a);
			CHECK(m == l4 + (kind == 0 ? 20 : 8 + (l4 - 14) + 8));
			CHECK(!memcmp(a, f + 6, 6) && !memcmp(a + 6, f, 6) && !memcmp(a + 12, f + 12, 2));
			CHECK(!memcmp(a + from, f + to, size) && !memcmp(a + to, f + from, size));
			CHECK(a[six ? 20 : 23] == number);
			CHECK((six ? a[19] + l4 : a[17] + 14u) == m);
			CHECK(six || sum_of(a + 14, 20, 0) == 0xffff);
			if (kind == 0 || six) {
				CHECK(sum_of(a + from, m - from, (uint32_t)(m - l4) + number) == 0xffff);
			} else {
				CHECK(sum_of(a + l4, m - l4, 0) == 0xffff);
			}
			if (kind == 0) {
				CHECK(!memcmp(a + l4, f + l4 + 2, 2) && !memcmp(a + l4 + 2, f + l4, 2));
				CHECK(!memcmp(a + l4 + 8, "\x01\x03\x00\x00", 4) && a[l4 + 12] == 0x50 && a[l4 + 13] == 0x14);
			} else {
				CHECK(a[l4] == (six ? 1 : 3) && a[l4 + 1] == (six ? 4 : 3));
				CHECK(!memcmp(a + l4 + 8, f + 14, l4 - 14 + 8));
			}
			/* the answer itself, had it to go the other way, is no beginning of anything */
			CHECK(host_refusal(a, m, a) == 0 || kind != 0);
			f[0] |= 1;              /* sent to many: no answer */
			CHECK(host_refusal(f, n, a) == 0);
			free(f);
		}
	}
	/* the longest IPv4 header there is, which fills the room for an answer */
	uint8_t *f = calloc(1, 14 + 60 + 8);
	f[12] = 8; f[14] = 0x4f; f[23] = UDP;
	uint8_t *exact = malloc(HOST_REFUSAL_MAX);
	CHECK(host_refusal(f, 14 + 60 + 8, exact) == HOST_REFUSAL_MAX);
	free(exact);
	free(f);
}

/* cut at every length: what leads to the computer and cannot be judged is refused */
static void
cut(void)
{
	static const char *const hosts[] = { "10.0.2.2", "fec0::2" };

	for (int i = 0; i < 6; i++) {
		size_t n, whole = i / 2 == 0 ? 20 : 8;
		uint8_t *f = frame_to(hosts[i & 1], i / 2 == 0 ? TCP : i / 2 == 1 ? UDP : PING, i / 2 == 2 ? 3 : 40000, ACK, &n);
		size_t l4 = i & 1 ? 54 : 34;
		struct host_ports open = { .count = 1, .port = { 40000 } };

		for (size_t m = 0; m <= n; m++) {
			uint8_t *part = malloc(m ? m : 1), answer[HOST_REFUSAL_MAX];

			memcpy(part, f, m);
			CHECK(host_refused(part, m, &open) == (m >= 14 && m < l4 + whole));
			(void)host_refusal(part, m, answer);
			free(part);
		}
		free(f);
	}
}

static void
broken(void)
{
	static const char *const hosts[] = { "10.0.2.2", "fec0::2", "10.0.2.3", "1.1.1.1" };
	static const unsigned protocols[] = { TCP, UDP, PING };

	srand(1);
	for (int i = 0; i < 300000; i++) {
		size_t n, m;
		uint8_t *f = frame_to(hosts[i & 3], protocols[i % 3], 5432, SYN, &n), *part, answer[HOST_REFUSAL_MAX];

		m = i % 5 == 0 ? (size_t)rand() % (n + 1) : n;
		part = malloc(m ? m : 1);
		memcpy(part, f, m);
		for (int k = rand() % 4; m && k > 0; k--) {
			part[(size_t)rand() % m] = (uint8_t)rand();
		}
		(void)host_refused(part, m, &none);
		CHECK(host_refusal(part, m, answer) <= sizeof(answer));
		free(part);
		free(f);
	}
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "addresses", addresses }, { "passes", passes }, { "ports", ports }, { "pieces", pieces },
		{ "answers", answers }, { "cut", cut }, { "broken", broken },
	};
	const size_t count = sizeof(scenarios) / sizeof(scenarios[0]);

	for (size_t i = 0; i < count; i++) {
		if (argc > 1 && !strcmp(argv[1], scenarios[i].name)) {
			scenarios[i].run();
			printf("%s: %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures != 0;
		}
		if (argc < 2) {
			printf("%s%s", scenarios[i].name, i + 1 < count ? " " : "\n");
		}
	}
	return argc > 1;
}
