/*
 * Host names the device is not to reach: a DNS question for one is answered here, "no such name", and never sent.
 * /etc/hosts does not do: iOS's downloads (nsurlsessiond) went to a server whose name led nowhere there.
 *
 * Plain C over one Ethernet frame, IPv4 or IPv6, UDP to port 53, one question. Anything else is left alone.
 */
#ifndef DNS_REFUSE_H
#define DNS_REFUSE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* whether `name` (`length` letters, no dot at the end) is one of `list`, which has commas between */
static inline bool
dns_name_listed(const char *name, size_t length, const char *list)
{
	while (*list != 0) {
		size_t i = 0;

		while (list[i] != 0 && list[i] != ',' && i < length &&
		    (name[i] >= 'A' && name[i] <= 'Z' ? name[i] + 32 : name[i]) == list[i]) {
			i++;
		}
		if (i == length && i != 0 && (list[i] == 0 || list[i] == ',')) {
			return true;
		}
		while (*list != 0 && *list != ',') {
			list++;
		}
		list += *list == ',';
	}
	return false;
}

static inline void
dns_swap(uint8_t *a, uint8_t *b, size_t n)
{
	while (n-- > 0) {
		uint8_t t = a[n];

		a[n] = b[n];
		b[n] = t;
	}
}

/* Make of the question in `frame` its answer, in place and of the same length; false, and nothing changed, if it is none
 * for a name of `list`. */
static inline bool
dns_refuse(uint8_t *frame, size_t length, const char *list)
{
	size_t ip = 14, udp, dns, at, n = 0, size;
	char name[256];
	bool six;

	if (length < ip + 20 + 8 + 12) {
		return false;
	}
	six = frame[12] == 0x86 && frame[13] == 0xdd;
	if (six) {
		udp = ip + 40;
		if (frame[ip] >> 4 != 6 || frame[ip + 6] != 17) {
			return false;
		}
	} else {
		udp = ip + (size_t)(frame[ip] & 15) * 4;
		if (frame[12] != 8 || frame[13] != 0 || frame[ip] >> 4 != 4 || udp < ip + 20 || frame[ip + 9] != 17 ||
		    (frame[ip + 6] & 0x3f) != 0 || frame[ip + 7] != 0) {    /* (nor a piece of one) */
			return false;
		}
	}
	dns = udp + 8;
	if (length < dns + 12 || frame[udp + 2] != 0 || frame[udp + 3] != 53) {
		return false;
	}
	size = (size_t)frame[udp + 4] << 8 | frame[udp + 5];
	/* a question (QR 0, opcode 0), and one */
	if (size < 8 + 12 || udp + size > length || (frame[dns + 2] & 0xf8) != 0 || frame[dns + 4] != 0 || frame[dns + 5] != 1) {
		return false;
	}
	for (at = dns + 12; at < udp + size && frame[at] != 0;) {
		size_t part = frame[at++];

		if (part > 63 || at + part >= udp + size || n + part + 1 > sizeof(name)) {
			return false;
		}
		if (n != 0) {
			name[n++] = '.';
		}
		while (part-- > 0) {
			name[n++] = (char)frame[at++];
		}
	}
	if (at + 5 > udp + size || !dns_name_listed(name, n, list)) {
		return false;
	}
	frame[dns + 2] |= 0x80;                 /* an answer ... */
	frame[dns + 3] = 0x83;                  /* ... from one that asks others: no such name */
	dns_swap(frame, frame + 6, 6);
	if (six) {
		dns_swap(frame + ip + 8, frame + ip + 24, 16);
	} else {
		dns_swap(frame + ip + 12, frame + ip + 16, 4);  /* (the header's checksum stays right) */
	}
	dns_swap(frame + udp, frame + udp + 2, 2);
	frame[udp + 6] = frame[udp + 7] = 0;    /* no checksum, which IPv4 allows */
	if (six) {
		uint32_t sum = 17 + (uint32_t)size;

		for (size_t i = ip + 8; i < udp + size; i++) {
			sum += (i - ip) % 2 == 0 ? (uint32_t)frame[i] << 8 : frame[i];
		}
		while (sum >> 16 != 0) {
			sum = (sum & 0xffff) + (sum >> 16);
		}
		sum = ~sum & 0xffff;
		sum = sum == 0 ? 0xffff : sum;
		frame[udp + 6] = (uint8_t)(sum >> 8);
		frame[udp + 7] = (uint8_t)sum;
	}
	return true;
}

#endif /* DNS_REFUSE_H */
