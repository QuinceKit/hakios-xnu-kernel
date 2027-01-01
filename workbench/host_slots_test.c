/*
 * Who gets which part of the memory shared with the computer QEMU runs on (drivers/iokit/host_slots.h), with the test as
 * the computer's program and as the VM that knows whether a slot's memory is still in use.
 *
 *   host_slots_test SCENARIO
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../drivers/iokit/host_slots.h"

static int failures;
#define CHECK(cond) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

static const void *clients[HOST_SLOTS];
static struct host_given given[HOST_SLOTS];
static bool kept[HOST_SLOTS];           /* a program still has the slot's memory */
static const char who[64];              /* (a client is an address) */

static bool unused(unsigned slot) { return !kept[slot]; }
static int give(int client, bool screen) { return host_slot_give(clients, given, &who[client], 100u + (uint32_t)client, screen, unused); }
static void leave(int client) { host_slot_leave(clients, given, &who[client]); }

/* the slots lie one after another between the first page and the screen, on an app's pages */
static void
places(void)
{
	static const uint64_t windows[] = { 128ull << 20, 256ull << 20, 512ull << 20, 1ull << 30, 8ull << 30 };

	for (unsigned w = 0; w < sizeof(windows) / sizeof(windows[0]); w++) {
		const uint64_t size = windows[w], end = size >= 256ull << 20 ? size - HOST_SCREEN_BYTES : size;

		CHECK(host_slot_at(size, 0) == HOST_PAGE);
		for (unsigned i = 0; i < HOST_SLOTS; i++) {
			CHECK(host_slot_at(size, i) % HOST_PAGE == 0);
			CHECK(host_slot_at(size, i) + host_slot_size(size) == host_slot_at(size, i + 1));
		}
		CHECK(host_slot_at(size, HOST_SLOTS) <= end);
		CHECK(end - host_slot_at(size, HOST_SLOTS) < HOST_SLOTS * HOST_PAGE);
	}
	CHECK(host_slot_size(0) == 0 && host_slot_size(HOST_PAGE - 1) == 0 && host_slot_size(HOST_PAGE) == 0);
	/* (as metal-gpu works it out for the window iosemu makes) */
	CHECK(host_slot_size(512ull << 20) == (((480ull << 20) - 16384) / 9 & ~16383ull));
	CHECK(offsetof(struct host_page, given) == 272 && sizeof(struct host_given) == 16);
	CHECK(offsetof(struct host_page, roles_known) == 416 && offsetof(struct host_page, role) == 420);
	CHECK(sizeof(struct host_page) <= 4096);
}

/* each client has its own, and all are given out before one is refused */
static void
alone(void)
{
	bool had[HOST_SLOTS] = { false };

	CHECK(host_slot_of(clients, &who[0]) == -1 && host_slot_of(clients, NULL) == -1);
	for (int i = 0; i < HOST_SLOTS; i++) {
		int slot = give(i, false);

		CHECK(slot >= 0 && slot < HOST_SLOTS && !had[slot]);
		if (slot < 0) {
			return;
		}
		had[slot] = true;
		CHECK(host_slot_of(clients, &who[i]) == slot);
		CHECK(given[slot].owner == 100u + (uint32_t)i && given[slot].screen == 0);
	}
	CHECK(give(20, false) == -1 && host_slot_of(clients, &who[20]) == -1);
	leave(20);                                      /* (it has none: nobody loses his) */
	for (int i = 0; i < HOST_SLOTS; i++) {
		CHECK(host_slot_of(clients, &who[i]) >= 0);
	}
	leave(4);
	CHECK(host_slot_of(clients, &who[4]) == -1);
	CHECK(give(20, false) == 4 && given[4].owner == 120);
}

/* it is mapped only once the computer's program has emptied it for this client */
static void
empty(void)
{
	int slot = give(0, false);

	CHECK(slot == 0 && !host_slot_ready(given, 0));
	given[0].taken = given[0].opened;
	CHECK(host_slot_ready(given, 0));
	leave(0);
	CHECK(given[0].owner == 0);
	CHECK(give(1, false) == 0 && !host_slot_ready(given, 0));
	given[0].taken = given[0].opened - 1;           /* (an answer to the client before) */
	CHECK(!host_slot_ready(given, 0));
	given[0].taken = given[0].opened;
	CHECK(host_slot_ready(given, 0));
	/* the number goes round */
	leave(1);
	given[0].opened = given[0].taken = UINT32_MAX;
	CHECK(give(2, false) == 0 && given[0].opened == 0 && !host_slot_ready(given, 0));
}

