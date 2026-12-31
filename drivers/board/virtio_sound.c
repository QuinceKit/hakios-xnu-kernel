/*
 * A virtio sound device as the sink of /dev/hakios-audio (see sys/board/audio.h).
 *
 * Under QEMU's "virt" machine a "virtio-sound-device" plays what Darwin plays: through the host's
 * sound system, or into a file ("-audiodev wav"), whichever back end QEMU is given. Like the
 * input devices (board/virtio_input.c) it sits on the machine's virtio-mmio bus, which must
 * be the current one, not "legacy". Only with boot-arg virtio_sound=1: the bus address is
 * QEMU's and means nothing on the phone.
 *
 * The device has four queues; two are used. Over the control queue its first output stream is
 * set to the one format of /dev/hakios-audio and started, once and for good: a started stream
 * that is given nothing plays nothing. The samples go out over the transmit queue, a hundredth
 * of a second to a buffer. The device gives a buffer back when it has played it, which is what
 * paces us: what does not fit into the buffers waits in a ring, and what does not fit into the
 * ring is lost.
 *
 * If the device has an input stream too, it is the microphone, /dev/hakios-mic, as the phone's is (board/mic.c):
 * 16-bit samples, one channel, 48 kHz, for the audio server's plug-in. The stream runs only while Darwin has the
 * device open, so the host's microphone is listened to only while something records. A read never waits: it gives
 * what has come, a little behind the device, and the audio server makes up the rest with silence.
 *
 * No interrupt is used; while there is sound on its way the queues are looked at 200 times a
 * second, otherwise not at all.
 *
 * The protocol: Virtual I/O Device (VIRTIO) Version 1.2, section 5.14 "Sound Device".
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread_call.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <miscfs/devfs/devfs.h>
#include <pexpert/pexpert.h>
#include <sys/board/audio.h>
#include <sys/board/input.h>
#include <sys/conf.h>
#include <sys/systm.h>
#include <sys/uio.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>  /* xnu-12377: the KMA flags and kmem_alloc moved to the internal header */

#include "virtio.h"
#include "kernel.h"

#define QUEUE_CONTROL           0
#define QUEUE_TX                2
#define QUEUE_RX                3
#define QUEUE_SIZE              64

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

/* the sound device's own messages */
#define SND_R_PCM_INFO          0x0100
#define SND_R_PCM_SET_PARAMS    0x0101
#define SND_R_PCM_PREPARE       0x0102
#define SND_R_PCM_START         0x0104
#define SND_R_PCM_STOP          0x0105
#define SND_S_OK                0x8000
#define SND_D_OUTPUT            0
#define SND_D_INPUT             1
#define SND_PCM_FMT_S16         5
#define SND_PCM_RATE_48000      7

struct snd_query_info {
	uint32_t code;
	uint32_t start_id, count, size;
};
#define SND_PCM_INFO_SIZE       32              /* hda_fn_nid, features, formats (64 bits), rates (64 bits), ... */
#define SND_PCM_INFO_DIRECTION  24              /* ... direction, channels_min, channels_max (a byte each) */
struct snd_pcm_hdr {
	uint32_t code;
	uint32_t stream_id;
};
struct snd_pcm_set_params {
	uint32_t code;
	uint32_t stream_id;
	uint32_t buffer_bytes, period_bytes;
	uint32_t features;
	uint8_t  channels, format, rate, padding;
};
struct snd_pcm_status {
	uint32_t status;
	uint32_t latency_bytes;
};

#define PERIOD_FRAMES           (HAKIOS_AUDIO_RATE / 100)
#define PERIOD_BYTES            (PERIOD_FRAMES * HAKIOS_AUDIO_FRAME)
#define TX_BUFFERS              (QUEUE_SIZE / 2)        /* two descriptors each: 0.32 s in the device at most */
#define RING_FRAMES             16384                   /* a power of two: 0.34 s more */
#define MAX_STREAMS             8
#define RX_BUFFERS              16              /* 0.16 s of the microphone */
#define MIC_FRAMES              16384           /* a power of two */
#define MIC_KEEP                1920            /* 40 ms: how far behind the device a reader is kept */
#define MIC_MOST                4800            /* 100 ms: more than this waiting, and the oldest is skipped */

