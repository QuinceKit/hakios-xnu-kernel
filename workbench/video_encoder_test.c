/*
 * Host tests of the video encoder iOS is given in QEMU (components/camera/src/video_encoder.c), the file itself included
 * here. What it is given of CoreFoundation, CoreMedia, CoreVideo, VideoToolbox and dyld is this file's, every object
 * counted; so are Apple's encoder, which it holds, and the computer's at the other end of the window. Darwin's headers are
 * not on a Linux host: workbench/run.sh builds this against empty ones of the same names.
 *
 *   video_encoder_test               the scenarios' names
 *   video_encoder_test SCENARIO      one scenario a process
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;
#define CHECK(cond) do { if (!(cond)) { failures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

/* ---- one kind of object for everything, counted ---- */

typedef unsigned char Boolean;
typedef long CFIndex;
typedef unsigned long CFTypeID;
typedef int32_t OSStatus;
typedef uint32_t OSType, CMVideoCodecType;
typedef const void *CFTypeRef, *CFAllocatorRef, *CFStringRef, *CFNumberRef, *CFArrayRef, *CFBooleanRef, *CFDictionaryRef;
typedef struct thing *CFMutableDictionaryRef, *CVPixelBufferRef, *CMBlockBufferRef, *CMSampleBufferRef;
typedef const struct thing *CMVideoFormatDescriptionRef;
typedef struct { int32_t width, height; } CMVideoDimensions;
typedef struct { int64_t value; int32_t timescale; uint32_t flags; int64_t epoch; } CMTime;
typedef struct { CMTime duration, presentationTimeStamp, decodeTimeStamp; } CMSampleTimingInfo;

struct thing {
	int refs;
	enum { NUMBER = 1, BOOLEAN, DICTIONARY, ARRAY, PICTURE, FORMAT, BLOCK, SAMPLE, OBJECT } is;
	double number;
	const void *keys[16], *values[16];
	bool owns;                      /* its values are retained */
	OSType pixels;
	int width, height, locks;
	uint8_t bytes[64];
	size_t size, sets;
	struct thing *block, *about;
	const struct thing *format;
	CMTime at;
	const void *table;
	void *storage;
};
static int living;

static struct thing *
make(int is)
{
	struct thing *t = calloc(1, sizeof(*t));

	t->refs = 1;
	t->is = is;
	living++;
	return t;
}

static void finalize(struct thing *);

static void
CFRelease(const void *o)
{
	struct thing *t = (struct thing *)o;

	if (--t->refs > 0) {
		return;
	}
	if (t->is == OBJECT) {
		finalize(t);
	}
	if (t->owns) {
		for (int i = 0; i < 16 && t->values[i] != NULL; i++) { CFRelease(t->values[i]); }
	}
	if (t->block != NULL) { CFRelease(t->block); }
	if (t->about != NULL) { CFRelease(t->about); }
	if (t->format != NULL) { CFRelease(t->format); }
	free(t->storage);
	free(t);
	living--;
}

static struct thing yes_ = { .refs = 1, .is = BOOLEAN }, no_ = { .refs = 1, .is = BOOLEAN };
#define kCFBooleanTrue          ((const void *)&yes_)
#define kCFBooleanFalse         ((const void *)&no_)
#define CFSTR(s)                ((const void *)(s))
#define kCFNumberDoubleType     13
#define true 1
static Boolean CFEqual(const void *a, const void *b) { return a == b || strcmp(a, b) == 0; }
static CFTypeID CFGetTypeID(const void *o) { return ((const struct thing *)o)->is; }
static CFTypeID CFNumberGetTypeID(void) { return NUMBER; }
static Boolean CFNumberGetValue(const void *n, int type, void *to) { (void)type; *(double *)to = ((const struct thing *)n)->number; return 1; }
#define kCFNumberSInt32Type     3
static CFNumberRef
CFNumberCreate(CFAllocatorRef a, int type, const void *from)
{
	struct thing *t = make(NUMBER);

	(void)a;
	CHECK(type == kCFNumberSInt32Type);
	t->number = *(const int32_t *)from;
	return t;
}
#define CFArrayCreate(a, values, n, callbacks)  array(values, n)
static CFArrayRef
array(const void **values, CFIndex n)
{
	struct thing *t = make(ARRAY);

	for (CFIndex i = 0; i < n; i++) {
		t->values[i] = values[i];
		((struct thing *)values[i])->refs++;
	}
	t->owns = true;
	t->size = (size_t)n;
	return t;
}
static CFIndex CFArrayGetCount(const void *a) { (void)a; return 1; }
static const void *CFArrayGetValueAtIndex(const void *a, CFIndex i) { (void)i; return a; }

