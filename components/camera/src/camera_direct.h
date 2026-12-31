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
 * Sixteen bytes at once. An emulated processor pays for each access to memory and hardly for what is done between two: a
 * picture taken byte by byte cost several times as much.
 */
typedef uint8_t direct_bytes __attribute__((vector_size(16)));

static inline direct_bytes
direct_load(const void *from)
{
	direct_bytes v;

	memcpy(&v, from, sizeof(v));
	return v;
}

/* V + MORE - LESS in each byte, held at 255 and at 0: right where one of the two is 0 */
static inline direct_bytes
direct_shift(direct_bytes v, direct_bytes more, direct_bytes less)
{
	direct_bytes sum = v + more;

	sum |= (direct_bytes)(sum < v);
	return (sum - less) & (direct_bytes)(sum >= less);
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
	uint8_t more[DIRECT_MOST + 2], less[DIRECT_MOST + 2];   /* the same for each pixel, what is added and what is taken */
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
	/* (one pixel of the frame for each of the picture's, side by side, from an even one on) */
	const bool in_a_row = x.step == 65536 && column[0] % 2 == 0 && column[width - 1] == column[0] + width - 1;
	const bool as_it_is = !video_range && !to_709 && in_a_row;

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

				int l = (-7746 * cb - 13939 * cr + 32768) >> 16;

				lighter[i / 2] = (int16_t)l;
				more[i] = more[i + 1] = (uint8_t)(l > 0 ? l : 0);
				less[i] = less[i + 1] = (uint8_t)(l < 0 ? -l : 0);
			}
		}
		if (as_it_is) {
			memcpy(out, sy + column[0], width);
		} else if (r > first && direct_at(&rows, r - 1) == line) {
			memcpy(out, out - y_stride, width);
		} else if (to_709) {
			uint32_t i = 0;

			for (; in_a_row && !video_range && i + 16 <= width; i += 16) {
				direct_bytes v = direct_shift(direct_load(sy + column[0] + i), direct_load(more + i), direct_load(less + i));

				memcpy(out + i, &v, sizeof(v));
			}
			for (; i < width; i++) {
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
			if (as_it_is && width % 2 == 0) {
				memcpy(out, sc + column[0], width);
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
 * A part of a picture scaled, turned and converted in one step, each pixel the source's nearest: what iOS does for the
 * pictures an app gets (AVCaptureVideoDataOutput), pass by pass over whole pictures, which takes an emulated processor
 * a large part of a second.
 */
struct direct_turn {
	uint32_t left, top, width, height;      /* the part of the source: even */
	int degrees;                            /* clockwise: 0, 90, 180 or 270 */
	bool flip_x, flip_y;                    /* mirrored after the turn */
	bool video_range;                       /* the source's luma is 16 to 235 */
	bool is_709;                            /* the source has ITU-R 709's weights, not 601's */
};

/*
 * SOURCE as T says in all of a WIDTH x HEIGHT picture. UV NULL: Y is BGRA; else NV12 with the source's own values. False,
 * and nothing written: the sizes, the part or the turn are none this can do.
 */
static inline bool
direct_turned(const struct direct_picture *f, const struct direct_turn *t, uint8_t *y, size_t y_stride, uint8_t *uv,
    size_t uv_stride, uint32_t width, uint32_t height)
{
	/* in 256ths: Cr to red, Cb to green, Cr to green, Cb to blue; of the full range and of the video range */
	static const int weights[2][2][4] = {
		{ { 359, 88, 183, 454 }, { 409, 100, 208, 516 } }, { { 403, 48, 120, 475 }, { 459, 55, 136, 541 } }
	};
	const int *w = weights[t->is_709][t->video_range];
	bool side = t->degrees == 90 || t->degrees == 270;
	/* where a pixel is in the source: what its column adds and what its row adds, for the luma and for the colours */
	uint32_t across[DIRECT_MOST], across_uv[DIRECT_MOST / 2 + 1];
	int16_t red[DIRECT_MOST / 2 + 1], green[DIRECT_MOST / 2 + 1], blue[DIRECT_MOST / 2 + 1];
	/* the same as bytes, each pair of pixels' blue, green, red and alpha twice: what is added and what is taken */
	uint64_t more[DIRECT_MOST / 2 + 1], less[DIRECT_MOST / 2 + 1];
	int light[256];

	if ((!side && t->degrees != 0 && t->degrees != 180) || width == 0 || height == 0 || width > DIRECT_MOST ||
	    height > DIRECT_MOST || t->width < 2 || t->height < 2 || f->width > DIRECT_MOST || f->height > DIRECT_MOST ||
	    t->left > f->width || t->width > f->width - t->left || t->top > f->height || t->height > f->height - t->top ||
	    f->y_stride > 4 * DIRECT_MOST || f->uv_stride > 4 * DIRECT_MOST) {
		return false;
	}
	/* a turn is a mirrored walk along one or both of the source's sides; so is a flip */
	bool back_x = (t->degrees == 90 || t->degrees == 180) != t->flip_x;
	bool back_y = (t->degrees == 180 || t->degrees == 270) != t->flip_y;
	uint32_t along_x = side ? t->height : t->width, along_y = side ? t->width : t->height;
	struct direct_axis columns = direct_axis(along_x, along_x, width), rows = direct_axis(along_y, along_y, height);

	for (uint32_t i = 0; i < width; i++) {
		uint32_t at = direct_at(&columns, back_x ? width - 1 - i : i);

		across[i] = side ? (uint32_t)((t->top + at) * f->y_stride) : t->left + at;
		if (i % 2 == 0) {
			across_uv[i / 2] = side ? (uint32_t)((t->top + at) / 2 * f->uv_stride) : (t->left + at) & ~1u;
		}
	}
	for (int i = 0; i < 256; i++) {
		light[i] = t->video_range ? ((i - 16) * 298 + 128) >> 8 : i;
	}
	for (uint32_t r = 0; r < height; r++) {
		uint32_t at = direct_at(&rows, back_y ? height - 1 - r : r);
		const uint8_t *sy = f->y + (side ? t->left + at : (t->top + at) * f->y_stride);
		const uint8_t *sc = f->uv + (side ? (t->left + at) & ~1u : (t->top + at) / 2 * f->uv_stride);
		uint8_t *out = y + r * y_stride;

		if (uv != NULL) {
			for (uint32_t i = 0; i < width; i++) {
				out[i] = sy[across[i]];
			}
			if (r % 2 == 0) {
				out = uv + r / 2 * uv_stride;
				for (uint32_t i = 0; i < (width + 1) / 2; i++) {
					out[2 * i] = sc[across_uv[i]];
					out[2 * i + 1] = sc[across_uv[i] + 1];
				}
			}
			continue;
		}
		if (r % 2 == 0) {
			for (uint32_t i = 0; i < (width + 1) / 2; i++) {
				int cb = sc[across_uv[i]] - 128, cr = sc[across_uv[i] + 1] - 128;

				red[i] = (int16_t)((cr * w[0]) >> 8);
				green[i] = (int16_t)(-((cb * w[1] + cr * w[2]) >> 8));
				blue[i] = (int16_t)((cb * w[3]) >> 8);
				if (!t->video_range) {
					uint32_t up = 255u << 24, down = 0;

					up |= (uint32_t)(blue[i] > 0 ? blue[i] : 0) | (uint32_t)(green[i] > 0 ? green[i] : 0) << 8 |
					    (uint32_t)(red[i] > 0 ? red[i] : 0) << 16;
					down |= (uint32_t)(blue[i] < 0 ? -blue[i] : 0) | (uint32_t)(green[i] < 0 ? -green[i] : 0) << 8 |
					    (uint32_t)(red[i] < 0 ? -red[i] : 0) << 16;
					more[i] = up * 0x100000001ull;
					less[i] = down * 0x100000001ull;
				}
			}
		}
		uint32_t i = 0;

		for (; !t->video_range && i + 4 <= width; i += 4) {
			uint32_t four[4] = { sy[across[i]] * 0x01010101u, sy[across[i + 1]] * 0x01010101u, sy[across[i + 2]] * 0x01010101u,
				sy[across[i + 3]] * 0x01010101u };
			direct_bytes v = direct_shift(direct_load(four), direct_load(more + i / 2), direct_load(less + i / 2));

			memcpy(out + 4 * i, &v, sizeof(v));
		}
		for (; i < width; i++) {
			int l = light[sy[across[i]]];

			out[4 * i] = direct_clamp(l + blue[i / 2]);
			out[4 * i + 1] = direct_clamp(l + green[i / 2]);
			out[4 * i + 2] = direct_clamp(l + red[i / 2]);
			out[4 * i + 3] = 255;
		}
	}
	return true;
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