/* one transmit buffer: what the device reads, then what it writes */
struct tx_buffer {
	uint32_t stream_id;
	int16_t  frames[PERIOD_FRAMES * HAKIOS_AUDIO_CHANNELS];
	struct snd_pcm_status status;
};

/* one receive buffer: what the device reads, then what it writes */
struct rx_buffer {
	uint32_t stream_id;
	int16_t  frames[PERIOD_FRAMES];
	struct snd_pcm_status status;
};

/* what the device reads and writes: the queues' rings (control 0, transmit 1, receive 2), then the buffers */
#define OFFSET_RINGS(q)         ((q) ? 0x1000 + (q) * 0x1000 : 0)
#define OFFSET_DESC(q)          (OFFSET_RINGS(q) + 0x0000)
#define OFFSET_AVAIL(q)         (OFFSET_RINGS(q) + 0x0400)
#define OFFSET_USED(q)          (OFFSET_RINGS(q) + 0x0800)
#define OFFSET_CONTROL          0x1000                  /* a request, and at +0x800 the answer */
#define OFFSET_TX               0x4000
#define OFFSET_RX               (OFFSET_TX + TX_BUFFERS * sizeof(struct tx_buffer))
#define SHARED_SIZE             round_page(OFFSET_RX + RX_BUFFERS * sizeof(struct rx_buffer))

struct queue {
	struct vq_desc *        desc;
	struct vq_avail *       avail;
	struct vq_used *        used;
	uint16_t                seen;           /* how far the used ring has been read */
};

static vm_offset_t regs;
static vm_offset_t shared;
static bool sound_driven;               /* the device set going: reset on the way back to the loader */
static uint64_t shared_phys;
static struct queue control, tx, rx;
static uint32_t stream;

static LCK_GRP_DECLARE(sound_lck_grp, "hakios-virtio-sound");
static LCK_MTX_DECLARE(sound_lock, &sound_lck_grp);
static int16_t ring[RING_FRAMES * HAKIOS_AUDIO_CHANNELS];
/*
 * Silence put before the first frames, and again when everything was played: the audio server gives the frames of a
 * cycle at the time they are due, and on an emulated processor sometimes later. 80 ms of it hides that.
 */
#define CUSHION_FRAMES          (HAKIOS_AUDIO_RATE * 80 / 1000)
static uint32_t ring_head, ring_tail;           /* in frames; play from head, add at tail */
static uint16_t tx_free[TX_BUFFERS];
static uint32_t tx_free_count;
static thread_call_t poll_call;
static bool poll_armed;

static inline uint32_t
reg_read(uint32_t reg)
{
	return *(volatile uint32_t *)(regs + reg);
}

static inline void
reg_write(uint32_t reg, uint32_t value)
{
	*(volatile uint32_t *)(regs + reg) = value;
}

static inline void
reg_write64(uint32_t reg, uint64_t value)
{
	reg_write(reg, (uint32_t)value);
	reg_write(reg + 4, (uint32_t)(value >> 32));
}

static bool
queue_setup(struct queue *q, uint32_t index, int which)
{
	q->desc = (struct vq_desc *)(shared + OFFSET_DESC(which));
	q->avail = (struct vq_avail *)(shared + OFFSET_AVAIL(which));
	q->used = (struct vq_used *)(shared + OFFSET_USED(which));
	q->avail->flags = AVAIL_F_NO_INTERRUPT;
	reg_write(VIRTIO_QUEUE_SEL, index);
	if (reg_read(VIRTIO_QUEUE_NUM_MAX) < QUEUE_SIZE) {
		printf("virtio-sound: queue %u of %u\n", index, reg_read(VIRTIO_QUEUE_NUM_MAX));
		return false;
	}
	reg_write(VIRTIO_QUEUE_NUM, QUEUE_SIZE);
	reg_write64(VIRTIO_QUEUE_DESC, shared_phys + OFFSET_DESC(which));
	reg_write64(VIRTIO_QUEUE_DRIVER, shared_phys + OFFSET_AVAIL(which));
	reg_write64(VIRTIO_QUEUE_DEVICE, shared_phys + OFFSET_USED(which));
	__builtin_arm_dmb(0xb);         /* ISH */
	reg_write(VIRTIO_QUEUE_READY, 1);
	return true;
}