static const void *
CFDictionaryGetValue(const void *d, const void *key)
{
	const struct thing *t = d;

	for (int i = 0; i < 16 && t->keys[i] != NULL; i++) {
		if (strcmp(t->keys[i], key) == 0) {
			return t->values[i];
		}
	}
	return NULL;
}

static void
CFDictionarySetValue(struct thing *t, const void *key, const void *value)
{
	int i = 0;

	while (t->keys[i] != NULL) {
		i++;
	}
	t->keys[i] = key;
	t->values[i] = value;
	if (t->owns) {
		((struct thing *)value)->refs++;
	}
}
#define CFDictionaryCreateMutable(a, n, kc, vc) owner()
static struct thing *
owner(void)
{
	struct thing *t = make(DICTIONARY);

	t->owns = true;
	return t;
}
#define CFMutableDictionaryRef struct thing *
#define CFDictionaryCreate(a, k, v, n, kc, vc)  ((const void *)make(DICTIONARY))
static struct thing *
CFDictionaryCreateMutableCopy(CFAllocatorRef a, CFIndex most, const void *d)
{
	struct thing *t = make(DICTIONARY);

	(void)a; (void)most;
	memcpy(t->keys, ((const struct thing *)d)->keys, sizeof(t->keys));
	memcpy(t->values, ((const struct thing *)d)->values, sizeof(t->values));
	return t;
}
static void
CFDictionaryAddValue(struct thing *t, const void *key, const void *value)
{
	if (CFDictionaryGetValue(t, key) == NULL) {
		CFDictionarySetValue(t, key, value);
	}
}

/* ---- CoreMedia, CoreVideo ---- */

#define kCMTimeInvalid ((CMTime){ 0 })
#define kCMBlockBufferAssureMemoryNowFlag 1
#define kCVPixelBufferLock_ReadOnly 1
#define kCMSampleAttachmentKey_NotSync "NotSync"
#define kCMSampleAttachmentKey_DependsOnOthers "DependsOnOthers"
#define kCVImageBufferYCbCrMatrixKey "Matrix"
#define kCVImageBufferYCbCrMatrix_ITU_R_601_4 ((const void *)&matrix_601)
static struct thing matrix_601 = { .refs = 1 };
static CFTypeRef
CVBufferCopyAttachment(CVPixelBufferRef p, CFStringRef key, void *mode)
{
	struct thing *t = (struct thing *)CFDictionaryGetValue(p, key);

	(void)mode;
	if (t != NULL) {
		t->refs++;
	}
	return t;
}
static OSType CVPixelBufferGetPixelFormatType(CVPixelBufferRef p) { return p->pixels; }
static size_t CVPixelBufferGetWidth(CVPixelBufferRef p) { return p->width; }
static size_t CVPixelBufferGetHeight(CVPixelBufferRef p) { return p->height; }
#define kCVPixelFormatType_32BGRA 'BGRA'
#define kCVPixelBufferPixelFormatTypeKey "Formats"
#define kCVPixelBufferIOSurfacePropertiesKey "Surface"
#define kCVPixelBufferWidthKey "Width"
#define kCVPixelBufferHeightKey "Height"
#define kCVPixelBufferBytesPerRowAlignmentKey "RowAlignment"
#define kCVPixelBufferPlaneAlignmentKey "PlaneAlignment"
#define kCVPixelBufferExtendedPixelsRightKey "Right"
#define kCVPixelBufferExtendedPixelsBottomKey "Bottom"
static size_t CVPixelBufferGetPlaneCount(CVPixelBufferRef p) { return p->pixels == 'BGRA' ? 0 : 2; }
static size_t CVPixelBufferGetBytesPerRow(CVPixelBufferRef p) { return (size_t)p->width * 4 + 52; }
static void *CVPixelBufferGetBaseAddress(CVPixelBufferRef p) { return p->bytes; }
static CVPixelBufferRef CVPixelBufferRetain(CVPixelBufferRef p) { p->refs++; return p; }
static void CVPixelBufferRelease(CVPixelBufferRef p) { if (p != NULL) { CFRelease(p); } }
static double number_in(const void *d, const char *key) { const struct thing *n = CFDictionaryGetValue(d, key); return n != NULL ? n->number : -1; }
/* (the format, first or later, and the size: pixels beyond the edges no picture here has) */
static Boolean
CVPixelBufferIsCompatibleWithAttributes(CVPixelBufferRef p, CFDictionaryRef d)
{
	const struct thing *formats = CFDictionaryGetValue(d, "Formats");
	bool is = false;

	for (size_t i = 0; i < formats->size; i++) {
		is |= ((const struct thing *)formats->values[i])->number == p->pixels;
	}
	return is && number_in(d, "Width") == p->width && number_in(d, "Height") == p->height && number_in(d, "Bottom") <= 0;
}
static int no_memory;
static int
CVPixelBufferCreate(const void *a, size_t w, size_t h, OSType format, CFDictionaryRef d, CVPixelBufferRef *out)
{
	(void)a;
	CHECK(number_in(d, "Width") == (double)w && number_in(d, "Height") == (double)h);
	if (no_memory) {
		return -1;
	}
	*out = make(PICTURE);
	(*out)->pixels = format;
	(*out)->width = (int)w;
	(*out)->height = (int)h;
	return 0;
}
static int CVPixelBufferLockBaseAddress(CVPixelBufferRef p, uint64_t f) { (void)f; p->locks++; return 0; }
static int CVPixelBufferUnlockBaseAddress(CVPixelBufferRef p, uint64_t f) { (void)f; p->locks--; return 0; }
static void *CVPixelBufferGetBaseAddressOfPlane(CVPixelBufferRef p, size_t n) { return p->bytes + 32 * n; }
static size_t CVPixelBufferGetBytesPerRowOfPlane(CVPixelBufferRef p, size_t n) { return p->width + n; }

