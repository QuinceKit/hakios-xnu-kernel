/*
 * A camera for a machine without one (QEMU): boot-arg camera_virtual=1 makes /dev/hakios-camera, whose frames a program
 * of the host writes into the memory shared with it (sys/board/virtual_camera.h: the layout, and what each side may
 * do). Without that memory or that program, and when it writes nothing more, the frames are dark: whoever reads them
 * need not know.
 *
 * The device is the phones' (sys/board/camera.h), with these differences:
 *   the frames are finished pictures, NV12 (HAKIOS_CAMERA_FORMAT_NV12), not a sensor's RAW10;
 *   a read of the header alone does not wait and is no use of the camera: the host's webcam stays off;
 *   both cameras are there, the back one (0) and the front one (1), one at a time; the host is told which is used
 *   and may show another picture for each;
 *   the exposure and the focus are taken and change nothing.
 *
 * The host is told that the camera is in use with each frame read, and that it is not a second after the last one or
 * at the last close: a webcam's light is on only meanwhile.
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread_call.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <miscfs/devfs/devfs.h>
#include <pexpert/pexpert.h>
#include <sys/board/camera.h>
#include <sys/board/virtual_camera.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/uio.h>

#include "kernel.h"
#include "board.h"

#define FRAME_MS        33              /* the least from one frame to the next */
#define REPEAT_MS       100             /* the host has no new one: the newest again after this long */
#define QUIET_MS        3000            /* the host's counter has stood still this long: its program is gone */
#define IDLE_MS         1000            /* no read for this long: not in use */
#define LOOK_MS         5
#define DARK_WIDTH      1280u           /* the shape of the dark frames until the host has said one */
#define DARK_HEIGHT     960u
#define GAIN_UNITY      256u

static LCK_GRP_DECLARE(vcam_lck_grp, "hakios-virtual-camera");
static LCK_MTX_DECLARE(vcam_lock, &vcam_lck_grp);

static volatile struct hakios_vcam *shared;     /* NULL: no memory shared with the host, or not looked for yet */
static bool memory_looked_for;
static int vcam_major;
static thread_call_t idle_call;
/* (with vcam_lock held, from here on) */
static uint32_t sensor;                 /* 0 the back camera, 1 the front one */
static uint32_t given, beat;            /* the host's number of the frame given last, and the guest's own word */
static bool given_any, in_use;
static uint64_t frames, last_frame_ms, given_ms; /* (last_frame_ms: the last read's beginning or its frame, for use_say) */
static uint32_t counter;                /* the host's sequence as last seen, and when it changed */
static uint64_t counter_ms;
static bool counted;
static uint32_t dark_width = DARK_WIDTH, dark_height = DARK_HEIGHT;
static bool said_unusable;
static uint8_t dark_row[2][512];        /* black's Y and its CbCr */

static uint64_t
now_ms(void)
{
	uint64_t ns = 0;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / NSEC_PER_MSEC;
}

static void
use_say(bool used)
{
	if (shared != NULL) {
		if (used) {
			shared->beat = ++beat;
		}
		__atomic_store_n(&shared->in_use, used ? 1u + sensor : 0u, __ATOMIC_RELEASE);
	}
	if (used != in_use) {
		in_use = used;
		printf("virtual camera: %s\n", used ? "in use" : "not in use any more");
	}
}

static void
idle_later(void)
{
	uint64_t deadline;

	clock_interval_to_deadline(IDLE_MS, NSEC_PER_MSEC, &deadline);
	thread_call_enter_delayed(idle_call, deadline);
}

static void
idle_look(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	lck_mtx_lock(&vcam_lock);
	if (in_use) {
		if (now_ms() - last_frame_ms >= IDLE_MS) {
			use_say(false);
		} else {
			idle_later();
		}
	}
	lck_mtx_unlock(&vcam_lock);
}

/*
 * The host's newest frame, if it has one that can be used: its words copied and checked. false: a dark one is to be
 * given, of the shape there was last (a change of shape has the reader start anew).
 */
