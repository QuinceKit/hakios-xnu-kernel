/*
 * HakiosHostGPU: in QEMU, a window of memory shared with a process of the computer QEMU runs on, for a Metal driver in
 * an app to hand its work to that computer's GPU. The window is BAR 2 of QEMU's "ivshmem-plain" device (PCI
 * 1af4:1110; tools/qemu-kernel.sh --host-gpu FILE), behind which the file lies; what is said in it is the business of
 * its two ends. Without the device there is no service.
 *
 *   IOServiceMatching("HakiosHostGPU"), IOServiceOpen(type 0): as many clients at once as like;
 *   method 0: one scalar out, the number of the slot that is this client's alone until it closes or its program ends,
 *   given out at the first call (host_slots.h);
 *   IOConnectMapMemory64(type 0): the window's first page, read only;
 *   type 1: the client's slot, read and write, once the host's program has emptied it: until then it fails;
 *   type 2: the words about the screen, read and write, for the window server alone.
 * All of it is ordinary cached memory. Nothing else of the window is given to a program: not the slots of others, the
 * screen's pictures or the camera's.
 *
 * There is no PCI family in this kernel: the loader finds the window and says in /chosen where it is (host-memory: address
 * and size, only in QEMU; arch/arm64/boot/src/ramfb.c). It is not looked at again here, since that takes switching it off
 * for a moment, and the screen may be in it.
 */
#include <IOKit/IOLib.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <mach/mach_vm.h>
#include <mach/vm_region.h>
#include <kern/task.h>
#include <kern/thread_call.h>
#include <sys/proc.h>
#include <sys/proc_private.h>
#include <sys/vnode.h>

#include "MiniDrivers.h"
#include "host_slots.h"

class HakiosHostGPU : public IOService
{
	OSDeclareDefaultStructors(HakiosHostGPU);

public:
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(HakiosHostGPU, IOService);

class HakiosHostGPUUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(HakiosHostGPUUserClient);