static OSStatus
CMBlockBufferCreateWithMemoryBlock(const void *a, void *m, size_t n, const void *b, const void *c, size_t from, size_t size,
    uint32_t flags, CMBlockBufferRef *out)
{
	(void)a; (void)m; (void)b; (void)c; (void)from; (void)flags;
	CHECK(n == size && n <= sizeof((*out)->bytes));
	*out = make(BLOCK);
	(*out)->size = n;
	return 0;
}

static OSStatus
CMBlockBufferReplaceDataBytes(const void *from, CMBlockBufferRef b, size_t at, size_t n)
{
	memcpy(b->bytes + at, from, n);
	return 0;
}

static int h264_formats;
static OSStatus
CMVideoFormatDescriptionCreateFromHEVCParameterSets(const void *a, size_t n, const uint8_t *const *sets, const size_t *sizes,
    int length, const void *e, CMVideoFormatDescriptionRef *out)
{
	struct thing *f = make(FORMAT);

	(void)a; (void)e;
	CHECK(length == 4);
	f->sets = n;
	for (size_t i = 0; i < n; i++) {
		f->bytes[i] = sets[i][0];
		f->size += sizes[i];
	}
	*out = f;
	return 0;
}

static OSStatus
CMVideoFormatDescriptionCreateFromH264ParameterSets(const void *a, size_t n, const uint8_t *const *sets, const size_t *sizes,
    int length, CMVideoFormatDescriptionRef *out)
{
	h264_formats++;
	return CMVideoFormatDescriptionCreateFromHEVCParameterSets(a, n, sets, sizes, length, NULL, out);
}

static OSStatus
CMSampleBufferCreateReady(const void *a, CMBlockBufferRef b, CMVideoFormatDescriptionRef f, CFIndex n, CFIndex timings,
    const CMSampleTimingInfo *timing, CFIndex sizes, const size_t *size, CMSampleBufferRef *out)
{
	(void)a;
	CHECK(n == 1 && timings == 1 && sizes == 1 && *size == b->size);
	*out = make(SAMPLE);
	(*out)->block = b;
	b->refs++;
	(*out)->format = f;
	((struct thing *)f)->refs++;
	(*out)->at = timing->presentationTimeStamp;
	(*out)->about = make(DICTIONARY);
	return 0;
}
static CFArrayRef CMSampleBufferGetSampleAttachmentsArray(CMSampleBufferRef s, Boolean m) { (void)m; return s->about; }

/* ---- the computer's encoder ---- */

#define MOVIE_BGRA_ 0x100u

static int movies, sent, refuse, lose, sent_bgra, no_bgra;
static uint32_t shape_[8];
static bool forced;