/* Hand the device the descriptor chain that starts at `first`. */
static void
queue_add(struct queue *q, uint32_t index, uint16_t first)
{
	q->avail->ring[q->avail->idx % QUEUE_SIZE] = first;
	__builtin_arm_dmb(0xb);
	q->avail->idx++;
	__builtin_arm_dmb(0xb);
	reg_write(VIRTIO_QUEUE_NOTIFY, index);
}

/*
 * One request over the control queue; the answer begins with a status word, and is waited for. Callers take turns: the
 * driver's start, and then mic_switch_lock. After an answer that did not come in time the descriptors are still the
 * device's: until it has come, late, there is no other request.
 */
static bool control_late;

static bool
control_request(const void *request, uint32_t request_size, void *answer, uint32_t answer_size)
{
	uint8_t *out = (uint8_t *)(shared + OFFSET_CONTROL), *in = out + 0x800;

	if (control_late) {
		if (control.seen == *(volatile uint16_t *)&control.used->idx) {
			printf("virtio-sound: request %#x not made: an earlier one is unanswered\n", *(const uint32_t *)request);
			return false;
		}
		control.seen++;
		control_late = false;
	}
	memcpy(out, request, request_size);
	bzero(in, answer_size);
	control.desc[0] = (struct vq_desc){ .addr = shared_phys + OFFSET_CONTROL, .len = request_size, .flags = DESC_F_NEXT, .next = 1 };
	control.desc[1] = (struct vq_desc){ .addr = shared_phys + OFFSET_CONTROL + 0x800, .len = answer_size, .flags = DESC_F_WRITE };
	queue_add(&control, QUEUE_CONTROL, 0);
	for (int tries = 0; control.seen == *(volatile uint16_t *)&control.used->idx; tries++) {
		if (tries == 1000) {
			printf("virtio-sound: no answer to request %#x\n", *(const uint32_t *)request);
			control_late = true;
			return false;
		}
		delay_for_interval(1, NSEC_PER_MSEC);
	}
	control.seen++;
	VIRTIO_USED_READ_BARRIER();
	memcpy(answer, in, answer_size);
	if (*(const uint32_t *)answer != SND_S_OK) {
		printf("virtio-sound: request %#x refused: %#x\n", *(const uint32_t *)request, *(const uint32_t *)answer);
		return false;
	}
	return true;
}

/* With sound_lock held: take back the buffers the device has played, give it what waits in the ring. */
static void
sound_pump(void)
{
	while (tx.seen != *(volatile uint16_t *)&tx.used->idx) {
		uint32_t id;

		VIRTIO_USED_READ_BARRIER();
		id = tx.used->ring[tx.seen++ % QUEUE_SIZE].id;
		/*
		 * (the device's id is the chain's first descriptor, 2n for buffer n: one past the buffers, odd, or one more
		 * than there are -- a duplicate -- would have the frames written past the shared memory, and is not believed)
		 */
		if (id % 2 != 0 || id / 2 >= TX_BUFFERS || tx_free_count >= TX_BUFFERS) {
			printf("virtio-sound: the device gives back buffer %u, which is not one of ours to take back\n", id);
			continue;
		}
		tx_free[tx_free_count++] = (uint16_t)(id / 2);
	}
	while (tx_free_count != 0 && ring_tail - ring_head >= PERIOD_FRAMES) {
		uint16_t n = tx_free[--tx_free_count];
		struct tx_buffer *buffer = (struct tx_buffer *)(shared + OFFSET_TX) + n;

		buffer->stream_id = stream;
		for (uint32_t i = 0; i < PERIOD_FRAMES; i++, ring_head++) {
			buffer->frames[2 * i] = ring[2 * (ring_head % RING_FRAMES)];
			buffer->frames[2 * i + 1] = ring[2 * (ring_head % RING_FRAMES) + 1];
		}
		queue_add(&tx, QUEUE_TX, (uint16_t)(2 * n));
	}
}

