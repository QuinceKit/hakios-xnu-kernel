/*
 * The encoder of recorded video in QEMU: HEVC and H.264 made on the computer that runs the virtual device, by the program that
 * draws for it (QuinceKit's metal-cpu, remote/movie.h). Part of libhakios-capture.dylib, in cameracaptured.
 *
 * An iPhone's encoder is a chip. The only other one iOS has is Apple's in software (VCPHEVC, see register_hevc_encoder
 * in inject_capture.c), and on an emulated processor that took seconds for a picture of 1920 x 1080: a recording was
 * still being written minutes after it was stopped, and no video came of it.
 *
 * VideoToolbox knows an encoder as a CoreMedia "derived object" (as camera_device.c's are): the base class's functions
 * for its properties, and its own to start, to take a picture and to finish. This one has Apple's inside. That one is
 * started and asked about every property, so that whoever sets one is answered as before; only the pictures of a video go
 * to the computer, and those of a photograph (HEIC is HEVC as well: 48 pictures of 512 x 512 for 12 megapixels, each for
 * itself and with a quality instead of a rate). The rest stays with Apple's: pictures with more than 8 bits, and everything
 * where there is no window to a computer or no encoder at its other end -- a phone, too.
 *
 * Applications often write BGRA (Flutter's camera does). VideoToolbox turns such a picture into planes before an encoder that
 * has not said it takes BGRA, and emulated that was most of the work of recording. So the session is told that this one
 * does, once it is known that the computer is to encode (encoder_prepare()), and the computer turns the pictures.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern Boolean CVPixelBufferIsCompatibleWithAttributes(CVPixelBufferRef, CFDictionaryRef);     /* (CoreVideo's, in no header) */

void hakios_camera_say(const char *format, ...) __attribute__((format(printf, 1, 2)));
#define say hakios_camera_say

typedef struct OpaqueCMBaseObject *CMBaseObjectRef;

struct base_class {
	uint64_t        version;
	uint64_t        storage_size;
	Boolean         (*equal)(CMBaseObjectRef, CMBaseObjectRef);
	OSStatus        (*invalidate)(CMBaseObjectRef);
	void            (*finalize)(CMBaseObjectRef);
	CFStringRef     (*copy_debug_description)(CMBaseObjectRef);
	OSStatus        (*copy_property)(CMBaseObjectRef, CFStringRef, CFAllocatorRef, void *);
	OSStatus        (*set_property)(CMBaseObjectRef, CFStringRef, CFTypeRef);
	OSStatus        (*notification_barrier)(CMBaseObjectRef);
	const void *    protocols;
	const void *    reserved;
};
/* VideoToolbox's, as far as Apple's encoder has it (iOS 26.6.2); what is NULL there is not listed, and is NULL here */
struct encoder_class {
	uint64_t        version;                /* 3 */
	OSStatus        (*start_session)(CMBaseObjectRef, void *session, CMVideoDimensions, CFDictionaryRef);
	OSStatus        (*encode_frame)(CMBaseObjectRef, void *frame, CVPixelBufferRef, CMTime, CMTime, CFDictionaryRef, uint32_t *);
	OSStatus        (*complete_frames)(CMBaseObjectRef, CMTime);
	OSStatus        (*copy_supported)(CMBaseObjectRef, CFDictionaryRef *);
	void *          others[2];
	OSStatus        (*prepare)(CMBaseObjectRef);    /* once, when the properties are set and before the first picture */
	void *          more[14];               /* (up to the one for pictures of several layers) */
};
struct vtable {
	const void *    reserved;
	const struct base_class *base;
	const struct encoder_class *derived;
};

#define ERR_MALFUNCTION         (-12911)        /* kVTVideoEncoderMalfunctionErr */

