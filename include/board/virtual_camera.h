/*
 * The virtual camera's memory, shared with a program of the computer QEMU runs on: that program writes the frames
 * (a picture, a test pattern, a webcam), the kernel gives them out as /dev/hakios-camera's (boot-arg camera_virtual=1;
 * board/virtual_camera.c, sys/board/camera.h). It is the last HAKIOS_VCAM_BYTES of the window shared with the host
 * (iokit/Kernel/HakiosHostGPU.cpp), behind the two pictures of the screen in the window's last 32 MB (HOST_SCREEN_* in
 * the loader's ramfb.c): two of 828x1792 leave 10.3 MB there, not 12. A screen whose picture reaches into it leaves no
 * room for the camera (hakios_vcam_room()).
 *
 * This header is all there is to agree on, and a program in another language takes the numbers from it. Every word is
 * little-endian, 32 bits. The host's are written by the host only, the guest's by the guest only.
 *
 * The host: magic 0; the shape, the buffers' offsets, the version; then the magic. A frame: into a buffer that is not
 * `newest`, then `newest`, then `sequence` + 1. The same picture again: `sequence` + 1 alone. At its end: magic 0.
 * The guest writes `in_use` (1 the back camera, 2 the front one) and a new `beat` with each frame that a program reads,
 * and `in_use` 0 when it is closed or a second passes without a read. A guest that was stopped or killed leaves `in_use` as it was: the host takes the
 * camera for used only while `beat` changes too, and only then may it open a webcam.
 *
 * Nothing in here is to be believed by the kernel: it copies the host's words once (hakios_vcam_copy()), and uses the copy
 * if hakios_vcam_usable() says so.
 */
#ifndef _SYS_HAKIOS_VIRTUAL_CAMERA_H_
#define _SYS_HAKIOS_VIRTUAL_CAMERA_H_

#include <stdbool.h>
#include <stdint.h>

#define HAKIOS_VCAM_SCREEN_BYTES 0x2000000u     /* the window's end that is the screen's and the camera's */
#define HAKIOS_VCAM_BYTES       0xa00000u       /* the camera's: the last of it */
#define HAKIOS_VCAM_MAGIC       0x314d4356u     /* "VCM1" */
#define HAKIOS_VCAM_VERSION     1u
#define HAKIOS_VCAM_NV12        2u              /* 8-bit YCbCr 4:2:0, full range, BT.601: the Y rows, then the CbCr rows */
#define HAKIOS_VCAM_BUFFERS     3u              /* the most there may be; the least is 2 */
#define HAKIOS_VCAM_DATA        0x1000u         /* the first byte a buffer may be at, from the start of the camera's part */
#define HAKIOS_VCAM_LEAST       16u             /* pixels each way */
#define HAKIOS_VCAM_MOST        4096u

struct hakios_vcam {
	/* the host's */
	uint32_t        magic;                  /* 0x00 */
	uint32_t        version;                /* 0x04 */
	uint32_t        width, height;          /* 0x08: pixels, even */
	uint32_t        stride;                 /* 0x10: bytes from a row to the next, of both planes: even */
	uint32_t        format;                 /* 0x14: HAKIOS_VCAM_NV12 */
	uint32_t        buffers;                /* 0x18 */
	uint32_t        offset[HAKIOS_VCAM_BUFFERS]; /* 0x1c: each buffer's first byte, a multiple of 64 */
	uint32_t        newest;                 /* 0x28: the buffer with the newest frame */
	uint32_t        sequence;               /* 0x2c: one more after each frame */
	uint32_t        unused[4];
	/* the guest's */
	uint32_t        in_use;                 /* 0x40: 0 no, 1 the back camera, 2 the front one */
	uint32_t        beat;                   /* 0x44 */
	uint32_t        unused_guest[14];
};
_Static_assert(sizeof(struct hakios_vcam) == 128, "the camera's words are 128 bytes: the host's program counts on it");