static bool
host_frame(struct hakios_vcam *c)
{
	uint64_t now = now_ms();

	if (shared == NULL || !hakios_vcam_copy(shared, c)) {
		counted = false;
		return false;
	}
	if (!hakios_vcam_usable(c, HAKIOS_VCAM_BYTES)) {
		if (!said_unusable) {
			said_unusable = true;
			printf("virtual camera: the host's frames cannot be used: version %u, %ux%u, stride %u, format %u, %u buffers, "
			    "newest %u\n", c->version, c->width, c->height, c->stride, c->format, c->buffers, c->newest);
		}
		return false;
	}
	said_unusable = false;
	dark_width = c->width;
	dark_height = c->height;
	if (!counted || c->sequence != counter) {
		counted = true;
		counter = c->sequence;
		counter_ms = now;
	}
	return now - counter_ms < QUIET_MS;
}

static int
vcam_open(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	lck_mtx_lock(&vcam_lock);
	if (!memory_looked_for) {
		uint32_t screen[4] = { 0 };

		memory_looked_for = true;
		shared = HakiosHostWindowEnd(HAKIOS_VCAM_BYTES, screen);
		if (shared != NULL && !hakios_vcam_room(screen[0], screen[1], screen[2], screen[3])) {
			printf("virtual camera: the screen's pictures reach into the camera's part of the shared memory\n");
			shared = NULL;
		}
		if (shared != NULL) {
			beat = shared->beat;
			shared->in_use = 0;
		}
		printf("virtual camera: %s\n", shared != NULL ? "the host's frames, from the memory shared with it" :
		    "no memory shared with the host for it: dark frames");
	}
	lck_mtx_unlock(&vcam_lock);
	return 0;
}

static int
vcam_close(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	lck_mtx_lock(&vcam_lock);
	use_say(false);
	lck_mtx_unlock(&vcam_lock);
	return 0;
}

static int
dark_plane(struct uio *uio, const uint8_t *row, uint64_t bytes)
{
	int error = 0;

	while (error == 0 && bytes > 0 && uio_resid(uio) > 0) {
		uint32_t n = bytes < sizeof(dark_row[0]) ? (uint32_t)bytes : (uint32_t)sizeof(dark_row[0]);

		error = uiomove(__DECONST(caddr_t, row), (int)n, uio);
		bytes -= n;
	}
	return error;
}