typedef OSStatus (*create_fn)(CMVideoCodecType, CFAllocatorRef, CMBaseObjectRef *);
static create_fn apples_hevc, apples_h264;
static OSStatus (*derived_create)(CFAllocatorRef, const struct vtable *, const void *, CMBaseObjectRef *);
static void *(*derived_storage)(CMBaseObjectRef);
static const struct vtable *(*vtable_of)(CMBaseObjectRef);
static const void *(*encoder_class_id)(void);
static OSStatus (*emit)(void *session, void *frame, OSStatus, uint32_t flags, CMSampleBufferRef);
/* (these three only for BGRA: without them it is as if the computer took none) */
static OSStatus (*session_takes)(void *session, CFDictionaryRef);
static OSStatus (*transfer_create)(CFAllocatorRef, CFTypeRef *);
static OSStatus (*transfer_image)(CFTypeRef, CVPixelBufferRef, CVPixelBufferRef);

/* metal-cpu, remote/protocol.h (struct rwr_movie) and remote/client.c */
struct movie_shape {
	uint32_t        codec, width, height, rate, bits, key_every, flags, quantizer;
};
#define MOVIE_HEVC              0u
#define MOVIE_H264              1u
#define MOVIE_BGRA              0x100u          /* with the codec: such pictures too. A computer that does not know it refuses */
#define MOVIE_VIDEO_RANGE       2u
#define MOVIE_709               4u
#define MOVIE_BYTES             (1u << 20)      /* what a picture may become */
static void *(*movie_create)(const void *, uint8_t *, size_t *, char *, size_t);
static int (*movie_picture)(void *, unsigned, unsigned, const void *, size_t, const void *, size_t, bool *, uint8_t *, size_t *,
    char *, size_t);
static int (*movie_bgra)(void *, unsigned, unsigned, const void *, size_t, bool *, uint8_t *, size_t *, char *, size_t);
static void (*movie_destroy)(void *);

struct encoder {
	CMBaseObjectRef inner;                  /* Apple's */
	const struct vtable *inner_table;
	void *          session;
	CMVideoDimensions size;
	bool            h264;
	enum { UNDECIDED, COMPUTER, APPLE } by;
	void *          movie;
	CMVideoFormatDescriptionRef format;
	double          rate, bits, key_every, key_seconds, quality;    /* 0: not said */
	bool            alone;                  /* each picture for itself */
	pthread_mutex_t lock;                   /* pictures one after another */
	uint8_t *       bytes;
	unsigned        pictures;
	bool            still;                  /* a photograph's */
	bool            main_profile;           /* HEVC's with 8 bits, asked for by name */
	bool            offered;                /* the session gives BGRA as it is */
	bool            bgra;                   /* ... and the computer takes it */
	CFDictionaryRef apples;                 /* what Apple's encoder takes, once BGRA was offered */
	CFTypeRef       transfer;               /* VideoToolbox's session that turns a picture into that */
};

static struct encoder *encoder_of(CMBaseObjectRef o) { return derived_storage(o); }

/*
 * The library of the Metal driver has the window to the computer: this process draws with it, or, as videocodecd, it
 * takes the library alone. (False: there is none in this image.)
 */
#define GPU_LIBRARY     "/hakios/lib/HakiosMetal.bundle/libhakios-gpu.dylib"

static bool
find_computer(void)
{
	(void)dlopen(GPU_LIBRARY, RTLD_NOW | RTLD_LOCAL);
	for (uint32_t i = 0; movie_create == NULL && i < _dyld_image_count(); i++) {
		const char *path = _dyld_get_image_name(i), *name = path != NULL ? strrchr(path, '/') : NULL;
		void *library;

		if (name == NULL || strcmp(name, "/libhakios-gpu.dylib") != 0 ||
		    (library = dlopen(path, RTLD_NOW | RTLD_NOLOAD)) == NULL) {
			continue;
		}
		movie_picture = dlsym(library, "rwa_movie_picture");
		movie_destroy = dlsym(library, "rwa_movie_destroy");
		movie_bgra = dlsym(library, "rwa_movie_bgra");  /* (an older one has none) */
		if (movie_picture != NULL && movie_destroy != NULL) {
			movie_create = dlsym(library, "rwa_movie_create");
		}
	}
	return movie_create != NULL;
}

