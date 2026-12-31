/*
 * CoreMotion's CLOrientationNotifier (the shared cache's copy, in backboardd and SpringBoard; locationd has its own,
 * inject_locationd.c) sends the sensor processor its configuration through the processor's HID driver interface, which it
 * opens from the orientation service's registry entry (openHidDriverInterface: IOHIDServiceClientGetRegistryID ->
 * IOServiceGetMatchingService -> IOCreatePlugInInterfaceForService). Our orientation service is the event server's own
 * (inject.c, motion_start): it has no registry entry, so there is no such interface here, and the notifier's pointer to it
 * stays NULL. Every caller but one looks before using it; the handler of the service's arrival does not -- it calls
 * sendConfiguration(), which calls through the NULL. That handler runs when the service shows up after the notifier has
 * started, which on an iPhone never happens (its sensor processor's services are there before any process) and here
 * did in about one boot of two: backboardd, SpringBoard and locationd dead at once, and with backboardd the display
 * controller's frame memory (27.11, hometl1/hometl2/fixA2).
 *
 * So sendConfiguration() is made to look as well, as CoreMotion's own CLSPUHIDDriverInterface does ("hidDriverInterface
 * NULL, unable to send command"): with no interface it returns without sending. Ten words of it are rewritten in place --
 * the 3 the call needs, once in w3 and stored from there instead of twice, leave room for the test:
 *     mov w8,#3; str x8,[sp,#0x40]; ldr x0,[x19,#0x180]; ldr x8,[x0]; ...; mov w1,#0x20; mov w3,#3; blraaz x8
 *  -> mov w3,#3; str x3,[sp,#0x40]; ldr x0,[x19,#0x180]; cbz x0,<its return>; ldr x8,[x0]; ...; mov w1,#0x20; blraaz x8
 * Every word is compared first: another build of the cache is left alone.
 */
#include <libkern/OSCacheControl.h>
#include <mach/mach.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

/* where it is in a build's cache, unslid, and its words as they are and as they are to be (the builds differ in where the stack has what) */
#define CM_WORDS        10

static const struct cm_send_configuration {
	uintptr_t at;
	uint32_t was[CM_WORDS], now[CM_WORDS];
} cm_send_configuration[] = {
	{       /* iOS 27 */
		0x1a8787f08UL,
		{ 0x52800068, 0xf90023e8, 0xf940c260, 0xf9400008, 0xf9405108, 0x910137e2, 0x910137e4, 0x910103e5, 0x52800401, 0x52800063 },
		{ 0x52800063, 0xf90023e3, 0xf940c260, 0xb4000b60, 0xf9400008, 0xf9405108, 0x910137e2, 0x910137e4, 0x910103e5, 0x52800401 },
	},
	{       /* iOS 26.6.2 (23G90) */
		0x19c64ef54UL,
		{ 0x52800068, 0xf90013e8, 0xf940c260, 0xf9400008, 0xf9405108, 0x9100b7e2, 0x9100b7e4, 0x910083e5, 0x52800401, 0x52800063 },
		{ 0x52800063, 0xf90013e3, 0xf940c260, 0xb4000b60, 0xf9400008, 0xf9405108, 0x9100b7e2, 0x9100b7e4, 0x910083e5, 0x52800401 },
	},
};

/* Whether the words at AT can be looked at at all: another build's cache may have nothing there. */
static bool
cm_readable(uintptr_t at)
{
	uint32_t words[CM_WORDS];
	vm_size_t got = 0;

	return vm_read_overwrite(mach_task_self(), at, sizeof(words), (vm_address_t)words, &got) == KERN_SUCCESS && got == sizeof(words);
}

static void
coremotion_orientation_fix(uintptr_t cache_slide, void (*tell)(const char *format, ...))
{
	const struct cm_send_configuration *c = NULL;
	uint32_t *at = NULL;
	vm_address_t page;
	vm_size_t len;

	for (unsigned i = 0; i < sizeof(cm_send_configuration) / sizeof(cm_send_configuration[0]) && c == NULL; i++) {
		at = (uint32_t *)(cm_send_configuration[i].at + cache_slide);
		if (!cm_readable((uintptr_t)at)) {
			continue;
		}
		if (memcmp(at, cm_send_configuration[i].now, sizeof(c->now)) == 0) {
			tell("hakios: CoreMotion in %s: CLOrientationNotifier::sendConfiguration was made to look already\n", getprogname());
			return;
		}
		if (memcmp(at, cm_send_configuration[i].was, sizeof(c->was)) == 0) {
			c = &cm_send_configuration[i];
		}
	}
	if (c == NULL) {
		tell("hakios: CoreMotion in %s: CLOrientationNotifier::sendConfiguration is not where a known build has it: left alone\n", getprogname());
		return;
	}
	page = (vm_address_t)at & ~(vm_address_t)(vm_page_size - 1);
	len = (vm_size_t)((((uintptr_t)at + sizeof(c->was) + vm_page_size - 1) & ~(uintptr_t)(vm_page_size - 1)) - page);
	if (vm_protect(mach_task_self(), page, len, FALSE, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY) != KERN_SUCCESS) {
		tell("hakios: CoreMotion in %s: CLOrientationNotifier::sendConfiguration cannot be made writable\n", getprogname());
		return;
	}
	memcpy(at, c->now, sizeof(c->now));
	vm_protect(mach_task_self(), page, len, FALSE, VM_PROT_READ | VM_PROT_EXECUTE);
	sys_icache_invalidate(at, sizeof(c->now));
	tell("hakios: CoreMotion in %s: CLOrientationNotifier::sendConfiguration sends nothing without a driver interface\n", getprogname());
}
