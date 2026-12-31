/* Part of the loader (included by loader.c, not compiled alone): QEMU's display in the shape of the phone's screen. */
/* ------------------------------------------------------------------------ */

/*
 * QEMU's "ramfb" display shows whatever guest memory it is told to, in any size; the firmware
 * only offers a few small landscape modes of it. So we point it at memory of our own with the
 * shape of the iPhone's screen, through the fw_cfg file "etc/ramfb" (the firmware's own mode
 * is simply replaced). In QEMU the display is then exactly what Darwin expects; on the real phone
 * the kernel's display driver scales that picture to the panel.
 */
#define PHONE_WIDTH     1125            /* the screen of the iPhone X, whose identity we carry */
#define PHONE_HEIGHT    2436
/* HAKIOS_RAMFB_HEIGHT: QEMU's ramfb refuses a mode taller than 2048 (bochs-vbe's
 * VBE_DISPI_MAX_YRES), so the panel is asked for 2048 rows and the kernel scales the
 * 1125x2436 display into it -- the same thing it does on a real phone. */
#define RAMFB_HEIGHT    2048
/* A row is padded to 64 bytes: 1125 * 4 = 4500 left every other row at 4 bytes past a multiple of 8, and the kernel's
 * console, which clears rows with 16-byte stores to a framebuffer mapped as device memory, took an alignment fault. */
#define RAMFB_STRIDE(width) (((width) * 4 + 63) & ~63u)
/* ... and starts on a page of the kernel's (16 KB; the firmware's are 4 KB): from 8 KB into one,
 * black pixels were seen written over the interrupt controller's registers, and every interrupt stopped. */
#define RAMFB_ALIGN     0x10000ULL
#define FW_CFG_BASE     0x09020000ULL   /* QEMU virt: data at +0, selector at +8, DMA address at +16 */
#define FW_CFG_FILE_DIR 0x19
#define FW_CFG_DMA_SELECT 0x08
#define FW_CFG_DMA_WRITE  0x10

static uint32_t
be32(uint32_t v)
{
	return __builtin_bswap32(v);
}

static void
fw_cfg_read(void *buf, uint32_t len)
{
	for (uint32_t i = 0; i < len; i++) {
		((uint8_t *)buf)[i] = *(volatile uint8_t *)FW_CFG_BASE;
	}
}

/*
 * QEMU, told by the maker's name in the ACPI tables it hands its firmware ("BOCHS "): a look at memory, where
 * reading fw_cfg's address on a board that has something else there would not be.
 */
static const uint8_t *
qemu_acpi(void)
{
	static const efi_guid acpi_guid = { 0x8868e871, 0xe4f1, 0x11d3, { 0xbc, 0x22, 0x00, 0x80, 0xc7, 0x3c, 0x88, 0x81 } };

	for (uint64_t i = 0; i < ST->nr_tables; i++) {
		if (memcmp(&ST->tables[i].guid, &acpi_guid, sizeof(acpi_guid)) == 0) {
			const uint8_t *rsdp = ST->tables[i].table;

			return memcmp(rsdp + 9, "BOCHS ", 6) == 0 ? rsdp : NULL;
		}
	}
	return NULL;
}

static int
on_qemu(void)
{
	return qemu_acpi() != NULL;
}

/*
 * Where QEMU has the configuration space of its PCI bus (the machine's options move it), for the kernel's
 * drivers/iokit/HakiosHostGPU.cpp: the first entry of the ACPI table MCFG. 0: not QEMU, or no such table.
 */