static void *
rwa_movie_create(const void *shape, uint8_t *sets, size_t *size, char *why, size_t n)
{
	static const uint8_t three[] = { 0, 0, 0, 2, 0x40, 1, 0, 0, 0, 3, 0x42, 1, 2, 0, 0, 0, 1, 0x44 };

	memcpy(shape_, shape, sizeof(shape_));
	/* (an older one: the codec is none it knows) */
	if (refuse || (no_bgra && shape_[0] > 1)) {
		snprintf(why, n, "no encoder");
		return NULL;
	}
	memcpy(sets, three, sizeof(three));
	*size = sizeof(three);
	movies++;
	return &movies;
}

static int
rwa_movie_picture(void *m, unsigned w, unsigned h, const void *y, size_t yr, const void *c, size_t cr, bool *key, uint8_t *out,
    size_t *size, char *why, size_t n)
{
	CHECK(m == &movies && w == 1920 && h == 1080 && yr == 1920 && cr == 1921 && (const uint8_t *)c == (const uint8_t *)y + 32);
	CHECK(*size == 1 << 20);
	if (lose) {
		snprintf(why, n, "gone");
		return -1;
	}
	forced = *key;
	*key = *key || sent == 0;
	memset(out, 0x26, 9);
	*size = 9;
	sent++;
	return 0;
}
static int
rwa_movie_bgra(void *m, unsigned w, unsigned h, const void *pixels, size_t row, bool *key, uint8_t *out, size_t *size, char *why,
    size_t n)
{
	CHECK(m == &movies && w == 1920 && h == 1080 && row == 1920 * 4 + 52 && pixels != NULL && shape_[0] >= MOVIE_BGRA_);
	CHECK(*size == 1 << 20);
	(void)why; (void)n;
	*key = *key || sent == 0;
	memset(out, 0x26, 9);
	*size = 9;
	sent++;
	sent_bgra++;
	return 0;
}
static void rwa_movie_destroy(void *m) { CHECK(m == &movies); movies--; }

/* ---- dyld and what the file asks it for ---- */

static bool window = true;
static uint32_t _dyld_image_count(void) { return 3; }
static const char *
_dyld_get_image_name(uint32_t i)
{
	return i == 0 ? NULL : i == 1 ? "/usr/lib/other.dylib" : window ? "/hakios/lib/libhakios-gpu.dylib" : "/hakios/lib/x.dylib";
}
static void *find(void *, const char *);
#define dlopen(path, how)       ((void)(path), (void *)1)
#define dlsym                   find
#undef RTLD_DEFAULT
#define RTLD_DEFAULT            NULL

void hakios_camera_say(const char *format, ...) __attribute__((format(printf, 1, 2)));
void hakios_camera_say(const char *format, ...) { va_list a; va_start(a, format); vprintf(format, a); va_end(a); puts(""); }

#include "../components/camera/src/video_encoder.c"

/* ---- VideoToolbox, and Apple's encoder ---- */

static int emitted, emit_status, inner_frames, inner_completes, inner_sets, inner_invalid;
static struct { bool sync; int64_t at; uint8_t bytes[9]; void *frame; size_t size, sets, sets_size; } got;

static OSStatus
emitted_frame(void *session, void *frame, OSStatus rc, uint32_t flags, CMSampleBufferRef s)
{
	CHECK(session == (void *)0x5e55 && rc == 0 && flags == 0 && s != NULL);
	got.sync = CFDictionaryGetValue(s->about, "NotSync") == NULL;
	CHECK(CFDictionaryGetValue(s->about, "DependsOnOthers") == (got.sync ? kCFBooleanFalse : kCFBooleanTrue));
	got.at = s->at.value;
	got.size = s->block->size;
	memcpy(got.bytes, s->block->bytes, 9);
	got.frame = frame;
	got.sets = s->format->sets;
	got.sets_size = s->format->size;
	emitted++;
	return emit_status;
}

/* what the session was told last that its encoder takes, and how often */
static const struct thing *told_;
static int tellings, transfers;
static bool old_driver;
static OSStatus
session_told(void *session, CFDictionaryRef d)
{
	CHECK(session == (void *)0x5e55 && d != NULL);
	if (told_ != NULL) {
		CFRelease(told_);
	}
	told_ = d;
	((struct thing *)d)->refs++;
	tellings++;
	return 0;
}
static OSStatus transfer_made(CFAllocatorRef a, CFTypeRef *out) { (void)a; *out = make(NUMBER); return 0; }
static OSStatus
transferred(CFTypeRef t, CVPixelBufferRef from, CVPixelBufferRef to)
{
	CHECK(t != NULL && from->width == to->width && from->height == to->height);
	transfers++;
	return 0;
}

