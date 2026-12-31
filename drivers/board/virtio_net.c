/*
 * QEMU's virtio network device as the link behind en0 (see sys/board/net.h for what a link is).
 *
 * "-device virtio-net-device" on the virt machine's virtio-mmio bus, which must be the current
 * one, not "legacy" (-global virtio-mmio.force-legacy=false), with any "-netdev" behind it;
 * qemu/run-darwin.sh does that with QEMU_NET=1. Only with boot-arg virtio_net=1: the bus address is
 * QEMU's and means nothing on the phone.
 *
 * Nothing of what the device offers is taken (no checksums or segmentation left to it, no
 * merged receive buffers): a 12-byte header nobody reads, then the frame, one buffer each.
 * No interrupt is used; the interface's thread asks (virtio_poll()).
 */
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <net/ethernet.h>
#include <pexpert/pexpert.h>
#include <sys/kpi_mbuf.h>
#include <sys/board/input.h>
#include <sys/board/net.h>
#include <sys/board/sta.h>
#include <sys/systm.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>  /* xnu-12377: the KMA flags and kmem_alloc moved to the internal header */

#include "kernel.h"
#include "virtio.h"

#define VIRTIO_NET_F_MAC        (1u << 5)       /* the device has an address of its own */

#define QUEUE_SIZE              64              /* descriptors, and buffers, per queue */
#define QUEUE_RECEIVE           0
#define QUEUE_TRANSMIT          1
#define BUFFER_SIZE             2048            /* a buffer never crosses a page: one address will do for it */

struct vq_desc {
	uint64_t addr;
	uint32_t len;
	uint16_t flags;
	uint16_t next;
};
struct vq_avail {
	uint16_t flags;
	uint16_t idx;
	uint16_t ring[QUEUE_SIZE];
};
struct vq_used {
	uint16_t flags;
	uint16_t idx;
	struct {
		uint32_t id;
		uint32_t len;
	} ring[QUEUE_SIZE];
};
/* before every frame, either way; nothing of it is used (no checksum or segmentation is left to the device) */
struct virtio_net_header {
	uint8_t flags, gso_type;
	uint16_t header_length, gso_size, checksum_start, checksum_offset, buffers;
};

/* the rings of a queue are in one page */
#define OFFSET_DESC             0x0000
#define OFFSET_AVAIL            0x0400
#define OFFSET_USED             0x0800

struct queue {
	struct vq_desc *        desc;
	struct vq_avail *       avail;
	struct vq_used *        used;
	uint8_t *               buffers;        /* QUEUE_SIZE of BUFFER_SIZE */
	uint16_t                seen;           /* how far the used ring has been read */
	uint16_t                free[QUEUE_SIZE];       /* transmit: the buffers the device does not have */
	unsigned                free_count;
};

static vm_offset_t virtio;                      /* the device's registers */
static struct queue receive_queue, transmit_queue;
static bool net_driven;                         /* the device set going: reset on the way back to the loader */

static inline uint32_t
reg_read(uint32_t reg)
{
	return *(volatile uint32_t *)(virtio + reg);
}

static inline void
reg_write(uint32_t reg, uint32_t value)
{
	*(volatile uint32_t *)(virtio + reg) = value;
}

static inline void
reg_write64(uint32_t reg, uint64_t value)
{
	reg_write(reg, (uint32_t)value);
	reg_write(reg + 4, (uint32_t)(value >> 32));
}