/* a frame's bytes: the Y rows and half as many of CbCr (of a shape hakios_vcam_usable() took, no more than 25 MB) */
static inline uint64_t
hakios_vcam_frame_bytes(uint32_t stride, uint32_t height)
{
	return (uint64_t)stride * height + (uint64_t)stride * (height / 2);
}

/* the host's words, each read once: what is checked is then what is used. false: the host has none there */
static inline bool
hakios_vcam_copy(const volatile struct hakios_vcam *shared, struct hakios_vcam *copy)
{
	*copy = (struct hakios_vcam){ .magic = __atomic_load_n(&shared->magic, __ATOMIC_ACQUIRE) };
	if (copy->magic != HAKIOS_VCAM_MAGIC) {
		return false;
	}
	copy->version = shared->version;
	copy->width = shared->width;
	copy->height = shared->height;
	copy->stride = shared->stride;
	copy->format = shared->format;
	copy->buffers = shared->buffers;
	for (unsigned i = 0; i < HAKIOS_VCAM_BUFFERS; i++) {
		copy->offset[i] = shared->offset[i];
	}
	/* (the sequence first: the buffer read after it has that frame or a newer one) */
	copy->sequence = __atomic_load_n(&shared->sequence, __ATOMIC_ACQUIRE);
	copy->newest = __atomic_load_n(&shared->newest, __ATOMIC_ACQUIRE);
	return true;
}

/* whether a copy describes frames that lie whole within the camera's BYTES, clear of its words and of each other */
static inline bool
hakios_vcam_usable(const struct hakios_vcam *c, uint32_t bytes)
{
	uint64_t frame;

	if (c->magic != HAKIOS_VCAM_MAGIC || c->version != HAKIOS_VCAM_VERSION || c->format != HAKIOS_VCAM_NV12 ||
	    c->width < HAKIOS_VCAM_LEAST || c->width > HAKIOS_VCAM_MOST || c->width % 2 != 0 ||
	    c->height < HAKIOS_VCAM_LEAST || c->height > HAKIOS_VCAM_MOST || c->height % 2 != 0 ||
	    c->stride < c->width || c->stride > HAKIOS_VCAM_MOST || c->stride % 2 != 0 ||
	    c->buffers < 2 || c->buffers > HAKIOS_VCAM_BUFFERS || c->newest >= c->buffers) {
		return false;
	}
	frame = hakios_vcam_frame_bytes(c->stride, c->height);
	for (unsigned i = 0; i < c->buffers; i++) {
		if (c->offset[i] < HAKIOS_VCAM_DATA || c->offset[i] % 64 != 0 || c->offset[i] + frame > bytes) {
			return false;
		}
		for (unsigned k = 0; k < i; k++) {
			if (c->offset[i] < c->offset[k] + frame && c->offset[k] < c->offset[i] + frame) {
				return false;
			}
		}
	}
	return true;
}

/*
 * Whether the screen leaves the camera its part: HEIGHT rows of STRIDE bytes at SHOWN and at DRAWN, from the start of
 * the window's last HAKIOS_VCAM_SCREEN_BYTES, end before the camera's begins
 */
static inline bool
hakios_vcam_room(uint32_t stride, uint32_t height, uint32_t shown, uint32_t drawn)
{
	uint64_t bytes = (uint64_t)stride * height, room = HAKIOS_VCAM_SCREEN_BYTES - HAKIOS_VCAM_BYTES;

	return bytes <= room && shown <= room - bytes && drawn <= room - bytes;
}

#ifdef KERNEL
#include <sys/cdefs.h>

__BEGIN_DECLS
void hakios_virtual_camera_init(void);          /* boot-arg camera_virtual=1 */
/*
 * The last BYTES of the memory shared with the host, mapped, and the screen in its last HAKIOS_VCAM_SCREEN_BYTES: the
 * bytes of a row, the rows, where the picture shown and the one drawn are. NULL: there is none (HakiosHostGPU.cpp)
 */
void *HakiosHostWindowEnd(uint32_t bytes, uint32_t screen[4]);
__END_DECLS
#endif

#endif /* _SYS_HAKIOS_VIRTUAL_CAMERA_H_ */
