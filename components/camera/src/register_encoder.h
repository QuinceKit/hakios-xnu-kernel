/*
 * The encoder of photographs and videos: HEIC is HEVC, and VideoToolbox here has only the iPhone's hardware HEVC encoders.
 * Apple's software codec (VCPHEVC.videocodec) has an encoder its own registration leaves out; it is registered here, as
 * the codec registers its decoder. In QEMU a video's pictures go to the computer instead (video_encoder.c). For
 * cameracaptured (inject_capture.c) and for videocodecd (inject_codec.c).
 */
#ifndef REGISTER_ENCODER_H
#define REGISTER_ENCODER_H

#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>
#include <stdint.h>

void *hakios_video_encoder(uint32_t codec, void *create);        /* video_encoder.c */

/* An encoder of CODEC for VideoToolbox's list. What came of it, for the log */
static const char *
register_encoder(uint32_t codec, CFStringRef id, CFStringRef name, void *create)
{
	void *vt = dlopen("/System/Library/Frameworks/VideoToolbox.framework/VideoToolbox", RTLD_NOW | RTLD_GLOBAL);
	int (*do_register)(uint32_t, CFDictionaryRef, void *) = vt != NULL ? dlsym(vt, "VTRegisterVideoEncoderWithInfo") : NULL;
	CFStringRef *id_key = vt != NULL ? dlsym(vt, "kVTVideoEncoderList_EncoderID") : NULL;
	CFStringRef *name_key = vt != NULL ? dlsym(vt, "kVTVideoEncoderList_EncoderName") : NULL;
	CFStringRef *hardware_key = vt != NULL ? dlsym(vt, "kVTVideoEncoderList_IsHardwareAccelerated") : NULL;

	if (create == NULL || do_register == NULL || id_key == NULL || name_key == NULL || hardware_key == NULL) {
		return "no software encoder to register";
	}
	const void *keys[] = { *id_key, *name_key, *hardware_key };
	const void *values[] = { id, name, kCFBooleanFalse };
	CFDictionaryRef info = CFDictionaryCreate(NULL, keys, values, 3, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	int status = do_register(codec, info, create);

	CFRelease(info);
	return status != 0 ? "VideoToolbox refused a software encoder" : codec == 'hvc1' ?
	       "the software HEVC encoder registered for 'hvc1'" : "the software H.264 encoder registered for 'avc1'";
}

static const char *
register_hevc_encoder(void)
{
	void *library = dlopen("/System/Library/VideoCodecs/VCPHEVC.videocodec", RTLD_NOW | RTLD_LOCAL);
	void *create = library != NULL ? dlsym(library, "HEVCVideoEncoder_CreateInstance") : NULL;

	return register_encoder('hvc1', CFSTR("com.apple.videotoolbox.videoencoder.hevc.vcp"), CFSTR("HEVC (VCPHEVC, software)"),
	    create != NULL ? hakios_video_encoder('hvc1', create) : NULL);
}

#endif /* REGISTER_ENCODER_H */
