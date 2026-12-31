/*
 * The computer an emulated device runs on is not to be reached by its apps, unless a port was opened for them.
 * QEMU's user network leads some addresses to that computer's own 127.0.0.1, where databases and development servers
 * listen that trust whoever can reach them.
 *
 * Which addresses, from libslirp's sotranslate_out() (4.0.0, 4.7.0 and 4.9.1 were read) with QEMU's own defaults:
 *   10.0.2.2, 255.255.255.255   in every version; the older ones take all of 10.0.2.0/24
 *   fec0::/64, ff02::1          all of them, in every version (the older ones: without ff02::1)
 *   10.0.2.3, fec0::3           the DNS server: port 53 leads to the computer's, and in older versions every port does
 * and 127.0.0.0/8, 0.0.0.0/8, ::/96 and ::ffff:0:0/96, which the computer's own sockets would take for itself.
 *
 * Passed all the same: DHCP, DNS, neighbour discovery, and what is not the beginning of a TCP connection, for the
 * answers to those that come in (QEMU's hostfwd, over which the device's SSH server is reached).
 *
 * Plain C over the start of one Ethernet frame. What is too short to be judged is refused.
 */
#ifndef HOST_REFUSE_H
#define HOST_REFUSE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define HOST_PORTS_MAX          32
#define HOST_REFUSE_LOOK        160     /* of a frame, as much as is looked at and quoted */
#define HOST_REFUSAL_MAX        110     /* the longest answer: Ethernet 14, IP 20 + 8 + 60 + 8 or 40 + 8 + 40 + 8 */

struct host_ports {
	bool            all;
	unsigned        count;
	uint16_t        port[HOST_PORTS_MAX];
};

/* "all", or port numbers with commas between. False, and none is open, if it is anything else. */
static inline bool
host_ports_read(const char *list, struct host_ports *open)
{
	open->all = list[0] == 'a' && list[1] == 'l' && list[2] == 'l' && list[3] == 0;
	open->count = 0;
	if (open->all || *list == 0) {
		return true;
	}
	for (;; list++) {
		uint32_t port = 0;
		unsigned digits = 0;

		for (; *list >= '0' && *list <= '9' && digits < 6; list++, digits++) {
			port = port * 10 + (uint32_t)(*list - '0');
		}
		if (port == 0 || port > 65535 || (*list != 0 && *list != ',') || open->count == HOST_PORTS_MAX) {
			open->count = 0;
			return false;
		}
		open->port[open->count++] = (uint16_t)port;
		if (*list == 0) {
			return true;
		}
	}
}

static inline bool
host_port_open(const struct host_ports *open, unsigned port)
{
	for (unsigned i = 0; i < open->count; i++) {
		if (open->port[i] == port) {
			return true;
		}
	}
	return false;
}

static inline bool
host_zero(const uint8_t *at, size_t n)
{
	while (n > 0 && at[n - 1] == 0) {
		n--;
	}
	return n == 0;
}

/* whether the IPv4 address leads to the computer */
static inline bool
host_address4(const uint8_t *a)
{
	return (a[0] == 10 && a[1] == 0 && a[2] == 2) || a[0] == 127 || a[0] == 0 || (a[0] & a[1] & a[2] & a[3]) == 255;
}

/* ... and the IPv6 address */
static inline bool
host_address6(const uint8_t *a)
{
	return (a[0] == 0xfe && a[1] == 0xc0 && host_zero(a + 2, 6)) ||
	       (a[0] == 0xff && a[1] == 2 && host_zero(a + 2, 13) && a[15] == 1) ||
	       (host_zero(a, 10) && (a[10] & a[11]) == (a[10] | a[11]) && (a[10] == 0 || a[10] == 255));
}

/* Is the frame, of which the first `length` bytes are at `frame`, one that is not to be sent? */
static inline bool
host_refused(const uint8_t *frame, size_t length, const struct host_ports *open)
{
	const uint8_t *ip = frame + 14, *to;
	size_t l4;
	unsigned protocol, port, piece = 0;
	bool six, more = false, dns, dhcp;

	if (open->all || length < 14) {
		return false;
	}
	six = frame[12] == 0x86 && frame[13] == 0xdd;
	if (!six && (frame[12] != 8 || frame[13] != 0)) {
		return false;                   /* ARP, and what QEMU's network does not know */
	}
	if (length < 14u + (six ? 40 : 20) || ip[0] >> 4 != (six ? 6 : 4)) {
		return true;
	}
	if (six) {
		to = ip + 24;
		if (!host_address6(to)) {
			return false;
		}
		l4 = 14 + 40;
		protocol = ip[6];               /* (one with more headers before TCP or UDP is refused below) */
		dns = to[0] == 0xfe && host_zero(to + 8, 7) && to[15] == 3;
		dhcp = to[0] == 0xfe && host_zero(to + 8, 7) && to[15] == 2;
	} else {
		to = ip + 16;
		if (!host_address4(to)) {
			return false;
		}
		l4 = 14 + (size_t)(ip[0] & 15) * 4;
		protocol = ip[9];
		piece = (unsigned)(ip[6] & 0x1f) << 8 | ip[7];
		more = (ip[6] & 0x20) != 0;
		dns = to[0] == 10 && to[3] == 3;
		dhcp = (to[0] == 10 && to[3] == 2) || to[0] == 255;
	}
	if (l4 < 14 + 20) {
		return true;
	}
	if (protocol == 6) {
		/* (in pieces its flags could be put together otherwise than they look here; nobody sends it so) */
		if (piece != 0 || more || length < l4 + 20) {
			return true;
		}
		if ((frame[l4 + 13] & 0x12) != 0x02) {
			return false;           /* not the beginning of a connection */
		}
	} else if (protocol == 17) {
		if (piece != 0) {
			return false;           /* worth nothing without the first piece, which has the ports */
		}
		if (length < l4 + 8) {
			return true;
		}
	} else if (protocol == (six ? 58 : 1)) {
		if (piece != 0) {
			return false;
		}
		return length < l4 + 8 || frame[l4] == (six ? 128 : 8);         /* a ping */
	} else {
		return true;
	}
	port = (unsigned)frame[l4 + 2] << 8 | frame[l4 + 3];
	return !(dns && port == 53) && !(dhcp && protocol == 17 && port == (six ? 547 : 67)) && !host_port_open(open, port);
}