static OSStatus in_invalidate(CMBaseObjectRef o) { (void)o; inner_invalid++; return 0; }
static OSStatus in_copy(CMBaseObjectRef o, CFStringRef k, CFAllocatorRef a, void *v) { (void)o; (void)a; *(const void **)v = k; return 0; }
static OSStatus in_set(CMBaseObjectRef o, CFStringRef k, CFTypeRef v) { (void)o; (void)k; (void)v; inner_sets++; return -12900; }
static OSStatus
in_start(CMBaseObjectRef o, void *s, CMVideoDimensions d, CFDictionaryRef x)
{
	(void)o; (void)x;
	CHECK(s == (void *)0x5e55 && d.width == 1920 && d.height == 1080);
	return 0;
}
static OSStatus
in_encode(CMBaseObjectRef o, void *f, CVPixelBufferRef p, CMTime a, CMTime b, CFDictionaryRef x, uint32_t *fl)
{
	CHECK(p->pixels != 'BGRA');
	(void)o; (void)f; (void)a; (void)b; (void)x; (void)fl;
	inner_frames++;
	return 0;
}
static OSStatus in_complete(CMBaseObjectRef o, CMTime t) { (void)o; (void)t; inner_completes++; return 0; }
static OSStatus
in_supported(CMBaseObjectRef o, CFDictionaryRef *d)
{
	struct thing *t = make(DICTIONARY);

	(void)o;
	CFDictionarySetValue(t, "AverageBitRate", kCFBooleanTrue);
	CFDictionarySetValue(t, "RealTime", kCFBooleanTrue);
	*d = t;
	return 0;
}
static const struct base_class in_base = { 1, 8, NULL, in_invalidate, NULL, NULL, in_copy, in_set, NULL, NULL, NULL };
static struct encoder_class in_derived = { 3, in_start, in_encode, in_complete, in_supported, { NULL }, NULL, { NULL } };
static const struct vtable in_table = { NULL, &in_base, &in_derived };

static OSStatus
object(CFAllocatorRef a, const struct vtable *table, const void *id, CMBaseObjectRef *out)
{
	struct thing *t = make(OBJECT);

	(void)a; (void)id;
	t->table = table;
	t->storage = malloc(table->base->storage_size);
	memset(t->storage, 0xa5, table->base->storage_size);
	*out = (CMBaseObjectRef)t;
	return 0;
}
static CMVideoCodecType kind = 'hvc1';
static OSStatus in_create(CMVideoCodecType c, CFAllocatorRef a, CMBaseObjectRef *o) { CHECK(c == kind); return object(a, &in_table, NULL, o); }
static void *storage(CMBaseObjectRef o) { return ((struct thing *)o)->storage; }
static const struct vtable *table_of(CMBaseObjectRef o) { return ((struct thing *)o)->table; }
static const void *class_id(void) { return NULL; }

static void
finalize(struct thing *t)
{
	const struct vtable *v = t->table;

	if (v->base->finalize != NULL) {
		v->base->finalize((CMBaseObjectRef)t);
	}
}

static void *
find(void *library, const char *name)
{
	static const struct { const char *name; void *is; } all[] = {
		{ "CMDerivedObjectCreate", (void *)object }, { "CMBaseObjectGetDerivedStorage", (void *)storage },
		{ "CMBaseObjectGetVTable", (void *)table_of }, { "VTVideoEncoderGetClassID", (void *)class_id },
		{ "VTEncoderSessionEmitEncodedFrame", (void *)emitted_frame }, { "rwa_movie_create", (void *)rwa_movie_create },
		{ "rwa_movie_picture", (void *)rwa_movie_picture }, { "rwa_movie_destroy", (void *)rwa_movie_destroy },
		{ "rwa_movie_bgra", (void *)rwa_movie_bgra }, { "VTEncoderSessionSetPixelBufferAttributes", (void *)session_told },
		{ "VTPixelTransferSessionCreate", (void *)transfer_made }, { "VTPixelTransferSessionTransferImage", (void *)transferred },
	};

	(void)library;
	if (old_driver && strcmp(name, "rwa_movie_bgra") == 0) {
		return NULL;
	}
	for (size_t i = 0; i < sizeof(all) / sizeof(all[0]); i++) {
		if (strcmp(all[i].name, name) == 0) {
			return all[i].is;
		}
	}
	return NULL;
}

/* ---- the scenarios ---- */

static CMBaseObjectRef o;
static const struct vtable *v;
static struct thing *picture;