/* a slot whose memory a program kept is nobody's until it lets go */
static void
kept_memory(void)
{
	CHECK(give(0, false) == 0 && give(1, false) == 1);
	kept[0] = kept[1] = true;
	leave(0);
	const uint32_t opened = given[0].opened;
	CHECK(give(2, false) == 2);
	CHECK(given[0].opened == opened && given[0].owner == 0);
	for (int i = 3; i < HOST_SLOTS; i++) {
		CHECK(give(i, false) == i);
	}
	CHECK(give(20, false) == -1);
	kept[0] = false;
	CHECK(give(20, false) == 0 && given[0].opened == opened + 1);
}

/* the screen is one client's at a time, and the window server's only */
static void
screen(void)
{
	CHECK(give(0, false) == 0 && given[0].screen == 0);
	CHECK(give(1, true) == 1 && given[1].screen == 1);
	CHECK(give(2, true) == 2 && given[2].screen == 0);
	leave(1);
	CHECK(given[1].screen == 0);
	CHECK(give(3, false) == 1 && given[1].screen == 0);
	CHECK(give(4, true) == 3 && given[3].screen == 1);
	/* (a lower slot than the one that has it) */
	leave(0);
	CHECK(give(5, true) == 0 && given[0].screen == 0);
}

/* each program's role is its own: not one before it had any, nor of the one that had the slot before */
static uint32_t role_by_owner[200];
static uint32_t role_of(uint32_t owner) { return role_by_owner[owner]; }

static void
roles(void)
{
	static struct host_page page;

	host_slot_roles(clients, &page, role_of);
	CHECK(page.roles_known == 0);
	CHECK(host_slot_give(clients, page.given, &who[0], 100, false, unused) == 0);
	CHECK(host_slot_give(clients, page.given, &who[1], 101, false, unused) == 1);
	host_slot_roles(clients, &page, role_of);
	CHECK(page.roles_known == 0 && page.role[0] == 0);
	role_by_owner[100] = 2;
	role_by_owner[101] = 7;
	role_by_owner[0] = 7;                           /* (nobody's slot is not asked about) */
	host_slot_roles(clients, &page, role_of);
	CHECK(page.roles_known == 1 && page.role[0] == 2 && page.role[1] == 7 && page.role[2] == 0);
	/* the one in front ends, and another gets its slot */
	host_slot_leave(clients, page.given, &who[1]);
	host_slot_roles(clients, &page, role_of);
	CHECK(page.role[1] == 0 && page.roles_known == 1);
	CHECK(host_slot_give(clients, page.given, &who[2], 102, false, unused) == 1);
	host_slot_roles(clients, &page, role_of);
	CHECK(page.role[1] == 0 && page.role[0] == 2);
}

/* any order of all this: never two with one slot, two with the screen, or a slot that is still in use given out */
static void
any_order(void)
{
	srand(1);
	for (int round = 0; round < 300000; round++) {
		int client = rand() % 24, slot = host_slot_of(clients, &who[client]), servers = 0;

		if (rand() % 8 == 0) {
			int i = rand() % HOST_SLOTS;

			kept[i] = clients[i] == NULL && !kept[i] && rand() % 2;
		} else if (slot >= 0) {
			leave(client);
			kept[slot] = rand() % 4 == 0;
		} else if ((slot = give(client, rand() % 4 == 0)) >= 0) {
			CHECK(!kept[slot] && !host_slot_ready(given, (unsigned)slot));
			given[slot].taken = given[slot].opened;
		} else {
			for (int i = 0; i < HOST_SLOTS; i++) {
				CHECK(clients[i] != NULL || kept[i]);
			}
		}
		for (int i = 0; i < HOST_SLOTS; i++) {
			CHECK((clients[i] != NULL) == (given[i].owner != 0));
			CHECK(clients[i] != NULL || given[i].screen == 0);
			CHECK(clients[i] == NULL || host_slot_of(clients, clients[i]) == i);
			servers += given[i].screen != 0;
		}
		CHECK(servers <= 1);
		if (failures > 10) {
			return;
		}
	}
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "places", places }, { "alone", alone }, { "empty", empty }, { "kept_memory", kept_memory },
		{ "screen", screen }, { "roles", roles }, { "any_order", any_order },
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