/*
 * What iOS recommends for a video (recommendedVideoSettingsForAssetWriterWithOutputFileType:) and the phone's encoder
 * knows, Apple's software one does not: a writer refuses settings with a property its encoder does not list. They are
 * hints on speed and rate. The pictures come out right without them.
 */
static const CFStringRef taken_and_left[] = {
	CFSTR("AllowFrameReordering"), CFSTR("AllowOpenGOP"), CFSTR("ExpectedFrameRate"), CFSTR("MaxAllowedFrameQP"),
	CFSTR("MaxKeyFrameIntervalDuration"), CFSTR("MaximumRealTimeFrameRate"), CFSTR("MinAllowedFrameQP"), CFSTR("Priority"),
	CFSTR("RealTime"), CFSTR("RelaxAverageBitRateTarget"),
};
#define TAKEN_AND_LEFT (sizeof(taken_and_left) / sizeof(taken_and_left[0]))
#define ERR_NOT_SUPPORTED       (-12900)        /* kVTPropertyNotSupportedErr */

/* ---- the base class: Apple's encoder answers ----------------------------------------------------- */

static void
encoder_finalize(CMBaseObjectRef o)
{
	struct encoder *e = encoder_of(o);

	if (e->movie != NULL) {
		movie_destroy(e->movie);
		if (!e->still) {
			say("a video of %u pictures was encoded on the computer", e->pictures);
		}
	}
	if (e->format != NULL) {
		CFRelease(e->format);
	}
	if (e->apples != NULL) {
		CFRelease(e->apples);
	}
	if (e->transfer != NULL) {
		CFRelease(e->transfer);
	}
	if (e->inner != NULL) {
		CFRelease(e->inner);
	}
	free(e->bytes);
	pthread_mutex_destroy(&e->lock);
}

static OSStatus
encoder_invalidate(CMBaseObjectRef o)
{
	struct encoder *e = encoder_of(o);

	return e->inner_table->base->invalidate != NULL ? e->inner_table->base->invalidate(e->inner) : 0;
}

static CFStringRef
encoder_description(CMBaseObjectRef o)
{
	return encoder_of(o)->h264 ? CFSTR("H.264, encoded on the computer that runs the virtual device") :
	       CFSTR("HEVC, encoded on the computer that runs the virtual device");
}

static OSStatus
encoder_copy_property(CMBaseObjectRef o, CFStringRef key, CFAllocatorRef allocator, void *value)
{
	struct encoder *e = encoder_of(o);

	return e->inner_table->base->copy_property(e->inner, key, allocator, value);
}

static OSStatus
encoder_set_property(CMBaseObjectRef o, CFStringRef key, CFTypeRef value)
{
	struct encoder *e = encoder_of(o);
	const struct { CFStringRef key; double *to; } numbers[] = {
		{ CFSTR("ExpectedFrameRate"), &e->rate }, { CFSTR("AverageBitRate"), &e->bits },
		{ CFSTR("MaxKeyFrameInterval"), &e->key_every }, { CFSTR("MaxKeyFrameIntervalDuration"), &e->key_seconds },
		{ CFSTR("Quality"), &e->quality },
	};

	for (size_t i = 0; i < sizeof(numbers) / sizeof(numbers[0]); i++) {
		double is = 0;

		if (CFEqual(key, numbers[i].key)) {
			if (value != NULL && CFGetTypeID(value) == CFNumberGetTypeID()) {
				CFNumberGetValue(value, kCFNumberDoubleType, &is);
			}
			*numbers[i].to = is > 0 ? is : 0;
		}
	}
	if (CFEqual(key, CFSTR("AllowTemporalCompression"))) {
		e->alone = value == kCFBooleanFalse;
	}
	if (CFEqual(key, CFSTR("ProfileLevel"))) {
		e->main_profile = value != NULL && CFEqual(value, CFSTR("HEVC_Main_AutoLevel"));
	}
	OSStatus rc = e->inner_table->base->set_property(e->inner, key, value);

	for (size_t i = 0; rc == ERR_NOT_SUPPORTED && i < TAKEN_AND_LEFT; i++) {
		if (CFEqual(key, taken_and_left[i])) {
			rc = 0;
		}
	}
	return rc;
}