static void
begin(void)
{
	create_fn create = (create_fn)hakios_video_encoder(kind, (void *)in_create);

	CHECK(create(kind, NULL, &o) == 0 && o != NULL);
	v = table_of(o);
	CHECK(v->derived->start_session(o, (void *)0x5e55, (CMVideoDimensions){ 1920, 1080 }, NULL) == 0);
	picture = make(PICTURE);
	picture->pixels = '420f';
	picture->width = 1920;
	picture->height = 1080;
}

static void
set(const char *key, double n)
{
	struct thing *number = make(NUMBER);

	number->number = n;
	/* (Apple's answer is what is given back, but for what iOS recommends) */
	CHECK(v->base->set_property(o, key, number) == (strcmp(key, "ExpectedFrameRate") == 0 ||
	    strcmp(key, "MaxKeyFrameIntervalDuration") == 0 || strcmp(key, "Priority") == 0 ? 0 : -12900));
	CFRelease(number);
}

static OSStatus
encode(int64_t at, const void *options)
{
	uint32_t flags = 0;

	return v->derived->encode_frame(o, (void *)(at + 1), picture, (CMTime){ at, 600, 1, 0 }, (CMTime){ 20, 600, 1, 0 }, options, &flags);
}

static void
end(void)
{
	CHECK(picture->locks == 0);
	CFRelease(picture);
	CHECK(v->base->invalidate(o) == 0 && inner_invalid == 1);
	CFRelease(o);
	CHECK(movies == 0);
	if (told_ != NULL) {
		CFRelease(told_);
	}
	CHECK(living == 0);
}

static void
video(void)
{
	struct thing *options;
	const void *copied = NULL, *supported = NULL;

	begin();
	set("ExpectedFrameRate", 30);
	set("AverageBitRate", 8e6);
	CFDictionarySetValue(picture, "Matrix", kCVImageBufferYCbCrMatrix_ITU_R_601_4);
	set("MaxKeyFrameInterval", 90);
	set("MaxKeyFrameIntervalDuration", 1);
	CHECK(inner_sets == 4);
	CHECK(encode(0, NULL) == 0 && emitted == 1 && got.sync && got.at == 0 && got.frame == (void *)1);
	CHECK(got.size == 9 && got.bytes[0] == 0x26 && got.sets == 3 && got.sets_size == 6);
	CHECK(shape_[0] == 0 && shape_[1] == 1920 && shape_[2] == 1080 && shape_[3] == 30 && shape_[4] == 8000000);
	CHECK(shape_[5] == 30 && shape_[6] == 0 && matrix_601.refs == 1);
	CHECK(encode(20, NULL) == 0 && emitted == 2 && !got.sync && got.at == 20 && !forced);
	options = make(DICTIONARY);
	CFDictionarySetValue(options, "ForceKeyFrame", kCFBooleanTrue);
	CHECK(encode(40, options) == 0 && emitted == 3 && got.sync && forced);
	CFRelease(options);
	CHECK(v->derived->complete_frames(o, kCMTimeInvalid) == 0);
	CHECK(inner_frames == 0 && inner_completes == 0);
	CHECK(v->base->copy_property(o, "Key", NULL, &copied) == 0 && strcmp(copied, "Key") == 0);
	CHECK(v->derived->copy_supported(o, &supported) == 0 && CFDictionaryGetValue(supported, "AverageBitRate") == kCFBooleanTrue &&
	    CFDictionaryGetValue(supported, "RealTime") == kCFBooleanTrue && CFDictionaryGetValue(supported, "Priority") != NULL &&
	    CFDictionaryGetValue(supported, "Quality") == NULL);
	CFRelease(supported);
	set("Priority", 80);
	/* one that is lost is said, and the next goes on */
	lose = 1;
	CHECK(encode(60, NULL) == ERR_MALFUNCTION && emitted == 3);
	lose = 0;
	CHECK(encode(80, NULL) == 0 && emitted == 4);
	emit_status = -5;
	CHECK(encode(100, NULL) == -5);
	end();
}

static void
apples_own(void)
{
	CHECK(encode(0, NULL) == 0 && encode(20, NULL) == 0);
	CHECK(inner_frames == 2 && emitted == 0 && sent == 0);
	CHECK(v->derived->complete_frames(o, kCMTimeInvalid) == 0 && inner_completes == 1);
	end();
}