	bool fClosed;                           /* it gets no slot any more */

public:
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientMemoryForType(UInt32 type, IOOptionBits * options, IOMemoryDescriptor ** memory) APPLE_KEXT_OVERRIDE;
	virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments * args,
	    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(HakiosHostGPUUserClient, IOUserClient);

bool
HakiosHostGPU::start(IOService * provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	setProperty(kIOClassKey, "HakiosHostGPU");
	setProperty(kIOUserClientClassKey, "HakiosHostGPUUserClient");
	registerService();
	return true;
}

static uint64_t gHostAddress, gHostSize;        /* the window: physical */
static struct host_page * gHostPage;            /* ... and its first page, mapped for ever */
static volatile uint32_t * gHostScreen;         /* the words about the screen; NULL: there is none in it */

static IOLock * gHostLock;                      /* for what follows */
static const void * gHostClients[HOST_SLOTS];
/*
 * A slot's memory as it was last given out. A program may keep it when its client is closed: mapped a second time
 * (mach_vm_remap), or as a memory entry sent to another program. Each of these refers to the VM object behind this
 * descriptor. So the kernel has a page of it mapped too, and asks there how many references the object has: the slot is
 * given to the next one when there are no more than before the first program had it.
 */
static struct {
	IOMemoryDescriptor * memory;
	IOMemoryMap * map;
	int alone;
} gHostSlots[HOST_SLOTS];

/*
 * The cache mode is said: memory the kernel does not manage is otherwise mapped as a device's registers, where an
 * unaligned access is a fault.
 */
static IOMemoryDescriptor *
windowMemory(uint64_t at, uint64_t bytes)
{
	return IOMemoryDescriptor::withAddressRange(gHostAddress + at, bytes, kIODirectionInOut | kIOMemoryMapperNone |
	    (kIOCopybackCache << kIOMemoryBufferCacheShift), NULL);
}

/* ... mapped for the kernel, for ever */
static void *
windowMapped(uint64_t at, uint64_t bytes)
{
	IOMemoryDescriptor * memory = windowMemory(at, bytes);
	IOMemoryMap * map = memory != NULL ? memory->map(kIOMapCopybackCache) : NULL;

	OSSafeReleaseNULL(memory);
	return map != NULL ? (void *) map->getVirtualAddress() : NULL;
}

/*
 * Which program is in front, for the host's program, which puts an app's pictures on the screen: an app in the background
 * could otherwise draw over the one in front. iOS says it to the kernel already: runningboardd gives each app a role on
 * the GPU, "focal" for the one in front alone, and takes it away when it goes (setpriority(PRIO_DARWIN_GPU),
 * bsd/kern/kern_resource.c). That takes an entitlement, and no program can set its own. The other signs of it will not do: an
 * app may set its Darwin role itself (PRIO_DARWIN_ROLE), and one that plays music in the background has the memory priority
 * of the one in front (com.apple.mediaexperience.plist in /System/Library/LifecyclePolicy/DomainAttributes).
 *
 * XNU tells nobody when a role changes, so it is looked at ten times a second while any program but the window server has a
 * slot: a few words read, and written only when they change. Nothing is done for a picture.
 */
#define ROLES_EVERY_MS  100

static thread_call_t gHostRolesCall;
static bool gHostRolesWatched;                  /* the call is on its way */

static uint32_t
roleOf(uint32_t owner)
{
	proc_t process = proc_find((int) owner);
	uint32_t role;

	if (process == NULL) {
		return 0;
	}
	role = task_get_gpu_role(proc_task(process));
	proc_rele(process);
	return role;
}

/* (with the lock) */
static void
rolesSay(void)
{
	bool any = false;
	uint64_t deadline;

	host_slot_roles(gHostClients, gHostPage, roleOf);
	for (unsigned i = 0; i < HOST_SLOTS; i++) {
		any |= gHostClients[i] != NULL && gHostPage->given[i].screen == 0;
	}
	if (any && !gHostRolesWatched && gHostRolesCall != NULL) {
		gHostRolesWatched = true;
		clock_interval_to_deadline(ROLES_EVERY_MS, kMillisecondScale, &deadline);
		thread_call_enter_delayed(gHostRolesCall, deadline);
	}
}

static void
rolesLook(thread_call_param_t, thread_call_param_t)
{
	IOLockLock(gHostLock);
	gHostRolesWatched = false;
	rolesSay();
	IOLockUnlock(gHostLock);
}

/* the references to the VM object that is mapped there; more than there can be if it is not known */
static int
referencesTo(IOMemoryMap * map)
{
	mach_vm_address_t address = map->getAddress();
	mach_vm_size_t size = 0;
	vm_region_top_info_data_t info;
	mach_msg_type_number_t count = VM_REGION_TOP_INFO_COUNT;
	mach_port_t name = MACH_PORT_NULL;

	if (mach_vm_region(kernel_map, &address, &size, VM_REGION_TOP_INFO, (vm_region_info_t) &info, &count, &name) !=
	    KERN_SUCCESS || address > map->getAddress()) {
		return INT_MAX;
	}
	return (int) info.ref_count;
}

static bool
slotUnused(unsigned slot)
{
	return gHostSlots[slot].map == NULL || referencesTo(gHostSlots[slot].map) <= gHostSlots[slot].alone;
}

/* memory for a slot that was just given out: a new object, so that nothing of the last one's settings is left either */
static bool
slotRenew(unsigned slot)
{
	OSSafeReleaseNULL(gHostSlots[slot].map);
	OSSafeReleaseNULL(gHostSlots[slot].memory);
	gHostSlots[slot].memory = windowMemory(host_slot_at(gHostSize, slot), host_slot_size(gHostSize));
	if (gHostSlots[slot].memory == NULL) {
		return false;
	}
	gHostSlots[slot].map = gHostSlots[slot].memory->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapCopybackCache,
	    0, PAGE_SIZE);
	if (gHostSlots[slot].map == NULL) {
		OSSafeReleaseNULL(gHostSlots[slot].memory);
		return false;
	}
	gHostSlots[slot].alone = referencesTo(gHostSlots[slot].map);
	if (gHostSlots[slot].alone == INT_MAX) {
		OSSafeReleaseNULL(gHostSlots[slot].map);
		OSSafeReleaseNULL(gHostSlots[slot].memory);
		return false;
	}
	return true;
}