/* ---- the encoder ----------------------------------------------------------------------------------- */

static OSStatus
encoder_start(CMBaseObjectRef o, void *session, CMVideoDimensions size, CFDictionaryRef options)
{
	struct encoder *e = encoder_of(o);

	e->session = session;
	e->size = size;
	return e->inner_table->derived->start_session(e->inner, session, size, options);
}

/* ---- BGRA ------------------------------------------------------------------------------------------ */

static void
add_number(CFMutableDictionaryRef to, CFStringRef key, int32_t n)
{
	CFNumberRef number = CFNumberCreate(NULL, kCFNumberSInt32Type, &n);

	if (number != NULL) {
		CFDictionarySetValue(to, key, number);
		CFRelease(number);
	}
}

/* The first of what Apple's encoder takes is what VideoToolbox makes of any other format */
static OSType apples_first(const struct encoder *e) { return e->h264 ? '420v' : '420f'; }

/*
 * What a session is told its encoder takes: what Apple's say in their start (H264VideoEncoder of VideoProcessing), or when they
 * are given a profile (VCPHEVC), or what the computer does. VideoToolbox gives a picture as it is that has one of
 * the formats, the size, a surface, at least these alignments and pixels beyond its edges; every other goes through a
 * VTPixelTransferSession into the first format. The computer needs neither alignment nor pixels beyond the edges.
 */
