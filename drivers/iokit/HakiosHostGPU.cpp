/*
 * HakiosHostGPU: in QEMU, a window of memory shared with a process of the computer QEMU runs on, for a Metal driver in
 * an app to hand its work to that computer's GPU. The window is BAR 2 of QEMU's "ivshmem-plain" device (PCI
 * 1af4:1110; tools/qemu-kernel.sh --host-gpu FILE), behind which the file lies; what is said in it is the business of
 * its two ends. Without the device there is no service.
 *
 *   IOServiceMatching("HakiosHostGPU"), IOServiceOpen(type 0): as many clients at once as like;
 *   method 0: one scalar out, the window's size in bytes;
 *   IOConnectMapMemory64(type 0): the whole window, read and write, as ordinary cached memory.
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

#include "MiniDrivers.h"

class HakiosHostGPU : public IOService
{
	OSDeclareDefaultStructors(HakiosHostGPU);

public:
	uint64_t fAddress;                      /* the window: physical */
	uint64_t fSize;

	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(HakiosHostGPU, IOService);

class HakiosHostGPUUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(HakiosHostGPUUserClient);

public:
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

IOReturn
HakiosHostGPUUserClient::clientClose(void)
{
	if (!isInactive()) {
		terminate();
	}
	return kIOReturnSuccess;
}

IOReturn
HakiosHostGPUUserClient::clientMemoryForType(UInt32 type, IOOptionBits * options, IOMemoryDescriptor ** memory)
{
	HakiosHostGPU * window = OSDynamicCast(HakiosHostGPU, getProvider());

	if (type != 0) {
		return kIOReturnUnsupported;
	}
	if (window == NULL) {
		return kIOReturnNotAttached;
	}
	/*
	 * The cache mode is said: memory the kernel does not manage is otherwise mapped as a device's registers, where an
	 * unaligned access is a fault. A descriptor for each mapping, so that none changes another's mode.
	 */
	*memory = IOMemoryDescriptor::withAddressRange(window->fAddress, window->fSize, kIODirectionInOut | kIOMemoryMapperNone |
	    (kIOCopybackCache << kIOMemoryBufferCacheShift), NULL);
	*options = 0;
	return *memory != NULL ? kIOReturnSuccess : kIOReturnNoMemory;
}

IOReturn
HakiosHostGPUUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments * args,
    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference)
{
	HakiosHostGPU * window = OSDynamicCast(HakiosHostGPU, getProvider());

	if (selector != 0) {
		return kIOReturnUnsupported;
	}
	if (window == NULL) {
		return kIOReturnNotAttached;
	}
	if (args->scalarOutputCount < 1) {
		return kIOReturnBadArgument;
	}
	args->scalarOutput[0] = window->fSize;
	args->scalarOutputCount = 1;
	return kIOReturnSuccess;
}

/*
 * The end of the window is the screen's, where the loader put the kernel's picture there (HOST_SCREEN_* in
 * arch/arm64/boot/src/ramfb.c). The window server's pictures, drawn on the host's GPU, need not come into the device: the
 * display says in these words which surface is to be seen (remote/screen.h of the Metal driver's repository has them all).
 */
#define HOST_SCREEN_BYTES       0x2000000ULL
#define HOST_SCREEN_MAGIC       0x31435352u     /* "RSC1" */

static volatile uint32_t * gHostScreen;
static uint64_t gHostAddress, gHostSize;        /* the window: physical (HakiosHostWindowEnd()) */

volatile uint32_t *
HakiosHostScreen(void)
{
	return gHostScreen;
}

static void
findHostScreen(uint64_t address, uint64_t size)
{
	IOMemoryDescriptor * memory;
	IOMemoryMap * map;
	volatile uint32_t * words;

	if (size < 8 * HOST_SCREEN_BYTES) {
		return;
	}
	memory = IOMemoryDescriptor::withAddressRange(address + size - HOST_SCREEN_BYTES, PAGE_SIZE,
	    kIODirectionInOut | kIOMemoryMapperNone | (kIOCopybackCache << kIOMemoryBufferCacheShift), NULL);
	map = memory != NULL ? memory->map(kIOMapCopybackCache) : NULL;
	OSSafeReleaseNULL(memory);
	if (map == NULL) {
		return;
	}
	words = (volatile uint32_t *) map->getVirtualAddress();
	if (words[0] != HOST_SCREEN_MAGIC) {
		map->release();
		return;
	}
	/* (the mapping is kept for ever) */
	gHostScreen = words;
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
	IOMemoryDescriptor * memory;
	IOMemoryMap * map;

	if (gHostSize < 8 * HOST_SCREEN_BYTES || bytes > HOST_SCREEN_BYTES) {
		return NULL;
	}
	screen[0] = gHostScreen != NULL ? gHostScreen[3] : 0;
	screen[1] = gHostScreen != NULL ? gHostScreen[2] : 0;
	screen[2] = gHostScreen != NULL ? gHostScreen[4] : 0;
	screen[3] = gHostScreen != NULL ? gHostScreen[5] : 0;
	memory = IOMemoryDescriptor::withAddressRange(gHostAddress + gHostSize - bytes, bytes,
	    kIODirectionInOut | kIOMemoryMapperNone | (kIOCopybackCache << kIOMemoryBufferCacheShift), NULL);
	map = memory != NULL ? memory->map(kIOMapCopybackCache) : NULL;
	OSSafeReleaseNULL(memory);
	return map != NULL ? (void *) map->getVirtualAddress() : NULL;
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
	service = OSTypeAlloc(HakiosHostGPU);
	if (resources == NULL || service == NULL || !service->init() || !service->attach(resources)) {
		OSSafeReleaseNULL(service);
		IOLog("HakiosHostGPU: cannot create the service\n");
		return;
	}
	service->fAddress = window[0];
	service->fSize = window[1];
	if (service->start(resources)) {
		gHostAddress = window[0];
		gHostSize = window[1];
		findHostScreen(window[0], window[1]);
		IOLog("HakiosHostGPU: memory shared with the host at %#llx, %llu bytes\n", window[0], window[1]);
	} else {
		service->detach(resources);
	}
	service->release();
}