/*
 * Whether the calling program is iOS's window server: by the file it runs, which is on the system's volume, where no app
 * can write. A name would not do, an app may have any.
 */
static bool
isWindowServer(void)
{
	static const char server[] = "/usr/libexec/backboardd";
	vnode_t file = proc_getexecutablevnode(current_proc());
	char * path;
	int length = MAXPATHLEN;
	bool is = false;

	if (file == NULLVP) {
		return false;
	}
	path = (char *) IOMallocData(MAXPATHLEN);
	if (path != NULL) {
		is = vn_getpath(file, path, &length) == 0 && strncmp(path, server, sizeof(server)) == 0;
		IOFreeData(path, MAXPATHLEN);
	}
	vnode_put(file);
	return is;
}

bool
HakiosHostGPUUserClient::start(IOService * provider)
{
	/*
	 * One call at a time: a mapping that one thread asks for is made, or refused, before another thread's closing of the
	 * client is answered. Otherwise it could come after the slot was found unused, and be the next program's.
	 */
	setProperty(kIOUserClientDefaultLockingKey, kOSBooleanTrue);
	return IOUserClient::start(provider);
}

/* (called once, when the program closes the client and when it ends) */
IOReturn
HakiosHostGPUUserClient::clientClose(void)
{
	IOLockLock(gHostLock);
	fClosed = true;
	host_slot_leave(gHostClients, gHostPage->given, this);
	rolesSay();
	IOLockUnlock(gHostLock);
	if (!isInactive()) {
		terminate();
	}
	return kIOReturnSuccess;
}

IOReturn
HakiosHostGPUUserClient::clientMemoryForType(UInt32 type, IOOptionBits * options, IOMemoryDescriptor ** memory)
{
	IOReturn rc = kIOReturnSuccess;
	int slot;

	*options = 0;
	*memory = NULL;
	if (type == 0) {
		/* (a descriptor for each mapping, so that none changes another's cache mode) */
		*memory = windowMemory(0, HOST_PAGE);
		*options = kIOMapReadOnly;
		return *memory != NULL ? kIOReturnSuccess : kIOReturnNoMemory;
	}
	if (type != 1 && type != 2) {
		return kIOReturnUnsupported;
	}
	IOLockLock(gHostLock);
	slot = host_slot_of(gHostClients, this);
	if (slot < 0) {
		rc = kIOReturnNotOpen;
	} else if (type == 1) {
		if (host_slot_ready(gHostPage->given, (unsigned) slot)) {
			*memory = gHostSlots[slot].memory;
			(*memory)->retain();
		} else {
			rc = kIOReturnNotReady;
		}
	} else if (gHostScreen == NULL || gHostPage->given[slot].screen == 0) {
		rc = kIOReturnNotPermitted;
	} else {
		*memory = windowMemory(gHostSize - HOST_SCREEN_BYTES, HOST_PAGE);
		rc = *memory != NULL ? kIOReturnSuccess : kIOReturnNoMemory;
	}
	IOLockUnlock(gHostLock);
	return rc;
}

IOReturn
HakiosHostGPUUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments * args,
    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference)
{
	IOReturn rc = kIOReturnSuccess;
	bool server;
	int slot;

	if (selector != 0) {
		return kIOReturnUnsupported;
	}
	if (args->scalarOutputCount < 1) {
		return kIOReturnBadArgument;
	}
	server = isWindowServer();
	IOLockLock(gHostLock);
	slot = host_slot_of(gHostClients, this);
	if (slot < 0) {
		if (fClosed) {
			rc = kIOReturnNotOpen;
		} else if (gHostPage->slot_size != host_slot_size(gHostSize)) {
			rc = kIOReturnNotReady;         /* nobody at the other end, or one with other slots than these */
		} else if ((slot = host_slot_give(gHostClients, gHostPage->given, this, (uint32_t) proc_selfpid(), server,
		    slotUnused)) < 0) {
			rc = kIOReturnNoResources;
		} else if (!slotRenew((unsigned) slot)) {
			host_slot_leave(gHostClients, gHostPage->given, this);
			rc = kIOReturnNoMemory;
		}
		rolesSay();
	}
	IOLockUnlock(gHostLock);
	args->scalarOutput[0] = (uint64_t) slot;
	args->scalarOutputCount = 1;
	return rc;
}