static bool
queue_make(struct queue *q, uint32_t index, bool device_writes)
{
	vm_offset_t rings = 0, buffers = 0;

	reg_write(VIRTIO_QUEUE_SEL, index);
	if (reg_read(VIRTIO_QUEUE_NUM_MAX) < QUEUE_SIZE) {
		printf("net: virtio queue %u holds only %u\n", index, reg_read(VIRTIO_QUEUE_NUM_MAX));
		return false;
	}
	if (kmem_alloc(kernel_map, &rings, PAGE_SIZE, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS ||
	    kmem_alloc(kernel_map, &buffers, round_page(QUEUE_SIZE * BUFFER_SIZE), KMA_KOBJECT | KMA_ZERO | KMA_DATA,
	    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		return false;
	}
	q->desc = (struct vq_desc *)(rings + OFFSET_DESC);
	q->avail = (struct vq_avail *)(rings + OFFSET_AVAIL);
	q->used = (struct vq_used *)(rings + OFFSET_USED);
	q->buffers = (uint8_t *)buffers;
	for (int i = 0; i < QUEUE_SIZE; i++) {
		q->desc[i].addr = kvtophys(buffers + (vm_offset_t)i * BUFFER_SIZE);
		q->desc[i].len = BUFFER_SIZE;
		q->desc[i].flags = device_writes ? DESC_F_WRITE : 0;
		if (device_writes) {
			q->avail->ring[i] = (uint16_t)i;         /* the device gets them all, to fill */
		} else {
			q->free[q->free_count++] = (uint16_t)i;
		}
	}
	q->avail->flags = AVAIL_F_NO_INTERRUPT;
	q->avail->idx = device_writes ? QUEUE_SIZE : 0;
	reg_write(VIRTIO_QUEUE_NUM, QUEUE_SIZE);
	reg_write64(VIRTIO_QUEUE_DESC, kvtophys(rings) + OFFSET_DESC);
	reg_write64(VIRTIO_QUEUE_DRIVER, kvtophys(rings) + OFFSET_AVAIL);
	reg_write64(VIRTIO_QUEUE_DEVICE, kvtophys(rings) + OFFSET_USED);
	__builtin_arm_dmb(0xb);         /* ISH */
	reg_write(VIRTIO_QUEUE_READY, 1);
	return true;
}

/* A frame to send. */
static bool
virtio_transmit(mbuf_t packet, size_t length)
{
	struct queue *q = &transmit_queue;
	uint8_t *buffer;
	uint16_t id;

	/* the buffers the device has done with */
	while (q->seen != *(volatile uint16_t *)&q->used->idx) {
		VIRTIO_USED_READ_BARRIER();
		if (q->free_count >= QUEUE_SIZE) {
			q->seen++;                      /* (an entry more than there are buffers: a duplicate, not believed) */
			continue;
		}
		q->free[q->free_count++] = (uint16_t)(q->used->ring[q->seen++ % QUEUE_SIZE].id % QUEUE_SIZE);
	}
	if (q->free_count == 0) {
		return false;
	}
	id = q->free[--q->free_count];
	buffer = q->buffers + (size_t)id * BUFFER_SIZE;
	bzero(buffer, sizeof(struct virtio_net_header));
	if (mbuf_copydata(packet, 0, length, buffer + sizeof(struct virtio_net_header)) != 0) {
		q->free[q->free_count++] = id;
		return false;
	}
	q->desc[id].len = (uint32_t)(sizeof(struct virtio_net_header) + length);
	q->avail->ring[q->avail->idx % QUEUE_SIZE] = id;
	__builtin_arm_dmb(0xb);
	q->avail->idx++;
	__builtin_arm_dmb(0xb);
	reg_write(VIRTIO_QUEUE_NOTIFY, QUEUE_TRANSMIT);
	return true;
}

/* Hand up what has arrived; returns how many frames that was. */
static unsigned
virtio_poll(void)
{
	struct queue *q = &receive_queue;
	unsigned frames = 0;

	while (q->seen != *(volatile uint16_t *)&q->used->idx) {
		uint32_t id, length;

		VIRTIO_USED_READ_BARRIER();
		id = q->used->ring[q->seen % QUEUE_SIZE].id % QUEUE_SIZE;
		length = q->used->ring[q->seen % QUEUE_SIZE].len;

		q->seen++;
		if (length > sizeof(struct virtio_net_header) && length <= BUFFER_SIZE) {
			hakios_net_input(q->buffers + (size_t)id * BUFFER_SIZE + sizeof(struct virtio_net_header),
			    length - sizeof(struct virtio_net_header));
		}
		/* give the buffer back */
		q->avail->ring[q->avail->idx % QUEUE_SIZE] = (uint16_t)id;
		__builtin_arm_dmb(0xb);
		q->avail->idx++;
		frames++;
	}
	if (frames) {
		__builtin_arm_dmb(0xb);
		reg_write(VIRTIO_QUEUE_NOTIFY, QUEUE_RECEIVE);
	}
	return frames;
}

static bool
virtio_net_start(uint8_t address[ETHER_ADDR_LEN])
{
	vm_offset_t bus = ml_io_map(VIRTIO_BUS, VIRTIO_SLOTS * VIRTIO_SLOT_SIZE);
	uint32_t features;
	int slot;

	for (slot = 0; slot < VIRTIO_SLOTS; slot++) {
		virtio = bus + (vm_offset_t)slot * VIRTIO_SLOT_SIZE;
		if (reg_read(VIRTIO_MAGIC) == 0x74726976 && reg_read(VIRTIO_DEVICE_ID) == VIRTIO_ID_NET) {
			break;
		}
	}
	if (slot == VIRTIO_SLOTS) {
		printf("net: no virtio network device (start QEMU with -device virtio-net-device)\n");
		return false;
	}
	if (reg_read(VIRTIO_VERSION) != 2) {
		printf("net: slot %d is a legacy transport; start QEMU with -global virtio-mmio.force-legacy=false\n", slot);
		return false;
	}
	reg_write(VIRTIO_STATUS, 0);            /* reset */
	reg_write(VIRTIO_STATUS, STATUS_ACKNOWLEDGE);
	reg_write(VIRTIO_STATUS, STATUS_ACKNOWLEDGE | STATUS_DRIVER);
	reg_write(VIRTIO_DEVICE_FEATURES_SEL, 0);
	features = reg_read(VIRTIO_DEVICE_FEATURES);
	reg_write(VIRTIO_DRIVER_FEATURES_SEL, 0);
	reg_write(VIRTIO_DRIVER_FEATURES, features & VIRTIO_NET_F_MAC);         /* and nothing else of what it offers */
	reg_write(VIRTIO_DRIVER_FEATURES_SEL, 1);
	reg_write(VIRTIO_DRIVER_FEATURES, 1);   /* bit 32: VIRTIO_F_VERSION_1 */
	reg_write(VIRTIO_STATUS, STATUS_ACKNOWLEDGE | STATUS_DRIVER | STATUS_FEATURES_OK);
	if (!(reg_read(VIRTIO_STATUS) & STATUS_FEATURES_OK)) {
		printf("net: slot %d: features refused (the device offers %#x)\n", slot, features);
		return false;
	}
	if (!queue_make(&receive_queue, QUEUE_RECEIVE, true) || !queue_make(&transmit_queue, QUEUE_TRANSMIT, false)) {
		return false;
	}
	if (features & VIRTIO_NET_F_MAC) {
		for (int i = 0; i < ETHER_ADDR_LEN; i++) {
			address[i] = *(volatile uint8_t *)(virtio + VIRTIO_CONFIG + i);
		}
	}
	reg_write(VIRTIO_STATUS, STATUS_ACKNOWLEDGE | STATUS_DRIVER | STATUS_FEATURES_OK | STATUS_DRIVER_OK);
	net_driven = true;
	reg_write(VIRTIO_QUEUE_NOTIFY, QUEUE_RECEIVE);
	printf("net: virtio network device in slot %d (it offers features %#x)\n", slot, features);
	return true;
}

static struct hakios_net_link virtio_link = {
	.name = "QEMU's virtio network device",
	.address = { 0x02, 'r', 'e', 'd', 'w', 'd' },   /* if the device has none: one "locally administered" */
	.up = true,
	.transmit = virtio_transmit,
	.poll = virtio_poll,
};

/*
 * A radio that is only said to be there: boot-arg virtio_wifi=1 has Darwin take the device for Wi-Fi, with one open network
 * in reach, which is joined from the start. Its frames are the virtio device's. With Wi-Fi turned off, or the network left,
 * the link is down and nothing reaches the machine through it, the host's SSH included.
 */
#define VIRTUAL_SSID            "Virtual Wi-Fi"
#define VIRTUAL_FREQUENCY       5180            /* channel 36 */

static _Atomic int radio_phase = HAKIOS_STA_IDLE;

static void
radio_bss(struct hakios_sta_bss *bss)
{
	static const uint8_t rates[] = { 1, 8, 0x8c, 0x12, 0x98, 0x24, 0xb0, 0x48, 0x60, 0x6c };        /* 6 to 54 Mbit/s */
	static const uint8_t address[6] = { 0x02, 'q', 'e', 'm', 'u', 1 };
	const uint8_t length = sizeof(VIRTUAL_SSID) - 1;

	bzero(bss, sizeof(*bss));
	memcpy(bss->bssid, address, sizeof(address));
	memcpy(bss->ssid, VIRTUAL_SSID, length);
	bss->ssid_length = length;
	bss->frequency = VIRTUAL_FREQUENCY;
	bss->rssi = -45;
	bss->beacon_interval = 100;
	bss->capability = 1;                    /* an access point, no encryption */
	bss->elements[0] = 0;                   /* the element with the name */
	bss->elements[1] = length;
	memcpy(bss->elements + 2, VIRTUAL_SSID, length);
	memcpy(bss->elements + 2 + length, rates, sizeof(rates));
	bss->elements_length = (uint16_t)(2 + length + sizeof(rates));
}

static int
radio_leave(void)
{
	radio_phase = HAKIOS_STA_IDLE;
	hakios_net_link_state(false);
	return 0;
}

static int
radio_power(bool on)
{
	if (on) {
		radio_phase = HAKIOS_STA_IDLE;
	} else {
		(void)radio_leave();
		radio_phase = HAKIOS_STA_OFF;
	}
	return 0;
}

static int
radio_scan(__unused const struct hakios_sta_scan *what)
{
	return radio_phase == HAKIOS_STA_OFF ? ENETDOWN : 0;
}

static void
radio_heard(void (*each)(const struct hakios_sta_bss *bss, void *context), void *context)
{
	struct hakios_sta_bss *bss = kalloc_data(sizeof(*bss), Z_WAITOK | Z_ZERO);

	if (bss != NULL) {
		radio_bss(bss);
		each(bss, context);
		kfree_data(bss, sizeof(*bss));
	}
}

static int
radio_join(const struct hakios_sta_join *what)
{
	if (radio_phase == HAKIOS_STA_OFF) {
		return ENETDOWN;
	}
	if (what->ssid_length != sizeof(VIRTUAL_SSID) - 1 || memcmp(what->ssid, VIRTUAL_SSID, what->ssid_length) != 0) {
		return ENOENT;
	}
	radio_phase = HAKIOS_STA_JOINED;
	hakios_net_link_state(true);
	return 0;
}

static void
radio_state(struct hakios_sta_state *state)
{
	bzero(state, sizeof(*state));
	state->phase = radio_phase;
	if (state->phase == HAKIOS_STA_JOINED) {
		radio_bss(&state->bss);
		state->noise = -95;
		state->tx_kbps = 866700;
		state->tx_mcs = 9;
		state->tx_nss = 2;
		state->tx_kind = HAKIOS_STA_RATE_VHT;
		state->tx_mhz = 80;
	}
	memcpy(state->country, "US", 2);
}

static unsigned
radio_channels(struct hakios_sta_channel *channels, unsigned most)
{
	if (most == 0) {
		return 0;
	}
	channels[0] = (struct hakios_sta_channel){ .frequency = VIRTUAL_FREQUENCY };
	return 1;
}

static bool
radio_quality(void)
{
	return false;                           /* always heard the same */
}

static struct hakios_sta_ops virtual_radio = {
	.power = radio_power,
	.scan = radio_scan,
	.heard = radio_heard,
	.join = radio_join,
	.leave = radio_leave,
	.state = radio_state,
	.channels = radio_channels,
	.quality = radio_quality,
};

static void
virtual_radio_start(void)
{
	static const struct hakios_sta_join network = {
		.ssid = VIRTUAL_SSID, .ssid_length = sizeof(VIRTUAL_SSID) - 1, .security = HAKIOS_STA_OPEN,
	};
	int error;

	memcpy(virtual_radio.address, virtio_link.address, sizeof(virtual_radio.address));
	hakios_sta_attach(&virtual_radio);
	error = hakios_sta_ask_join_standing(&network);
	printf("net: a virtual Wi-Fi network, \"%s\"%s\n", VIRTUAL_SSID, error == 0 ? "" : ": not joined");
}

void
hakios_virtio_net_init(void)
{
	uint32_t enabled = 0, wifi = 0;

	if (!PE_parse_boot_argn("virtio_net", &enabled, sizeof(enabled)) || !enabled) {
		return;
	}
	if (!hakios_board_has(HAKIOS_HAS_VIRTIO)) {
		printf("net: disabled: this board's board.dts lists no \"virtio\" (an emulator's MMIO transport)\n");
		return;
	}
	(void)PE_parse_boot_argn("virtio_wifi", &wifi, sizeof(wifi));
	virtio_link.wireless = wifi != 0;
	virtio_link.up = wifi == 0;             /* (a radio's: once the network is joined) */
	if (!virtio_net_start(virtio_link.address) || !hakios_net_attach(&virtio_link)) {
		printf("net: no network interface\n");
	} else if (wifi != 0) {
		virtual_radio_start();
	}
}

void
hakios_virtio_net_quiesce(void)
{
	if (net_driven) {
		reg_write(VIRTIO_STATUS, 0);    /* reset: no more frames written into this kernel's buffers */
		net_driven = false;
	}
}