static void
sound_poll(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	uint64_t deadline;

	lck_mtx_lock(&sound_lock);
	sound_pump();
	/* as long as the device has buffers of ours, or there is a whole one to give it */
	poll_armed = tx_free_count != TX_BUFFERS || ring_tail - ring_head >= PERIOD_FRAMES;
	if (poll_armed) {
		clock_interval_to_deadline(5, NSEC_PER_MSEC, &deadline);
		thread_call_enter_delayed(poll_call, deadline);
	}
	lck_mtx_unlock(&sound_lock);
}

/* The sink: see sys/board/audio.h. */
static uint32_t
sound_play(const int16_t *frames, uint32_t count)
{
	uint32_t room, taken;
	uint64_t deadline;

	lck_mtx_lock(&sound_lock);
	sound_pump();
	if (tx_free_count == TX_BUFFERS && ring_tail - ring_head < PERIOD_FRAMES) {
		for (uint32_t i = 0; i < CUSHION_FRAMES; i++, ring_tail++) {
			ring[2 * (ring_tail % RING_FRAMES)] = 0;
			ring[2 * (ring_tail % RING_FRAMES) + 1] = 0;
		}
	}
	room = RING_FRAMES - (ring_tail - ring_head);
	taken = count < room ? count : room;
	for (uint32_t i = 0; i < taken; i++, ring_tail++) {
		ring[2 * (ring_tail % RING_FRAMES)] = frames[2 * i];
		ring[2 * (ring_tail % RING_FRAMES) + 1] = frames[2 * i + 1];
	}
	sound_pump();
	if (!poll_armed) {
		poll_armed = true;
		clock_interval_to_deadline(5, NSEC_PER_MSEC, &deadline);
		thread_call_enter_delayed(poll_call, deadline);
	}
	lck_mtx_unlock(&sound_lock);
	return taken;
}

/* ---- the microphone ------------------------------------------------------------------------------------------ */

static uint32_t mic_stream;
static bool mic_there, mic_open, mic_primed;    /* primed: the reader is MIC_KEEP behind; false after it ran dry */
static int16_t mic_ring[MIC_FRAMES];            /* under sound_lock, as the two counts */
static uint64_t mic_written, mic_read;
static thread_call_t mic_call;
static LCK_MTX_DECLARE(mic_switch_lock, &sound_lck_grp);        /* opening and closing: the control queue's */

static void
mic_poll(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	uint64_t deadline;

	lck_mtx_lock(&sound_lock);
	while (rx.seen != *(volatile uint16_t *)&rx.used->idx) {
		const struct rx_buffer *buffer;
		uint32_t id, count;

		VIRTIO_USED_READ_BARRIER();
		id = rx.used->ring[rx.seen % QUEUE_SIZE].id;
		count = rx.used->ring[rx.seen++ % QUEUE_SIZE].len;
		if (id % 2 != 0 || id / 2 >= RX_BUFFERS) {
			printf("virtio-sound: the device gives back receive buffer %u, which is not one of ours\n", id);
			continue;
		}
		buffer = (const struct rx_buffer *)(shared + OFFSET_RX) + id / 2;
		/* (the length is with the status) */
		count = count > sizeof(struct snd_pcm_status) ? (count - (uint32_t)sizeof(struct snd_pcm_status)) / 2 : 0;
		count = count < PERIOD_FRAMES ? count : PERIOD_FRAMES;
		for (uint32_t i = 0; i < count; i++) {
			mic_ring[mic_written++ % MIC_FRAMES] = buffer->frames[i];
		}
		queue_add(&rx, QUEUE_RX, (uint16_t)id);
	}
	if (mic_open) {
		clock_interval_to_deadline(5, NSEC_PER_MSEC, &deadline);
		thread_call_enter_delayed(mic_call, deadline);
	}
	lck_mtx_unlock(&sound_lock);
}

