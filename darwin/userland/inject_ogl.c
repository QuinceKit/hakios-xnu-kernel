/*
 * libhakios-ogl.dylib: the window server goes on where its software renderer has lost count of a surface
 * (iOS 26.6.2, 23G90; etc/inject.conf names backboardd).
 *
 * CA::OGL::Context::push_surface, before it draws into a surface, looks for it in the context's list of persistent or
 * of transient ones. With the software renderer a surface made the moment before for a layer that is drawn apart (an
 * application on its way to the Home screen, an alert going) is in neither. QuartzCore logs that and then stops
 * the process: "Assertion failed: (found != slist->end ()), function push_surface, file ogl-context.cpp, line 1186".
 * Every open application goes with backboardd. What was found is not used for anything after that; so the log stays
 * and the branch to the assertion goes.
 *
 * The place is known for this one build. Where the instructions are not the ones expected, nothing is changed.
 */
#include <libkern/OSCacheControl.h>
#include <mach/mach.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

extern const void *_dyld_get_shared_cache_range(size_t *length);

#define CACHE_BASE      0x180000000UL           /* where the cache was built to be, before the slide */
#define LOOKS           0x183f0f218UL           /* ldr x8, [x25]; cbz x8, <the assertion> */
#define SAYS            0x183f0f398UL           /* mov w2, #1186: the assertion's line */
#define NOP             0xd503201fU

static const uint32_t looks[] = { 0xf9400328, 0xb4000b28 }, says[] = { 0x52809442 };

__attribute__((constructor)) static void
go_on(void)
{
	size_t length = 0;
	const uintptr_t cache = (uintptr_t)_dyld_get_shared_cache_range(&length);
	const uintptr_t at = LOOKS - CACHE_BASE + cache, line = SAYS - CACHE_BASE + cache;
	const vm_address_t page = at & ~(vm_address_t)(vm_page_size - 1);
	const uint32_t nop = NOP;
	const char *said = "hakios: ogl: a surface the renderer lost count of no longer stops the window server\n";

	if (cache == 0 || line + sizeof(says) > cache + length || memcmp((const void *)at, looks, sizeof(looks)) != 0 ||
	    memcmp((const void *)line, says, sizeof(says)) != 0) {
		said = "hakios: ogl: not the QuartzCore this was written for; left alone\n";
	} else if (vm_protect(mach_task_self(), page, vm_page_size, false, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY) != 0) {
		said = "hakios: ogl: QuartzCore cannot be changed; left alone\n";
	} else {
		memcpy((void *)(at + 4), &nop, sizeof(nop));
		vm_protect(mach_task_self(), page, vm_page_size, false, VM_PROT_READ | VM_PROT_EXECUTE);
		sys_icache_invalidate((void *)(at + 4), sizeof(nop));
	}
	write(STDERR_FILENO, said, strlen(said));
}