static void photograph(void) { begin(); apples_own(); }
static void
still(void)
{
	begin();
	v->base->set_property(o, "AllowTemporalCompression", kCFBooleanFalse);
	set("Quality", 0.85);
	/* (each for itself, with a quantizer instead of a rate) */
	CHECK(encode(0, NULL) == 0 && encode(20, NULL) == 0 && emitted == 2 && got.sync && inner_frames == 0);
	CHECK(shape_[5] == 1 && shape_[7] == 23);
	end();
}
static void each_alone(void) { begin(); set("ExpectedFrameRate", 30); v->base->set_property(o, "AllowTemporalCompression", kCFBooleanFalse); apples_own(); }
static void ten_bits(void) { begin(); set("ExpectedFrameRate", 30); picture->pixels = 'x420'; apples_own(); }
static void other_size(void) { begin(); set("ExpectedFrameRate", 30); picture->width = 1280; apples_own(); }
static void no_window(void) { window = false; begin(); set("ExpectedFrameRate", 30); apples_own(); }
static void refused(void) { refuse = 1; begin(); set("ExpectedFrameRate", 30); apples_own(); }

static void
nothing_said(void)
{
	begin();
	set("ExpectedFrameRate", 1000);
	picture->pixels = '420v';
	CHECK(encode(0, NULL) == 0 && emitted == 1);
	CHECK(shape_[3] == 240 && shape_[4] == 49766400 && shape_[5] == 240 && shape_[6] == (MOVIE_709 | MOVIE_VIDEO_RANGE));
	end();
}

/* H.264 is a video whether its rate was said or not, and its description is H.264's */
static void
h264(void)
{
	kind = 'avc1';
	begin();
	CHECK(encode(0, NULL) == 0 && encode(20, NULL) == 0 && emitted == 2 && !got.sync && inner_frames == 0);
	CHECK(shape_[0] == MOVIE_H264 && shape_[3] == 30 && shape_[5] == 30 && h264_formats == 1);
	end();
}

static void
h264_each_alone(void)
{
	kind = 'avc1';
	begin();
	v->base->set_property(o, "AllowTemporalCompression", kCFBooleanFalse);
	set("Quality", 0.85);
	CHECK(encode(0, NULL) == 0 && emitted == 1 && shape_[0] == MOVIE_H264 && shape_[5] == 1 && shape_[7] == 0);
	end();
}

/* ---- BGRA: h264 as VideoToolbox has it, prepared after the properties and before the first picture ---- */

static double
format_told(size_t i)
{
	const struct thing *f = CFDictionaryGetValue(told_, "Formats");

	return i < f->size ? ((const struct thing *)f->values[i])->number : 0;
}

static void
prepared(void)
{
	/* (VideoToolbox looks for it 0x38 bytes into the class, and at 0xa8 for one that takes several layers) */
	CHECK((const char *)&v->derived->prepare - (const char *)v->derived == 0x38);
	CHECK(sizeof(*v->derived) == 0xb0 && v->derived->more[13] == NULL);
	CHECK(v->derived->prepare(o) == 0);
}

static void
told_bgra(void)
{
	CHECK(tellings == 1 && format_told(0) == '420v' && format_told(1) == '420f' && format_told(2) == 'BGRA');
	CHECK(number_in(told_, "Width") == 1920 && number_in(told_, "Height") == 1080 && number_in(told_, "Bottom") == -1);
	CHECK(CFDictionaryGetValue(told_, "Surface") != NULL);
}

static void
bgra(void)
{
	kind = 'avc1';
	begin();
	prepared();
	told_bgra();
	picture->pixels = 'BGRA';
	CHECK(encode(0, NULL) == 0 && encode(20, NULL) == 0 && emitted == 2 && sent_bgra == 2 && transfers == 0 && inner_frames == 0);
	/* (marked as the planes VideoToolbox would have made: video range, and 709 where nothing is said) */
	CHECK(shape_[0] == (MOVIE_H264 | MOVIE_BGRA) && shape_[6] == (MOVIE_709 | MOVIE_VIDEO_RANGE));
	/* a picture in planes goes on as before, one of another size does not */
	picture->pixels = '420v';
	CHECK(encode(40, NULL) == 0 && sent == 3 && sent_bgra == 2);
	picture->pixels = 'BGRA';
	picture->height = 1078;
	CHECK(encode(60, NULL) == ERR_MALFUNCTION && sent == 3);
	CHECK(tellings == 1);
	end();
}

static void
bgra_601(void)
{
	kind = 'avc1';
	begin();
	prepared();
	picture->pixels = 'BGRA';
	CFDictionarySetValue(picture, "Matrix", kCVImageBufferYCbCrMatrix_ITU_R_601_4);
	CHECK(encode(0, NULL) == 0 && sent_bgra == 1 && shape_[6] == MOVIE_VIDEO_RANGE);
	end();
}