/*
 * The host's microphone is listened to while Darwin has the device open and the host's user has allowed it (the host's
 * command, by board/virtio_input.c). Without that a read gives nothing, which the audio server takes as silence.
 */
static _Atomic bool mic_wanted, mic_allowed;
static thread_call_t mic_allow_call;

/* Makes it so. Both are read with the lock held: whoever comes last has the last word, and off stays off. */
static bool
mic_follow(void)
{
	struct snd_pcm_hdr command = { .stream_id = mic_stream };
	uint32_t status;
	bool on, done;

	lck_mtx_lock(&mic_switch_lock);
	on = mic_wanted && mic_allowed;
	command.code = on ? SND_R_PCM_START : SND_R_PCM_STOP;
	done = mic_open == on || control_request(&command, sizeof(command), &status, sizeof(status));
	if (done && mic_open != on) {
		lck_mtx_lock(&sound_lock);
		mic_open = on;
		mic_primed = false;
		mic_read = mic_written;
		lck_mtx_unlock(&sound_lock);
		if (on) {
			thread_call_enter(mic_call);
		}
		printf("virtio-sound: the microphone is %s\n", on ? "listened to" : "off");
	}
	lck_mtx_unlock(&mic_switch_lock);
	return done;
}

static void
mic_allow_changed(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	(void)mic_follow();
}

bool
hakios_microphone_allow(bool allowed)
{
	if (mic_allow_call == NULL) {
		return false;
	}
	mic_allowed = allowed;
	printf("virtio-sound: the microphone %s be listened to\n", allowed ? "may" : "may not");
	thread_call_enter(mic_allow_call);
	return true;
}

static int
mic_dev_open(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	mic_wanted = true;
	if (!mic_follow()) {
		mic_wanted = false;     /* (no close follows an open that failed) */
		return EIO;
	}
	return 0;
}

/* (on the last close) */
static int
mic_dev_close(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	mic_wanted = false;
	(void)mic_follow();
	return 0;
}

static int
mic_dev_read(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	int16_t part[PERIOD_FRAMES];
	int error = 0;

	while (error == 0 && uio_resid(uio) >= 2) {
		uint64_t want = (uint64_t)uio_resid(uio) / 2, waiting;

		want = want < PERIOD_FRAMES ? want : PERIOD_FRAMES;
		lck_mtx_lock(&sound_lock);
		waiting = mic_written - mic_read;
		if (waiting > MIC_MOST) {
			mic_read = mic_written - MIC_KEEP;
			waiting = MIC_KEEP;
		}
		if (!mic_primed && waiting < MIC_KEEP) {
			want = 0;
		} else {
			mic_primed = waiting >= want;
			want = want < waiting ? want : waiting;
		}
		for (uint64_t i = 0; i < want; i++) {
			part[i] = mic_ring[mic_read++ % MIC_FRAMES];
		}
		lck_mtx_unlock(&sound_lock);
		if (want == 0) {
			break;
		}
		error = uiomove((caddr_t)part, (int)(want * 2), uio);
	}
	return error;
}

static const struct cdevsw mic_cdevsw = {
	.d_open = mic_dev_open, .d_close = mic_dev_close, .d_read = mic_dev_read, .d_write = eno_rdwrt,
	.d_ioctl = eno_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

/* The input stream made ready; it is started when Darwin opens the device. */
static bool
mic_attach(void)
{
	const struct snd_pcm_set_params params = { .code = SND_R_PCM_SET_PARAMS, .stream_id = mic_stream,
		                                   .buffer_bytes = RX_BUFFERS * PERIOD_FRAMES * 2, .period_bytes = PERIOD_FRAMES * 2,
		                                   .channels = 1, .format = SND_PCM_FMT_S16, .rate = SND_PCM_RATE_48000 };
	const struct snd_pcm_hdr prepare = { .code = SND_R_PCM_PREPARE, .stream_id = mic_stream };
	uint32_t status;
	int major;

	if (!control_request(&params, sizeof(params), &status, sizeof(status)) ||
	    !control_request(&prepare, sizeof(prepare), &status, sizeof(status))) {
		return false;
	}
	for (uint16_t n = 0; n < RX_BUFFERS; n++) {
		((struct rx_buffer *)(shared + OFFSET_RX))[n].stream_id = mic_stream;
		queue_add(&rx, QUEUE_RX, (uint16_t)(2 * n));
	}
	mic_call = thread_call_allocate(mic_poll, NULL);
	mic_allow_call = thread_call_allocate(mic_allow_changed, NULL);
	major = cdevsw_add(-1, &mic_cdevsw);
	return major >= 0 &&
	       devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "hakios-mic") != NULL;
}

