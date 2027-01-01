/*
 * Who has which part of the memory shared with the computer QEMU runs on (HakiosHostGPU.cpp). The window is
 *
 *   a page of the computer's program | HOST_SLOTS equal slots, one for a program that draws | the screen and the camera
 *
 * (struct rwr_window in remote/protocol.h of the Metal driver's repository). A program gets one slot, and nobody else
 * may see it meanwhile or find what it left. That takes both sides:
 *
 *   the kernel gives a slot out: a program's number and a new `opened`, in the first page, which programs only read;
 *   the computer's program sees that number, drops what it had for the slot, empties its memory and answers in `taken`;
 *   only then the kernel maps the slot (host_slot_ready).
 *
 * The kernel says there too which program is in front (`role`), for the computer's program to show no other's pictures.
 *
 * Plain C over the words of that page, for the test (workbench/host_slots_test.c). The caller has a lock.
 */
#ifndef HOST_SLOTS_H
#define HOST_SLOTS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define HOST_SLOTS              9               /* RWR_SLOTS */
#define HOST_PAGE               0x4000ULL       /* the first page, and what everything here is aligned to: a page of an app's */
#define HOST_SCREEN_BYTES       0x2000000ULL    /* the end of a window of eight times this or more is the screen's */

/* the words of a slot in the first page. The kernel writes all but the last */
struct host_given {
	uint32_t        owner;          /* the program's process number, 0: nobody has it */
	uint32_t        opened;         /* another number each time it is given out */
	uint32_t        screen;         /* 1: to the window server, whose pictures alone may be the screen's */
	uint32_t        taken;          /* the computer's: the `opened` for which the slot is empty */
};

/* the first page, as much of it as the kernel knows */
struct host_page {
	uint32_t        magic, slot_size, beat, life;
	char            gpu[256];
	struct host_given given[HOST_SLOTS];
	/*
	 * The role iOS gives each slot's program on the GPU (PRIO_DARWIN_GPU_*, sys/resource_private.h): 7, in front; 6, to be
	 * seen; 3 and 2, in the background; 0, none was given, or nobody has the slot. 1 in `roles_known` once a program had one:
	 * before that, and with a kernel older than these words, whose page has zeros here, nobody knows who is in front.
	 */
	uint32_t        roles_known;
	uint32_t        role[HOST_SLOTS];
};

/* the bytes of a slot in a window of `size`; 0: it is too small for any */
static inline uint64_t
host_slot_size(uint64_t size)
{
	if (size >= 8 * HOST_SCREEN_BYTES) {
		size -= HOST_SCREEN_BYTES;
	}
	return size < HOST_PAGE ? 0 : (size - HOST_PAGE) / HOST_SLOTS & ~(HOST_PAGE - 1);
}

/* where slot `i` begins in the window */
static inline uint64_t
host_slot_at(uint64_t size, unsigned i)
{
	return HOST_PAGE + i * host_slot_size(size);
}

/* the slot of `client`, or -1 */
static inline int
host_slot_of(const void *const clients[HOST_SLOTS], const void *client)
{
	for (int i = 0; i < HOST_SLOTS; i++) {
		if (client != NULL && clients[i] == client) {
			return i;
		}
	}
	return -1;
}

/*
 * Gives `client` a slot that nobody has and that `unused` says nobody can still reach: a program may have kept its memory
 * in ways that outlive its client. `screen`: it is the window server; one client at a time is told so. -1: there is none.
 */
static inline int
host_slot_give(const void *clients[HOST_SLOTS], struct host_given *given, const void *client, uint32_t owner, bool screen,
    bool (*unused)(unsigned slot))
{
	int slot = -1;

	for (int i = 0; i < HOST_SLOTS; i++) {
		if (clients[i] != NULL) {
			screen = screen && given[i].screen == 0;
		} else if (slot < 0 && unused((unsigned)i)) {
			slot = i;
		}
	}
	if (slot >= 0) {
		clients[slot] = client;
		given[slot].owner = owner;
		given[slot].screen = screen;
		__atomic_store_n(&given[slot].opened, given[slot].opened + 1, __ATOMIC_RELEASE);
	}
	return slot;
}

/* whether the computer's program has emptied the slot since it was given out */
static inline bool
host_slot_ready(const struct host_given *given, unsigned slot)
{
	return __atomic_load_n(&given[slot].taken, __ATOMIC_ACQUIRE) == given[slot].opened;
}

/* `client` is gone, or has none */
static inline void
host_slot_leave(const void *clients[HOST_SLOTS], struct host_given *given, const void *client)
{
	int slot = host_slot_of(clients, client);

	if (slot >= 0) {
		clients[slot] = NULL;
		given[slot].screen = 0;
		__atomic_store_n(&given[slot].owner, 0, __ATOMIC_RELEASE);
	}
}

/*
 * Says each program's role, as `role_of` has it of a process number. Called now and then, and whenever a slot changed
 * hands: the next program is not to have the last one's. Only what changed is written.
 */
static inline void
host_slot_roles(const void *const clients[HOST_SLOTS], struct host_page *page, uint32_t (*role_of)(uint32_t owner))
{
	for (int i = 0; i < HOST_SLOTS; i++) {
		uint32_t role = clients[i] != NULL ? role_of(page->given[i].owner) : 0;

		if (page->role[i] != role) {
			__atomic_store_n(&page->role[i], role, __ATOMIC_RELEASE);
		}
		if (role != 0 && page->roles_known == 0) {
			__atomic_store_n(&page->roles_known, 1, __ATOMIC_RELEASE);
		}
	}
}

#endif /* HOST_SLOTS_H */