/* what Apple's own takes is said again, and pictures already on their way are turned here */
static void
told_apples(void)
{
	CHECK(tellings == 2 && format_told(0) == '420v' && format_told(1) == '420f' && format_told(2) == 0);
	CHECK(number_in(told_, "Bottom") == 8 && number_in(told_, "Right") == 0 && number_in(told_, "PlaneAlignment") == 64);
}

static void
bgra_old_computer(void)
{
	kind = 'avc1';
	no_bgra = 1;
	begin();
	prepared();
	picture->pixels = 'BGRA';
	CHECK(encode(0, NULL) == 0 && encode(20, NULL) == 0 && emitted == 2 && sent == 2 && sent_bgra == 0 && inner_frames == 0);
	CHECK(transfers == 3 && shape_[0] == MOVIE_H264 && shape_[6] == (MOVIE_709 | MOVIE_VIDEO_RANGE));
	told_apples();
	no_memory = 1;
	CHECK(encode(40, NULL) == ERR_MALFUNCTION && sent == 2);
	end();
}

static void
bgra_no_computer(void)
{
	kind = 'avc1';
	refuse = 1;
	begin();
	prepared();
	picture->pixels = 'BGRA';
	/* (Apple's is given planes: in_encode) */
	CHECK(encode(0, NULL) == 0 && encode(20, NULL) == 0 && inner_frames == 2 && sent == 0 && transfers == 3);
	told_apples();
	end();
}

static void
bgra_old_driver(void)
{
	kind = 'avc1';
	old_driver = true;
	begin();
	prepared();
	CHECK(tellings == 0 && encode(0, NULL) == 0 && sent == 1 && shape_[0] == MOVIE_H264);
	end();
}

static void
bgra_no_window(void)
{
	kind = 'avc1';
	window = false;
	begin();
	prepared();
	CHECK(tellings == 0);
	apples_own();
}

/* HEVC: only a video, and only of the profile with 8 bits */
static void
bgra_hevc(void)
{
	begin();
	prepared();
	v->base->set_property(o, "ProfileLevel", "HEVC_Main_AutoLevel");
	prepared();
	set("ExpectedFrameRate", 30);
	v->base->set_property(o, "ProfileLevel", "HEVC_Main10_AutoLevel");
	prepared();
	v->base->set_property(o, "ProfileLevel", "HEVC_Main_AutoLevel");
	v->base->set_property(o, "AllowTemporalCompression", kCFBooleanFalse);
	prepared();
	CHECK(tellings == 0);
	v->base->set_property(o, "AllowTemporalCompression", kCFBooleanTrue);
	prepared();
	CHECK(tellings == 1 && format_told(0) == '420f' && format_told(1) == '420v' && format_told(2) == 'BGRA');
	picture->pixels = 'BGRA';
	CHECK(encode(0, NULL) == 0 && sent_bgra == 1 && shape_[0] == MOVIE_BGRA && shape_[6] == MOVIE_709);
	end();
}

static void
another_ios(void)
{
	create_fn create = (create_fn)hakios_video_encoder(kind, (void *)in_create);

	in_derived.copy_supported = NULL;
	CHECK(create('hvc1', NULL, &o) == 0 && table_of(o) == &in_table);
	CFRelease(o);
	CHECK(living == 0);
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } all[] = {
		{ "video", video }, { "photograph", photograph }, { "still", still }, { "each_alone", each_alone }, { "ten_bits", ten_bits },
		{ "other_size", other_size }, { "no_window", no_window }, { "refused", refused }, { "nothing_said", nothing_said },
		{ "h264", h264 }, { "h264_each_alone", h264_each_alone }, { "another_ios", another_ios },
		{ "bgra", bgra }, { "bgra_601", bgra_601 }, { "bgra_old_computer", bgra_old_computer }, { "bgra_no_computer", bgra_no_computer },
		{ "bgra_old_driver", bgra_old_driver }, { "bgra_no_window", bgra_no_window }, { "bgra_hevc", bgra_hevc },
	};

	for (size_t i = 0; i < sizeof(all) / sizeof(all[0]); i++) {
		if (argc < 2) {
			puts(all[i].name);
		} else if (strcmp(argv[1], all[i].name) == 0) {
			all[i].run();
			printf("%s: %d failed\n", argv[1], failures);
			return failures != 0;
		}
	}
	return argc < 2 ? 0 : 2;
}