/* ---- the device ---------------------------------------------------------------------------------------------- */

static bool
sound_attach(int slot)
{
	uint8_t streams[sizeof(uint32_t) + MAX_STREAMS * SND_PCM_INFO_SIZE];     /* a status word, then the streams */
	struct snd_query_info query = { .code = SND_R_PCM_INFO, .size = SND_PCM_INFO_SIZE };
	struct snd_pcm_set_params params = { .code = SND_R_PCM_SET_PARAMS, .buffer_bytes = TX_BUFFERS * PERIOD_BYTES,
		                             .period_bytes = PERIOD_BYTES, .channels = HAKIOS_AUDIO_CHANNELS,
		                             .format = SND_PCM_FMT_S16, .rate = SND_PCM_RATE_48000 };
	struct snd_pcm_hdr command = { 0 };
	uint32_t status, count;

	if (kmem_alloc_contig(kernel_map, &shared, SHARED_SIZE, PAGE_MASK, 0, 0, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
	    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		return false;
	}
	shared_phys = kvtophys(shared);

	reg_write(VIRTIO_STATUS, 0);            /* reset */
	reg_write(VIRTIO_STATUS, STATUS_ACKNOWLEDGE);
	reg_write(VIRTIO_STATUS, STATUS_ACKNOWLEDGE | STATUS_DRIVER);
	reg_write(VIRTIO_DRIVER_FEATURES_SEL, 0);
	reg_write(VIRTIO_DRIVER_FEATURES, 0);
	reg_write(VIRTIO_DRIVER_FEATURES_SEL, 1);
	reg_write(VIRTIO_DRIVER_FEATURES, 1);   /* bit 32: VIRTIO_F_VERSION_1 */
	reg_write(VIRTIO_STATUS, STATUS_ACKNOWLEDGE | STATUS_DRIVER | STATUS_FEATURES_OK);
	if (!(reg_read(VIRTIO_STATUS) & STATUS_FEATURES_OK)) {
		printf("virtio-sound: slot %d: features refused\n", slot);
		return false;
	}
	if (!queue_setup(&control, QUEUE_CONTROL, 0) || !queue_setup(&tx, QUEUE_TX, 1) || !queue_setup(&rx, QUEUE_RX, 2)) {
		return false;
	}
	/* every transmit buffer is a chain of two descriptors that never changes */
	for (uint16_t n = 0; n < TX_BUFFERS; n++) {
		uint64_t buffer = shared_phys + OFFSET_TX + (uint64_t)n * sizeof(struct tx_buffer);

		tx.desc[2 * n] = (struct vq_desc){ .addr = buffer, .len = offsetof(struct tx_buffer, status), .flags = DESC_F_NEXT,
			                           .next = (uint16_t)(2 * n + 1) };
		tx.desc[2 * n + 1] = (struct vq_desc){ .addr = buffer + offsetof(struct tx_buffer, status),
			                               .len = sizeof(struct snd_pcm_status), .flags = DESC_F_WRITE };
		tx_free[tx_free_count++] = n;
	}
	for (uint16_t n = 0; n < RX_BUFFERS; n++) {
		uint64_t buffer = shared_phys + OFFSET_RX + (uint64_t)n * sizeof(struct rx_buffer);

		rx.desc[2 * n] = (struct vq_desc){ .addr = buffer, .len = sizeof(uint32_t), .flags = DESC_F_NEXT,
			                           .next = (uint16_t)(2 * n + 1) };
		rx.desc[2 * n + 1] = (struct vq_desc){ .addr = buffer + offsetof(struct rx_buffer, frames),
			                               .len = sizeof(struct rx_buffer) - offsetof(struct rx_buffer, frames), .flags = DESC_F_WRITE };
	}
	reg_write(VIRTIO_STATUS, STATUS_ACKNOWLEDGE | STATUS_DRIVER | STATUS_FEATURES_OK | STATUS_DRIVER_OK);
	sound_driven = true;

	/* the first stream that plays */
	count = *(volatile uint32_t *)(regs + VIRTIO_CONFIG + 4);
	if (count > MAX_STREAMS) {
		count = MAX_STREAMS;
	}
	query.count = count;
	if (count == 0 || !control_request(&query, sizeof(query), streams, sizeof(uint32_t) + count * SND_PCM_INFO_SIZE)) {
		return false;
	}
	for (uint32_t i = 0; i < count && !mic_there; i++) {
		mic_there = streams[sizeof(uint32_t) + i * SND_PCM_INFO_SIZE + SND_PCM_INFO_DIRECTION] == SND_D_INPUT;
		mic_stream = i;
	}
	for (stream = 0; stream < count; stream++) {
		if (streams[sizeof(uint32_t) + stream * SND_PCM_INFO_SIZE + SND_PCM_INFO_DIRECTION] == SND_D_OUTPUT) {
			break;
		}
	}
	if (stream == count) {
		printf("virtio-sound: slot %d: no output stream among %u\n", slot, count);
		return false;
	}
	params.stream_id = command.stream_id = stream;
	if (!control_request(&params, sizeof(params), &status, sizeof(status))) {
		return false;
	}
	command.code = SND_R_PCM_PREPARE;
	if (!control_request(&command, sizeof(command), &status, sizeof(status))) {
		return false;
	}
	command.code = SND_R_PCM_START;
	return control_request(&command, sizeof(command), &status, sizeof(status));
}

extern void HakiosHapticsReady(void);             /* iokit/Kernel/BoardHaptics.cpp */

void
hakios_virtio_sound_init(void)
{
	uint32_t enabled = 0;
	vm_offset_t bus;

	if (!PE_parse_boot_argn("virtio_sound", &enabled, sizeof(enabled)) || !enabled) {
		return;
	}
	if (!hakios_board_has(HAKIOS_HAS_VIRTIO)) {
		printf("virtio-sound: disabled: this board's board.dts lists no \"virtio\"\n");
		return;
	}
	bus = ml_io_map(VIRTIO_BUS, VIRTIO_SLOTS * VIRTIO_SLOT_SIZE);
	for (int slot = 0; slot < VIRTIO_SLOTS; slot++) {
		regs = bus + (vm_offset_t)slot * VIRTIO_SLOT_SIZE;
		if (reg_read(VIRTIO_MAGIC) != 0x74726976 || reg_read(VIRTIO_DEVICE_ID) != VIRTIO_ID_SOUND) {
			continue;
		}
		if (reg_read(VIRTIO_VERSION) != 2) {
			printf("virtio-sound: slot %d is a legacy transport; start QEMU with -global virtio-mmio.force-legacy=false\n", slot);
			continue;
		}
		if (sound_attach(slot)) {
			printf("virtio-sound: device in slot %d, stream %u\n", slot, stream);
			poll_call = thread_call_allocate(sound_poll, NULL);
			hakios_audio_set_sink("the virtio sound device", sound_play);
			if (mic_there) {
				printf("virtio-sound: stream %u is %s\n", mic_stream,
				    mic_attach() ? "the microphone, /dev/hakios-mic" : "no microphone: refused");
			}
			/*
			 * QEMU has no motor, and the audio plug-in drops what iOS plays on its actuator. Its haptic server has
			 * to run all the same: a ringtone has a track of vibrations, and the player waited for that server for
			 * ever, before the first sound.
			 */
			HakiosHapticsReady();
		}
		return;
	}
	printf("virtio-sound: no sound device\n");
}

void
hakios_virtio_sound_quiesce(void)
{
	if (sound_driven) {
		reg_write(VIRTIO_STATUS, 0);    /* reset: nothing more read from, or written into, this kernel's buffers */
		sound_driven = false;
	}
}