static int
vcam_read(__unused dev_t dev, struct uio *uio, __unused int flags)
{
	struct hakios_camera_frame f = { .header_bytes = sizeof(f), .format = HAKIOS_CAMERA_FORMAT_NV12,
		.exposure_lines = 1000, .line_ns = 16667, .gain = GAIN_UNITY, .gain_unity = GAIN_UNITY,
		.gain_max = GAIN_UNITY, .frame_lines = 2000, .frame_lines_min = 2000, .frame_lines_max = 2000, .margin = 8,
		.focus = HAKIOS_CAMERA_NO_FOCUS, .chip = "VIRTUAL", .darwin_back = 0, .darwin_front = 1 };
	struct hakios_vcam c;
	uint64_t began = now_ms();
	bool there;
	int error;

	if (uio_resid(uio) < (user_ssize_t)sizeof(f)) {
		return EINVAL;
	}
	memcpy(f.magic, HAKIOS_CAMERA_MAGIC, sizeof(f.magic));
	bool header_only = uio_resid(uio) == (user_ssize_t)sizeof(f);

	lck_mtx_lock(&vcam_lock);
	if (!header_only) {
		use_say(true);
		last_frame_ms = began;
		idle_later();
	}
	for (;;) {
		uint64_t now = now_ms(), waited = now - began;

		there = host_frame(&c);
		/* (since the last frame, not since this read began: a reader busy with that one for longer waits no more) */
		if (header_only || waited >= REPEAT_MS || (there && now - given_ms >= FRAME_MS / 2 &&
		    (!given_any || c.sequence != given))) {
			break;
		}
		struct timespec ts = { 0, LOOK_MS * NSEC_PER_MSEC };

		error = msleep(&vcam_lock, &vcam_lock, PZERO | PCATCH, "hakios-virtual-camera", &ts);
		if (error != 0 && error != EWOULDBLOCK) {
			lck_mtx_unlock(&vcam_lock);
			return error;
		}
	}
	if (!header_only) {
		given_any = there;
		given = there ? c.sequence : 0;
		frames++;
		last_frame_ms = given_ms = now_ms();
	}
	f.width = there ? c.width : dark_width;
	f.height = there ? c.height : dark_height;
	f.stride = there ? c.stride : dark_width;
	f.sequence = frames;
	f.time = mach_absolute_time();
	f.sensor = sensor;
	lck_mtx_unlock(&vcam_lock);

	error = uiomove((caddr_t)&f, (int)sizeof(f), uio);
	if (error != 0 || header_only) {
		return error;
	}
	if (!there) {
		error = dark_plane(uio, dark_row[0], (uint64_t)f.stride * f.height);
		return error != 0 ? error : dark_plane(uio, dark_row[1], (uint64_t)f.stride * (f.height / 2));
	}
	/*
	 * Straight from the shared memory: the host writes two other buffers before it comes to this one again, and a reader
	 * held up for that long gets a picture of two frames, not a wrong one
	 */
	return uiomove((caddr_t)(uintptr_t)shared + c.offset[c.newest], (int)hakios_vcam_frame_bytes(c.stride, c.height), uio);
}

static int
vcam_write(__unused dev_t dev, struct uio *uio, __unused int flags)
{
	struct hakios_camera_command c;
	int error;

	if (uio_resid(uio) != (user_ssize_t)sizeof(c)) {
		return EINVAL;          /* (a picture kept for the host: HAKIOS_CAMERA_KEEP is a phone's) */
	}
	error = uiomove((caddr_t)&c, (int)sizeof(c), uio);
	if (error != 0) {
		return error;
	}
	switch (c.command) {
	case HAKIOS_CAMERA_EXPOSURE:
	case HAKIOS_CAMERA_FOCUS:
		return 0;
	case HAKIOS_CAMERA_SENSOR:
		if (c.a > 1) {
			return EINVAL;
		}
		lck_mtx_lock(&vcam_lock);
		sensor = c.a;
		lck_mtx_unlock(&vcam_lock);
		return 0;
	default:
		return EINVAL;
	}
}

static const struct cdevsw vcam_cdevsw = {
	.d_open = vcam_open,
	.d_close = vcam_close,
	.d_read = vcam_read,
	.d_write = vcam_write,
	.d_ioctl = eno_ioctl,
	.d_stop = eno_stop,
	.d_reset = eno_reset,
	.d_select = eno_select,
	.d_mmap = eno_mmap,
	.d_strategy = eno_strat,
	.d_type = 0,
};

void
hakios_virtual_camera_init(void)
{
	uint32_t wanted = 0;

	/* camera_virtual=1: a camera whose frames the host writes (only on a machine with virtio devices: QEMU) */
	if (!hakios_board_has(HAKIOS_HAS_VIRTIO) || !PE_parse_boot_argn("camera_virtual", &wanted, sizeof(wanted)) || wanted != 1) {
		return;
	}
	memset(dark_row[1], 128, sizeof(dark_row[1]));
	idle_call = thread_call_allocate(idle_look, NULL);
	vcam_major = cdevsw_add(-1, &vcam_cdevsw);
	if (idle_call == NULL || vcam_major < 0 ||
	    devfs_make_node(makedev(vcam_major, 0), DEVFS_CHAR, 0, 0, 0666, "hakios-camera") == NULL) {
		printf("virtual camera: /dev/hakios-camera cannot be made\n");
		return;
	}
	printf("virtual camera: /dev/hakios-camera, its frames from the host\n");
}
