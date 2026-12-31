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

/* a picture in memory, NV12 of the full range */
struct direct_picture {
	const uint8_t *y, *uv;
	size_t y_stride, uv_stride;
	uint32_t width, height;
};

/*
 * The rows from FIRST to END (even) of a WIDTH x HEIGHT picture: the source's middle with the picture's proportions, 1/ZOOM
 * of it each way, each pixel the source's nearest. UV NULL: Y is BGRA; else NV12, of the full or the video range.
 *
 * The source has ITU-R 601's weights. TO_709: NV12 comes out with ITU-R 709's, as an iPhone's video has them, by the two
 * matrices multiplied: with the colour differences around 0,
 *      Y' = Y - 0.118188 Cb - 0.212685 Cr,  Cb' = 1.018639 Cb + 0.114618 Cr,  Cr' = 0.075049 Cb + 1.025327 Cr
 */
static inline void
direct_scale(const struct direct_picture *f, double zoom, uint8_t *y, size_t y_stride, uint8_t *uv, size_t uv_stride,
    uint32_t width, uint32_t height, uint32_t first, uint32_t end, bool video_range, bool to_709)
{
	double wide = f->width, high = f->height;
	uint32_t column[DIRECT_MOST];
	int16_t lighter[DIRECT_MOST / 2 + 1];   /* TO_709: what each pair of pixels' Y gets */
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
	bool as_it_is = !video_range && !to_709 && uv != NULL && width == f->width && height == f->height && zoom == 1;

	for (uint32_t r = first; r < end && r < height; r++) {
		uint32_t line = direct_at(&rows, r);
		const uint8_t *sy = f->y + line * f->y_stride, *sc = f->uv + line / 2 * f->uv_stride;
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
		if (to_709 && (r == first || direct_at(&rows, r - 1) / 2 != line / 2)) {
			for (uint32_t i = 0; i < width; i += 2) {
				int cb = sc[column[i] & ~1u] - 128, cr = sc[column[i] | 1u] - 128;

				lighter[i / 2] = (int16_t)((-7746 * cb - 13939 * cr + 32768) >> 16);
			}
		}
		if (as_it_is) {
			memcpy(out, sy, width);
		} else if (r > first && direct_at(&rows, r - 1) == line) {
			memcpy(out, out - y_stride, width);
		} else if (to_709) {
			for (uint32_t i = 0; i < width; i++) {
				out[i] = luma[direct_clamp(sy[column[i]] + lighter[i / 2])];
			}
		} else if (!video_range) {
			for (uint32_t i = 0; i < width; i++) {
				out[i] = sy[column[i]];
			}
		} else {
			for (uint32_t i = 0; i < width; i++) {
				out[i] = luma[sy[column[i]]];
			}
		}
		if (r % 2 == 0) {
			out = uv + r / 2 * uv_stride;
			if (r >= first + 2 && direct_at(&rows, r - 2) / 2 == line / 2) {
				memcpy(out, out - uv_stride, (width + 1) & ~1u);
				continue;
			}
			for (uint32_t i = 0; to_709 && i < width; i += 2) {
				int cb = sc[column[i] & ~1u] - 128, cr = sc[column[i] | 1u] - 128;

				out[i] = chroma[direct_clamp(128 + ((66758 * cb + 7512 * cr + 32768) >> 16))];
				out[i + 1] = chroma[direct_clamp(128 + ((4918 * cb + 67196 * cr + 32768) >> 16))];
			}
			for (uint32_t i = 0; !to_709 && i < width; i += 2) {
				out[i] = chroma[sc[column[i] & ~1u]];
				out[i + 1] = chroma[sc[column[i] | 1u]];
			}
		}
	}
}

/* direct_scale() of a frame of the kernel's */
static inline void
direct_render(const struct hakios_camera_frame *f, const uint8_t *raw, double zoom, uint8_t *y, size_t y_stride, uint8_t *uv,
    size_t uv_stride, uint32_t width, uint32_t height, uint32_t first, uint32_t end, bool video_range, bool to_709)
{
	struct direct_picture p = { raw, raw + (size_t)f->stride * f->height, f->stride, f->stride, f->width, f->height };

	direct_scale(&p, zoom, y, y_stride, uv, uv_stride, width, height, first, end, video_range, to_709);
}

/*
 * Where the preview's picture goes. iOS's preview is as large as the screen, OUT_WIDTH x OUT_HEIGHT and upright, and the
 * camera's picture, SOURCE_WIDTH x SOURCE_HEIGHT and on its side, is to fill its width with its middle at CENTRE of the
 * screen's height (0 to 1, as a buffer lies that is turned by 90; seen on both cameras). What is above and below it is not the picture's. The buffer made for that lies on its side as the
 * picture does and is turned afterwards by DEGREES, 90 or 270: CANVAS_WIDTH x CANVAS_HEIGHT, the picture's columns from
 * LEFT, PICTURE_WIDTH of them. All are even. False: the sizes or the turn are none this can do.
 */
struct direct_place {
	uint32_t canvas_width, canvas_height, left, picture_width;
};

static inline bool
direct_place(uint32_t source_width, uint32_t source_height, uint32_t out_width, uint32_t out_height, double centre, int degrees,
    struct direct_place *p)
{
	if (source_width < 16 || source_height < 16 || source_width > DIRECT_MOST || source_height > DIRECT_MOST || out_width < 16 ||
	    out_height < 16 || out_width > DIRECT_MOST || out_height > DIRECT_MOST || (degrees != 90 && degrees != 270)) {
		return false;
	}
	centre = centre > 0 && centre < 1 ? centre : 0.5;
	if (degrees == 270) {
		centre = 1 - centre;
	}
	p->canvas_width = out_height & ~1u;
	p->canvas_height = out_width & ~1u;
	uint64_t wide = (uint64_t)p->canvas_height * source_width / source_height;

	/* (a picture longer than the screen: its middle, as direct_scale() takes it) */
	p->picture_width = (uint32_t)(wide < p->canvas_width ? wide : p->canvas_width) & ~1u;
	double left = centre * p->canvas_width - p->picture_width / 2.0;
	uint32_t most = p->canvas_width - p->picture_width;

	p->left = (left <= 0 ? 0 : left >= most ? most : (uint32_t)left) & ~1u;
	return p->picture_width >= 16;
}

#endif /* CAMERA_DIRECT_H */