static inline void
host_copy(uint8_t *to, const uint8_t *from, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		to[i] = from[i];
	}
}

/* the Internet's checksum of `n` bytes, begun with `sum`, into the two bytes at `into` (which are 0 until then) */
static inline void
host_checksum(uint8_t *into, const uint8_t *at, size_t n, uint32_t sum)
{
	for (size_t i = 0; i < n; i++) {
		sum += i % 2 == 0 ? (uint32_t)at[i] << 8 : at[i];
	}
	while (sum >> 16 != 0) {
		sum = (sum & 0xffff) + (sum >> 16);
	}
	into[0] = (uint8_t)(~sum >> 8);
	into[1] = (uint8_t)~sum;
}

/*
 * The answer to a refused frame, so that the app is told at once and does not wait: for TCP a reset, for the rest ICMP's
 * "port unreachable". Its length, or 0 where there is none to give: sent to many, or not whole.
 */
static inline size_t
host_refusal(const uint8_t *frame, size_t length, uint8_t answer[HOST_REFUSAL_MAX])
{
	bool six, tcp;
	size_t head, l4, size, quoted;
	uint8_t *ip = answer + 14, *a;

	if (length < 14 + 20 || (frame[0] & 1) != 0) {
		return 0;
	}
	six = frame[12] == 0x86;
	head = six ? 40 : 20;
	l4 = 14 + (six ? 40 : (size_t)(frame[14] & 15) * 4);
	if (l4 < 14 + head || length < l4 + 8) {
		return 0;
	}
	tcp = frame[six ? 14 + 6 : 14 + 9] == 6;
	if (tcp && (length < l4 + 20 || (frame[l4 + 13] & 0x12) != 0x02)) {
		return 0;
	}
	quoted = l4 - 14 + 8;
	size = tcp ? 20 : 8 + quoted;
	for (size_t i = 0; i < 14 + head + size; i++) {
		answer[i] = 0;
	}
	host_copy(answer, frame + 6, 6);
	host_copy(answer + 6, frame, 6);
	host_copy(answer + 12, frame + 12, 2);
	a = ip + head;
	if (tcp) {
		uint32_t next = ((uint32_t)frame[l4 + 4] << 24 | (uint32_t)frame[l4 + 5] << 16 | (uint32_t)frame[l4 + 6] << 8 |
		    frame[l4 + 7]) + 1;

		host_copy(a, frame + l4 + 2, 2);
		host_copy(a + 2, frame + l4, 2);
		a[8] = (uint8_t)(next >> 24);
		a[9] = (uint8_t)(next >> 16);
		a[10] = (uint8_t)(next >> 8);
		a[11] = (uint8_t)next;
		a[12] = 5 << 4;
		a[13] = 0x14;                   /* RST, ACK */
	} else {
		a[0] = six ? 1 : 3;             /* unreachable: ... */
		a[1] = six ? 4 : 3;             /* ... the port */
		host_copy(a + 8, frame + 14, quoted);
	}
	if (six) {
		ip[0] = 0x60;
		ip[5] = (uint8_t)size;
		ip[6] = tcp ? 6 : 58;
		ip[7] = 64;
		host_copy(ip + 8, frame + 14 + 24, 16);
		host_copy(ip + 24, frame + 14 + 8, 16);
	} else {
		ip[0] = 0x45;
		ip[3] = (uint8_t)(head + size);
		ip[6] = 0x40;                   /* not to be cut in pieces */
		ip[8] = 64;
		ip[9] = tcp ? 6 : 1;
		host_copy(ip + 12, frame + 14 + 16, 4);
		host_copy(ip + 16, frame + 14 + 12, 4);
		host_checksum(ip + 10, ip, 20, 0);
	}
	if (six || tcp) {
		/* with the addresses, which lie right before it, the protocol and the length */
		size_t both = six ? 32 : 8;

		host_checksum(a + (tcp ? 16 : 2), a - both, both + size, (uint32_t)size + (tcp ? 6 : 58));
	} else {
		host_checksum(a + 2, a, size, 0);
	}
	return 14 + head + size;
}

#endif /* HOST_REFUSE_H */