static uint64_t
qemu_pcie_ecam(void)
{
	const uint8_t *rsdp = qemu_acpi(), *xsdt, *table;
	uint64_t address = 0;
	uint32_t xsdt_length, length;

	if (rsdp != NULL && rsdp[15] >= 2) {            /* (the revision: from 2 on it has an XSDT) */
		memcpy(&address, rsdp + 24, sizeof(address));
	}
	if (address == 0) {
		return 0;
	}
	xsdt = (const uint8_t *)(uintptr_t)address;
	memcpy(&xsdt_length, xsdt + 4, sizeof(xsdt_length));
	for (uint32_t at = 36; at + 8 <= xsdt_length; at += 8) {
		memcpy(&address, xsdt + at, sizeof(address));
		table = (const uint8_t *)(uintptr_t)address;
		if (table != NULL && memcmp(table, "MCFG", 4) == 0) {
			memcpy(&length, table + 4, sizeof(length));
			if (length < 44 + 16) {         /* (no entry) */
				return 0;
			}
			memcpy(&address, table + 44, sizeof(address));
			return address;
		}
	}
	return 0;
}

/* the fw_cfg file "etc/ramfb", 0: none; and the memory the first screen was given */
static uint32_t ramfb_file;
static uint64_t ramfb_memory, ramfb_memory_size;

/* QEMU shows the WIDTH x HEIGHT pixels at SHOWN; what is drawn on, by the kernel too, is as many at DRAWN */
static void
ramfb_show(uint64_t shown, uint64_t drawn, uint32_t width, uint32_t height)
{
	static struct {
		uint64_t addr;
		uint32_t fourcc, flags, width, height, stride;
	} __attribute__((packed)) cfg;
	static struct {
		uint32_t control, length;
		uint64_t address;
	} dma;
	const uint32_t stride = RAMFB_STRIDE(width);

	/* (aligned stores: the shared window is mapped as a device's memory here) */
	for (uint64_t at = 0; at < (uint64_t)stride * height; at += 8) {
		*(volatile uint64_t *)(uintptr_t)(shown + at) = 0;
		*(volatile uint64_t *)(uintptr_t)(drawn + at) = 0;
	}
	cfg.addr = __builtin_bswap64(shown);
	cfg.fourcc = be32(0x34325258);          /* 'XR24': blue, green, red, unused */
	cfg.flags = 0;
	cfg.width = be32(width);
	cfg.height = be32(height);
	cfg.stride = be32(stride);
	dma.control = be32(ramfb_file << 16 | FW_CFG_DMA_SELECT | FW_CFG_DMA_WRITE);
	dma.length = be32(sizeof(cfg));
	dma.address = __builtin_bswap64((uint64_t)(uintptr_t)&cfg);
	*(volatile uint64_t *)(FW_CFG_BASE + 16) = __builtin_bswap64((uint64_t)(uintptr_t)&dma);
	if (dma.control != 0) {
		/* HAKIOS: this is the value we wrote ourselves; nothing writes back into it, so it
		 * says nothing about whether the request worked. QEMU's ramfb refuses a mode taller
		 * than 2048 (VBE_DISPI_MAX_YRES), and the mode it takes is the one in the panel. */
		print("ramfb: control %x after the request (the mode is taken as it stands)\n",
		    (uint64_t)be32(dma.control));
	}
	SCREEN.base = drawn;
	SCREEN.width = width;
	SCREEN.height = height;
	SCREEN.stride = stride;
}

static void
ramfb_phone_screen(void)
{
	struct {
		uint32_t size;
		uint16_t select, reserved;
		char name[56];
	} file;
	uint32_t count;
	uint64_t fb = 0, bytes = (uint64_t)RAMFB_STRIDE(PHONE_WIDTH) * RAMFB_HEIGHT;

	*(volatile uint16_t *)(FW_CFG_BASE + 8) = __builtin_bswap16(FW_CFG_FILE_DIR);
	fw_cfg_read(&count, sizeof(count));
	count = be32(count);
	for (uint32_t i = 0; i < count && i < 256 && ramfb_file == 0; i++) {
		fw_cfg_read(&file, sizeof(file));
		if (str_eq(file.name, "etc/ramfb")) {
			ramfb_file = __builtin_bswap16(file.select);
		}
	}
	if (ramfb_file == 0 || EFI_ERROR(BS->allocate_pages(AllocateAnyPages, EfiLoaderData, (bytes + RAMFB_ALIGN) >> 12, &fb))) {
		ramfb_file = 0;
		return;
	}
	ramfb_memory = (fb + RAMFB_ALIGN - 1) & ~(RAMFB_ALIGN - 1);
	ramfb_memory_size = bytes;
	ramfb_show(ramfb_memory, ramfb_memory, PHONE_WIDTH, RAMFB_HEIGHT);
}