/*
 * The end of the window is the screen's, where the loader put the kernel's picture there (HOST_SCREEN_* in
 * arch/arm64/boot/src/ramfb.c). The window server's pictures, drawn on the host's GPU, need not come into the device: the
 * display says in these words which surface is to be seen (remote/screen.h of the Metal driver's repository has them all).
 */
#define HOST_SCREEN_MAGIC       0x31435352u     /* "RSC1" */

volatile uint32_t *
HakiosHostScreen(void)
{
	return gHostScreen;
}

static void
findHostScreen(void)
{
	volatile uint32_t * words;

	if (gHostSize < 8 * HOST_SCREEN_BYTES) {
		return;
	}
	words = (volatile uint32_t *) windowMapped(gHostSize - HOST_SCREEN_BYTES, PAGE_SIZE);
	if (words != NULL && words[0] == HOST_SCREEN_MAGIC) {
		gHostScreen = words;
	}
}

/*
 * The last BYTES of the window, which lie in the screen's part, for a driver in C (declared for it in
 * include/board/virtual_camera.h, which the IOKit side's include paths do not reach): mapped at each call and kept for
 * ever. SCREEN is given what the loader says of the screen there: the bytes of a row, the rows, and where the two
 * pictures are from the start of that part; four times 0 without one. NULL: no such memory.
 */
extern "C" void * HakiosHostWindowEnd(uint32_t bytes, uint32_t screen[4]);

void *
HakiosHostWindowEnd(uint32_t bytes, uint32_t screen[4])
{
	if (gHostSize < 8 * HOST_SCREEN_BYTES || bytes > HOST_SCREEN_BYTES) {
		return NULL;
	}
	screen[0] = gHostScreen != NULL ? gHostScreen[3] : 0;
	screen[1] = gHostScreen != NULL ? gHostScreen[2] : 0;
	screen[2] = gHostScreen != NULL ? gHostScreen[4] : 0;
	screen[3] = gHostScreen != NULL ? gHostScreen[5] : 0;
	return windowMapped(gHostSize - bytes, bytes);
}

void
HakiosHostGPUStart(void)
{
	IORegistryEntry * chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
	OSData * data = chosen != NULL ? OSDynamicCast(OSData, chosen->getProperty("host-memory")) : NULL;
	IOService * resources = IOService::getResourceService();
	HakiosHostGPU * service;
	uint64_t window[2] = { 0, 0 };

	if (data != NULL && data->getLength() == sizeof(window)) {
		memcpy(window, data->getBytesNoCopy(), sizeof(window));
	}
	OSSafeReleaseNULL(chosen);
	if (window[0] == 0 || window[1] == 0) {
		return;
	}
	gHostAddress = window[0];
	gHostSize = window[1];
	findHostScreen();
	gHostLock = IOLockAlloc();
	gHostRolesCall = thread_call_allocate(rolesLook, NULL);
	gHostPage = (struct host_page *) windowMapped(0, PAGE_SIZE);
	service = OSTypeAlloc(HakiosHostGPU);
	if (gHostLock == NULL || gHostPage == NULL || resources == NULL || service == NULL || !service->init() ||
	    !service->attach(resources)) {
		OSSafeReleaseNULL(service);
		IOLog("HakiosHostGPU: cannot create the service\n");
		return;
	}
	/* (what a device before this one left in the file) */
	for (unsigned i = 0; i < HOST_SLOTS; i++) {
		gHostPage->given[i].owner = gHostPage->given[i].screen = 0;
		gHostPage->role[i] = 0;
	}
	gHostPage->roles_known = 0;
	if (service->start(resources)) {
		IOLog("HakiosHostGPU: memory shared with the host at %#llx, %llu bytes\n", window[0], window[1]);
	} else {
		service->detach(resources);
	}
	service->release();
}
