/*
 * Frames that are pictures already (HAKIOS_CAMERA_FORMAT_NV12, the virtual camera's: camera_virtual=1), scaled and
 * converted to the buffers the capture graph gives. No picture processor, exposure, white balance or focus: a phone's
 * frames, RAW10, never come here. Part of camera_device.c, and plain C for its host test.
 */
#ifndef CAMERA_DIRECT_H
#define CAMERA_DIRECT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "../../../userland/userland/src/board/camera.h"

#define DIRECT_MOST     8192u           /* pixels each way, of a frame and of a picture */

/* whether a frame's header is one direct_render() can read within its lines */
static inline bool
direct_readable(const struct hakios_camera_frame *f)
{
	return f->format == HAKIOS_CAMERA_FORMAT_NV12 && f->width >= 16 && f->width <= DIRECT_MOST && f->width % 2 == 0 &&
	    f->height >= 16 && f->height <= DIRECT_MOST && f->height % 2 == 0 && f->stride >= f->width && f->stride <= 2 * DIRECT_MOST;
}

/* what follows a frame's header: RAW10's lines, or both planes of NV12 */
static inline uint64_t
direct_frame_bytes(const struct hakios_camera_frame *f)
{
	uint64_t lines = f->format == HAKIOS_CAMERA_FORMAT_NV12 ? (uint64_t)f->height + f->height / 2 : f->height;

	return lines * f->stride;
}

/* where the picture's pixels are in a line (or its lines in the frame): AT's step a pixel, in 65536ths of the frame's */
struct direct_axis {
	uint64_t from, step;
	uint32_t last;
};

static inline struct direct_axis
direct_axis(uint32_t source, double part, uint32_t picture)
{
	struct direct_axis a = { 0, (uint64_t)(part / picture * 65536), source - 1 };
	double from = (source - part) / 2 * 65536;

	a.from = (from > 0 ? (uint64_t)from : 0) + a.step / 2;
	return a;
}

static inline uint32_t
direct_at(const struct direct_axis *a, uint32_t i)
{
	uint64_t at = (a->from + i * a->step) >> 16;

	return at < a->last ? (uint32_t)at : a->last;
}

static inline uint8_t
direct_clamp(int v)
{
	return v < 0 ? 0 : v > 255 ? 255 : (uint8_t)v;
}

/*
 * The rows from FIRST to END (even) of a WIDTH x HEIGHT picture: the frame's middle with the picture's proportions, 1/ZOOM
 * of it each way, each pixel the frame's nearest. UV NULL: Y is BGRA; else NV12, of the full or the video range.
 */
static inline void
direct_render(const struct hakios_camera_frame *f, const uint8_t *raw, double zoom, uint8_t *y, size_t y_stride, uint8_t *uv,
    size_t uv_stride, uint32_t width, uint32_t height, uint32_t first, uint32_t end, bool video_range)
{
	const uint8_t *source_uv = raw + (size_t)f->stride * f->height;
	double wide = f->width, high = f->height;
	uint32_t column[DIRECT_MOST];
	uint8_t luma[256], chroma[256];

	if (width == 0 || height == 0 || width > DIRECT_MOST || height > DIRECT_MOST) {
		return;
	}
	zoom = zoom >= 1 && zoom <= 64 ? zoom : 1;
	if (wide * height > high * width) {
		wide = high * width / height;
	} else {
		high = wide * height / width;
	}
	struct direct_axis x = direct_axis(f->width, wide / zoom, width), rows = direct_axis(f->height, high / zoom, height);

	for (uint32_t i = 0; i < width; i++) {
		column[i] = direct_at(&x, i);
	}
	for (int i = 0; i < 256; i++) {
		luma[i] = video_range ? (uint8_t)(16 + (i * 219 + 127) / 255) : (uint8_t)i;
		chroma[i] = video_range ? (uint8_t)(16 + (i * 224 + 127) / 255) : (uint8_t)i;
	}
	bool as_it_is = !video_range && uv != NULL && width == f->width && height == f->height && zoom == 1;

	for (uint32_t r = first; r < end && r < height; r++) {
		uint32_t line = direct_at(&rows, r);
		const uint8_t *sy = raw + (size_t)line * f->stride, *sc = source_uv + (size_t)(line / 2) * f->stride;
		uint8_t *out = y + r * y_stride;

		if (uv == NULL) {
			for (uint32_t i = 0; i < width; i++) {
				int l = sy[column[i]], cb = sc[column[i] & ~1u] - 128, cr = sc[column[i] | 1u] - 128;

				out[4 * i] = direct_clamp(l + ((cb * 454) >> 8));
				out[4 * i + 1] = direct_clamp(l - ((cb * 88 + cr * 183) >> 8));
				out[4 * i + 2] = direct_clamp(l + ((cr * 359) >> 8));
				out[4 * i + 3] = 255;
			}
			continue;
		}
		if (as_it_is) {
			memcpy(out, sy, width);
		} else if (r > first && direct_at(&rows, r - 1) == line) {
			memcpy(out, out - y_stride, width);
		} else {
			for (uint32_t i = 0; i < width; i++) {
				out[i] = luma[sy[column[i]]];
			}
		}
		if (r % 2 == 0) {
			out = uv + r / 2 * uv_stride;
			for (uint32_t i = 0; i < width; i += 2) {
				out[i] = chroma[sc[column[i] & ~1u]];
				out[i + 1] = chroma[sc[column[i] | 1u]];
			}
		}
	}
}

#endif /* CAMERA_DIRECT_H */