/*
 * The memory QEMU shares with a program of the computer it runs on (tools/qemu-kernel.sh --host-gpu, the kernel's
 * drivers/iokit/HakiosHostGPU.cpp): BAR 2 of its PCI device 1af4:1110. 0: there is none.
 */
static uint64_t
host_window(uint64_t *size)
{
	uint64_t ecam = qemu_pcie_ecam(), address, mask;

	for (uint64_t device = ecam; ecam != 0 && device < ecam + 32 * 0x8000; device += 0x8000) {
		volatile uint32_t *config = (volatile uint32_t *)(uintptr_t)device;
		uint32_t command, low, high;

		if (config[0] != 0x11101af4u || (config[6] & 7) != 4) {         /* (a 64-bit BAR of memory) */
			continue;
		}
		command = config[1] & 0xffff;
		low = config[6];
		high = config[7];
		address = (uint64_t)high << 32 | (low & ~0xfu);
		config[1] = command & ~2u;                                      /* (it answers at no address meanwhile) */
		config[6] = ~0u;
		config[7] = ~0u;
		mask = (uint64_t)config[7] << 32 | (config[6] & ~0xfu);
		config[6] = low;
		config[7] = high;
		config[1] = command | 2;
		(void)config[1];
		*size = ~mask + 1;
		return address;
	}
	return 0;
}

/*
 * The screen in the size the kernel is told the phone has, where QEMU can show that many rows: then no picture is
 * scaled on its way there. With a window to a program of the host's the kernel draws into the window, and QEMU shows
 * another picture beside it, which that program makes of the kernel's and of what applications draw on the host's GPU
 * (HOST_SCREEN_*: the end of the window, whose first words say what is where).
 */
#define HOST_SCREEN_BYTES       0x2000000ULL
#define HOST_SCREEN_MAGIC       0x31435352u     /* "RSC1" */
#define HOST_SCREEN_SHOWN       0x10000ULL
#define HOST_SCREEN_DRAWN       0x1000000ULL

static void
ramfb_fit(uint32_t width, uint32_t height)
{
	uint64_t bytes = (uint64_t)RAMFB_STRIDE(width) * height, window, size = 0;

	if (ramfb_file == 0 || height > RAMFB_HEIGHT || bytes > ramfb_memory_size) {
		return;
	}
	window = host_window(&size);
	if (window != 0 && size >= 8 * HOST_SCREEN_BYTES && bytes <= HOST_SCREEN_DRAWN - HOST_SCREEN_SHOWN) {
		uint64_t screen = window + size - HOST_SCREEN_BYTES;
		volatile uint32_t *says = (volatile uint32_t *)(uintptr_t)screen;

		ramfb_show(screen + HOST_SCREEN_SHOWN, screen + HOST_SCREEN_DRAWN, width, height);
		says[1] = width;
		says[2] = height;
		says[3] = RAMFB_STRIDE(width);
		says[4] = (uint32_t)HOST_SCREEN_SHOWN;
		says[5] = (uint32_t)HOST_SCREEN_DRAWN;
		/* (the rest of the header, about surfaces: an earlier boot's, when the file is not a new one) */
		for (unsigned i = 6; i < 32; i++) {
			says[i] = 0;
		}
		__asm__ volatile ("dsb sy" ::: "memory");
		says[0] = HOST_SCREEN_MAGIC;
		print("display: put together by the host, in its window at %x\n", screen);
		return;
	}
	ramfb_show(ramfb_memory, ramfb_memory, width, height);
}