static CFDictionaryRef
taken(const struct encoder *e, bool computer)
{
	const OSType formats[] = { apples_first(e), e->h264 ? '420f' : '420v', kCVPixelFormatType_32BGRA };
	const void *numbers[3];
	const CFIndex n = computer ? 3 : 2;
	CFMutableDictionaryRef all = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	CFDictionaryRef none = CFDictionaryCreate(NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	CFArrayRef list;

	for (CFIndex i = 0; i < n; i++) {
		numbers[i] = CFNumberCreate(NULL, kCFNumberSInt32Type, &formats[i]);
	}
	list = CFArrayCreate(NULL, numbers, n, &kCFTypeArrayCallBacks);
	CFDictionarySetValue(all, kCVPixelBufferPixelFormatTypeKey, list);
	CFDictionarySetValue(all, kCVPixelBufferIOSurfacePropertiesKey, none);
	add_number(all, kCVPixelBufferWidthKey, e->size.width);
	add_number(all, kCVPixelBufferHeightKey, e->size.height);
	if (!computer) {
		add_number(all, kCVPixelBufferBytesPerRowAlignmentKey, e->h264 ? 16 : 64);
		add_number(all, kCVPixelBufferPlaneAlignmentKey, 64);
		if (e->h264) {
			add_number(all, kCVPixelBufferExtendedPixelsRightKey, -e->size.width & 15);
			add_number(all, kCVPixelBufferExtendedPixelsBottomKey, -e->size.height & 15);
		}
	}
	for (CFIndex i = 0; i < n; i++) {
		CFRelease(numbers[i]);
	}
	CFRelease(list);
	CFRelease(none);
	return all;
}

/* Before the first picture: BGRA is asked for where the computer is likely to encode (decide() has the last word) */
static OSStatus
encoder_prepare(CMBaseObjectRef o)
{
	struct encoder *e = encoder_of(o);
	CFDictionaryRef all;

	/* (HEVC of another profile, or none, may be meant to have more than 8 bits, and has other formats) */
	if (e->apples != NULL || session_takes == NULL || transfer_create == NULL || transfer_image == NULL ||
	    (!e->h264 && (!e->main_profile || e->rate == 0 || e->alone)) || !find_computer() || movie_bgra == NULL) {
		return 0;
	}
	all = taken(e, true);
	e->apples = taken(e, false);
	e->offered = session_takes(e->session, all) == 0;
	CFRelease(all);
	return 0;
}

/*
 * PICTURE as Apple's encoder takes it, to be released: for those that were on their way when the offer was taken back.
 * NULL: it cannot be made.
 */
static CVPixelBufferRef
as_apple_takes(struct encoder *e, CVPixelBufferRef picture)
{
	CVPixelBufferRef made = NULL;

	if (CVPixelBufferIsCompatibleWithAttributes(picture, e->apples)) {
		return CVPixelBufferRetain(picture);
	}
	if ((e->transfer == NULL && transfer_create(NULL, &e->transfer) != 0) || CVPixelBufferCreate(NULL,
	    CVPixelBufferGetWidth(picture), CVPixelBufferGetHeight(picture), apples_first(e), e->apples, &made) != 0) {
		return NULL;
	}
	if (transfer_image(e->transfer, picture, made) != 0) {
		CVPixelBufferRelease(made);
		return NULL;
	}
	return made;
}

static uint32_t
within(double v, double least, double most)
{
	return (uint32_t)(v < least ? least : v > most ? most : v);
}

/* What the video's description is made of: the sets, each after its length, are in BYTES */
static CMVideoFormatDescriptionRef
describe(const uint8_t *bytes, size_t size, bool h264)
{
	const uint8_t *set[8];
	size_t set_size[8], n = 0;
	CMVideoFormatDescriptionRef format = NULL;

	for (size_t at = 0; at + 4 < size && n < 8; n++) {
		set_size[n] = (size_t)bytes[at] << 24 | (size_t)bytes[at + 1] << 16 | (size_t)bytes[at + 2] << 8 | bytes[at + 3];
		if (set_size[n] == 0 || set_size[n] > size - at - 4) {
			return NULL;
		}
		set[n] = bytes + at + 4;
		at += 4 + set_size[n];
	}
	OSStatus rc = h264 ? CMVideoFormatDescriptionCreateFromH264ParameterSets(NULL, n, set, set_size, 4, &format) :
	    CMVideoFormatDescriptionCreateFromHEVCParameterSets(NULL, n, set, set_size, 4, NULL, &format);

	return rc == 0 ? format : NULL;
}

/* At the first picture: whose work this is */
static void
decide(struct encoder *e, CVPixelBufferRef picture)
{
	const OSType given = CVPixelBufferGetPixelFormatType(picture);
	/* (BGRA becomes what VideoToolbox would have made of it) */
	const OSType is = e->offered && given == kCVPixelFormatType_32BGRA ? apples_first(e) : given;
	struct movie_shape shape = {
		.codec = (e->h264 ? MOVIE_H264 : MOVIE_HEVC) | (e->offered ? MOVIE_BGRA : 0),
		.width = (uint32_t)CVPixelBufferGetWidth(picture), .height = (uint32_t)CVPixelBufferGetHeight(picture),
	};
	size_t size = MOVIE_BYTES;
	char why[512] = "";
	double every;
	/* (the camera's are ITU-R 601's, as an iPhone's; one that says nothing is taken for 709's) */
	CFTypeRef matrix = CVBufferCopyAttachment(picture, kCVImageBufferYCbCrMatrixKey, NULL);
	const bool is_601 = matrix != NULL && CFEqual(matrix, kCVImageBufferYCbCrMatrix_ITU_R_601_4);

	if (matrix != NULL) {
		CFRelease(matrix);
	}

	e->by = APPLE;
	e->still = !e->h264 && e->alone && e->quality != 0;
	/* (HEVC without a rate may be a part of a photograph; H.264 is always a video, and Apple's encoder fails at it here) */
	if ((!e->h264 && !e->still && (e->rate == 0 || e->alone)) || (is != '420v' && is != '420f') || (int32_t)shape.width != e->size.width ||
	    (int32_t)shape.height != e->size.height || !find_computer()) {
		return;
	}
	shape.rate = within(e->rate != 0 ? e->rate : 30, 1, 240);
	/* (nothing said: a tenth of a bit for each pixel) */
	shape.bits = within(e->bits != 0 ? e->bits : 0.1 * shape.width * shape.height * shape.rate, 100e3, 200e6);
	every = e->key_seconds != 0 ? e->key_seconds * shape.rate : 0;
	if (e->key_every != 0 && (every == 0 || e->key_every < every)) {
		every = e->key_every;
	}
	shape.key_every = e->alone ? 1 : within(every != 0 ? every : shape.rate, 1, 36000);
	if (e->still) {
		/* (0.85, the Camera's: 23) */
		shape.quantizer = within(40.5 - 20 * e->quality, 18, 40);
		shape.key_every = 1;
	}
	shape.flags = (is_601 ? 0 : MOVIE_709) | (is == '420v' ? MOVIE_VIDEO_RANGE : 0);
	if (e->bytes == NULL && (e->bytes = malloc(MOVIE_BYTES)) == NULL) {
		return;
	}
	e->movie = movie_create(&shape, e->bytes, &size, why, sizeof(why));
	if (e->movie == NULL && e->offered) {
		say("iOS turns a video's BGRA pictures into planes itself: %s", why);
		return;
	}
	if (e->movie == NULL) {
		say("a %s is encoded by iOS itself, slowly: %s", e->still ? "photograph" : "video", why);
		return;
	}
	if ((e->format = describe(e->bytes, size, e->h264)) == NULL) {
		say("a %s is encoded by iOS itself, slowly: the computer's description of it is not taken",
		    e->still ? "photograph" : "video");
		movie_destroy(e->movie);
		e->movie = NULL;
		return;
	}
	e->by = COMPUTER;
	e->bgra = e->offered;
	if (e->still) {
		say("a photograph's %u x %u pieces are encoded on the computer", shape.width, shape.height);
		return;
	}
	say("a video of %u x %u, %u pictures and %.1f Mbit a second, is encoded on the computer%s", shape.width, shape.height,
	    shape.rate, shape.bits / 1e6, given == kCVPixelFormatType_32BGRA ? ", from BGRA" : "");
}

/*
 * The first picture. Where the computer does not take BGRA (one with an older metal-gpu, or without an encoder), the
 * session goes back to what it was told by Apple's encoder, and whose work it is is decided as if there had been no offer.
 */
static void
first(struct encoder *e, CVPixelBufferRef picture)
{
	CVPixelBufferRef plain;

	decide(e, picture);
	if (!e->offered || e->bgra) {
		return;
	}
	e->offered = false;
	session_takes(e->session, e->apples);
	if ((plain = as_apple_takes(e, picture)) != NULL) {
		decide(e, plain);
		CVPixelBufferRelease(plain);
	}
}

/* PICTURE to the computer; 0, or -1 and WHY */
static int
hand_over(struct encoder *e, CVPixelBufferRef picture, bool *key, size_t *size, char *why, size_t why_size)
{
	const unsigned width = (unsigned)e->size.width, height = (unsigned)e->size.height;
	const bool is_bgra = CVPixelBufferGetPixelFormatType(picture) == kCVPixelFormatType_32BGRA;
	int rc;

	/* (never more is read than the picture has) */
	if (CVPixelBufferGetWidth(picture) != width || CVPixelBufferGetHeight(picture) != height ||
	    (is_bgra ? !e->bgra : CVPixelBufferGetPlaneCount(picture) != 2)) {
		snprintf(why, why_size, "not a picture in two planes, or of another size");
		return -1;
	}
	if (CVPixelBufferLockBaseAddress(picture, kCVPixelBufferLock_ReadOnly) != 0) {
		snprintf(why, why_size, "its memory is not to be had");
		return -1;
	}
	if (is_bgra) {
		rc = movie_bgra(e->movie, width, height, CVPixelBufferGetBaseAddress(picture), CVPixelBufferGetBytesPerRow(picture),
		    key, e->bytes, size, why, why_size);
	} else {
		rc = movie_picture(e->movie, width, height, CVPixelBufferGetBaseAddressOfPlane(picture, 0),
		    CVPixelBufferGetBytesPerRowOfPlane(picture, 0), CVPixelBufferGetBaseAddressOfPlane(picture, 1),
		    CVPixelBufferGetBytesPerRowOfPlane(picture, 1), key, e->bytes, size, why, why_size);
	}
	CVPixelBufferUnlockBaseAddress(picture, kCVPixelBufferLock_ReadOnly);
	return rc;
}

static CMSampleBufferRef
sample(struct encoder *e, size_t size, CMTime at, CMTime lasts, bool key)
{
	const CMSampleTimingInfo timing = { .duration = lasts, .presentationTimeStamp = at, .decodeTimeStamp = kCMTimeInvalid };
	CMBlockBufferRef block = NULL;
	CMSampleBufferRef buffer = NULL;
	CFArrayRef attachments;

	if (CMBlockBufferCreateWithMemoryBlock(NULL, NULL, size, NULL, NULL, 0, size, kCMBlockBufferAssureMemoryNowFlag, &block) != 0) {
		return NULL;
	}
	if (CMBlockBufferReplaceDataBytes(e->bytes, block, 0, size) == 0) {
		CMSampleBufferCreateReady(NULL, block, e->format, 1, 1, &timing, 1, &size, &buffer);
	}
	CFRelease(block);
	if (buffer != NULL && (attachments = CMSampleBufferGetSampleAttachmentsArray(buffer, true)) != NULL &&
	    CFArrayGetCount(attachments) == 1) {
		CFMutableDictionaryRef about = (CFMutableDictionaryRef)CFArrayGetValueAtIndex(attachments, 0);

		if (!key) {
			CFDictionarySetValue(about, kCMSampleAttachmentKey_NotSync, kCFBooleanTrue);
		}
		CFDictionarySetValue(about, kCMSampleAttachmentKey_DependsOnOthers, key ? kCFBooleanFalse : kCFBooleanTrue);
	}
	return buffer;
}

static OSStatus
encoder_encode(CMBaseObjectRef o, void *frame, CVPixelBufferRef picture, CMTime at, CMTime lasts, CFDictionaryRef options,
    uint32_t *flags)
{
	struct encoder *e = encoder_of(o);
	CMSampleBufferRef made = NULL;
	size_t size = MOVIE_BYTES;
	char why[512] = "";
	bool key = options != NULL && CFDictionaryGetValue(options, CFSTR("ForceKeyFrame")) == kCFBooleanTrue;
	CVPixelBufferRef plain = NULL;
	OSStatus rc = -1;

	pthread_mutex_lock(&e->lock);
	if (e->by == UNDECIDED && picture != NULL) {
		first(e, picture);
	}
	if (picture != NULL && e->apples != NULL && !e->bgra && (picture = plain = as_apple_takes(e, picture)) == NULL) {
		say("picture %u of a video is lost: iOS does not turn it into planes", e->pictures);
		pthread_mutex_unlock(&e->lock);
		return ERR_MALFUNCTION;
	}
	if (e->by != COMPUTER) {
		pthread_mutex_unlock(&e->lock);
		rc = e->inner_table->derived->encode_frame(e->inner, frame, picture, at, lasts, options, flags);
		CVPixelBufferRelease(plain);
		return rc;
	}
	key |= e->still;
	if (picture == NULL) {
		snprintf(why, sizeof(why), "there is none");
	} else {
		rc = hand_over(e, picture, &key, &size, why, sizeof(why));
	}
	CVPixelBufferRelease(plain);
	if (rc == 0 && (made = sample(e, size, at, lasts, key)) != NULL) {
		e->pictures++;
		rc = emit(e->session, frame, 0, 0, made);
		CFRelease(made);
	} else {
		say("picture %u of a video is lost: %s", e->pictures, why);
		rc = ERR_MALFUNCTION;
	}
	pthread_mutex_unlock(&e->lock);
	return rc;
}

/* (what the computer makes is handed on before encoder_encode() returns) */
static OSStatus
encoder_complete(CMBaseObjectRef o, CMTime until)
{
	struct encoder *e = encoder_of(o);

	return e->by == APPLE ? e->inner_table->derived->complete_frames(e->inner, until) : 0;
}

static OSStatus
encoder_copy_supported(CMBaseObjectRef o, CFDictionaryRef *supported)
{
	struct encoder *e = encoder_of(o);

	CFDictionaryRef has = NULL, none;
	CFMutableDictionaryRef all;
	OSStatus rc = e->inner_table->derived->copy_supported(e->inner, &has);

	*supported = has;
	if (rc != 0 || has == NULL || (all = CFDictionaryCreateMutableCopy(NULL, 0, has)) == NULL) {
		return rc;
	}
	none = CFDictionaryCreate(NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	for (size_t i = 0; none != NULL && i < TAKEN_AND_LEFT; i++) {
		CFDictionaryAddValue(all, taken_and_left[i], none);     /* (what is there already stays) */
	}
	if (none != NULL) {
		CFRelease(none);
	}
	CFRelease(has);
	*supported = all;
	return 0;
}

static const struct base_class encoder_base = {
	1, sizeof(struct encoder), NULL, encoder_invalidate, encoder_finalize, encoder_description, encoder_copy_property,
	encoder_set_property, NULL, NULL, NULL
};
static const struct encoder_class encoder_derived = {
	3, encoder_start, encoder_encode, encoder_complete, encoder_copy_supported, { NULL }, encoder_prepare, { NULL }
};
static const struct vtable encoder_vtable = { NULL, &encoder_base, &encoder_derived };

static OSStatus
encoder_create(CMVideoCodecType codec, CFAllocatorRef allocator, CMBaseObjectRef *out)
{
	CMBaseObjectRef inner = NULL, o = NULL;
	const struct vtable *table;
	struct encoder *e;
	OSStatus rc = (codec == 'avc1' ? apples_h264 : apples_hevc)(codec, allocator, &inner);

	*out = NULL;
	if (rc != 0 || inner == NULL) {
		return rc != 0 ? rc : ERR_MALFUNCTION;
	}
	table = vtable_of(inner);
	/* (another iOS may have others: then its own is what there is) */
	if (table == NULL || table->base == NULL || table->derived == NULL || table->base->copy_property == NULL ||
	    table->base->set_property == NULL || table->derived->start_session == NULL || table->derived->encode_frame == NULL ||
	    table->derived->complete_frames == NULL || table->derived->copy_supported == NULL ||
	    derived_create(allocator, &encoder_vtable, encoder_class_id(), &o) != 0 || o == NULL) {
		*out = inner;
		return 0;
	}
	e = encoder_of(o);
	memset(e, 0, sizeof(*e));
	pthread_mutex_init(&e->lock, NULL);
	e->inner = inner;
	e->h264 = codec == 'avc1';
	e->inner_table = table;
	*out = o;
	return 0;
}

/* What to register for CODEC in place of CREATE, Apple's software encoder's: an encoder with that one in it (or CREATE itself) */
void *hakios_video_encoder(uint32_t codec, void *create);

void *
hakios_video_encoder(uint32_t codec, void *create)
{
	*(codec == 'avc1' ? &apples_h264 : &apples_hevc) = (create_fn)create;
	derived_create = dlsym(RTLD_DEFAULT, "CMDerivedObjectCreate");
	derived_storage = dlsym(RTLD_DEFAULT, "CMBaseObjectGetDerivedStorage");
	vtable_of = dlsym(RTLD_DEFAULT, "CMBaseObjectGetVTable");
	encoder_class_id = dlsym(RTLD_DEFAULT, "VTVideoEncoderGetClassID");
	emit = dlsym(RTLD_DEFAULT, "VTEncoderSessionEmitEncodedFrame");
	session_takes = dlsym(RTLD_DEFAULT, "VTEncoderSessionSetPixelBufferAttributes");
	transfer_create = dlsym(RTLD_DEFAULT, "VTPixelTransferSessionCreate");
	transfer_image = dlsym(RTLD_DEFAULT, "VTPixelTransferSessionTransferImage");
	if (create == NULL || derived_create == NULL || derived_storage == NULL || vtable_of == NULL || encoder_class_id == NULL ||
	    emit == NULL) {
		say("VideoToolbox's functions are not there: video is encoded by iOS itself");
		return create;
	}
	return (void *)encoder_create;
}
