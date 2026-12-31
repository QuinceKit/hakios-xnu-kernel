/*
 * libhakios-codec.dylib: video for applications that record or export (AVAssetWriter, AVAssetExportSession), with the encoder
 * of video_encoder.c, as cameracaptured has it. It has to be known in three places:
 *   videocodecd encodes;
 *   mediaplaybackd says what settings an encoder takes. Those iOS itself recommends name properties of the phone's encoder
 *     that Apple's software one refuses, and an application that used them was ended by an exception;
 *   the application looks into its own list for an encoder of the kind before it starts to write ("Cannot Encode",
 *     -11834). On a phone the chip's are there; here nothing for HEVC or H.264 is.
 */
#include <dispatch/dispatch.h>
#include <mach-o/dyld.h>
#include <CoreMedia/CoreMedia.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "register_encoder.h"

void hakios_camera_say(const char *format, ...) __attribute__((format(printf, 1, 2)));

void
hakios_camera_say(const char *format, ...)
{
	char line[256];
	int n = snprintf(line, sizeof(line), "hakios: %s: ", getprogname());
	va_list ap;

	va_start(ap, format);
	(void)vsnprintf(line + n, sizeof(line) - (size_t)n - 1, format, ap);
	va_end(ap);
	for (n = 0; line[n] != 0; n++) {
	}
	line[n++] = '\n';
	write(STDERR_FILENO, line, (size_t)n);
}

/* Apple's software H.264, which no list here has. Loaded when something is to be encoded; its pictures go to the computer too */
static OSStatus
h264_create(CMVideoCodecType codec, CFAllocatorRef allocator, void *out)
{
	void *library = dlopen("/System/Library/PrivateFrameworks/VideoProcessing.framework/VideoProcessing", RTLD_LAZY | RTLD_LOCAL);
	OSStatus (*create)(CMVideoCodecType, CFAllocatorRef, void *) = library != NULL ? dlsym(library, "H264VideoEncoder_CreateInstance") : NULL;

	return create != NULL ? create(codec, allocator, out) : -12908;         /* kVTCouldNotFindVideoEncoderErr */
}

static void
register_both(__unused void *context)
{
	const char *hevc = register_hevc_encoder(), *h264 = register_encoder('avc1', CFSTR("com.apple.videotoolbox.videoencoder.h264.rtvc"),
	    CFSTR("H.264 (software)"), hakios_video_encoder('avc1', (void *)h264_create));

	hakios_camera_say("%s; %s", hevc, h264);
}

/* most applications make no videos: only one with VideoToolbox gets the encoders, and not before it runs */
static void
image_added(const struct mach_header *header, __unused intptr_t slide)
{
	static bool done;
	Dl_info about;

	if (!done && dladdr(header, &about) != 0 && about.dli_fname != NULL &&
	    strstr(about.dli_fname, "/VideoToolbox.framework/VideoToolbox") != NULL) {
		done = true;
		dispatch_async_f(dispatch_get_main_queue(), NULL, register_both);
	}
}

__attribute__((constructor)) static void
codec_init(void)
{
	const char *name = getprogname();

	if (strcmp(name, "videocodecd") == 0 || strcmp(name, "mediaplaybackd") == 0) {
		register_both(NULL);
	} else {
		_dyld_register_func_for_add_image(image_added);
	}
}
