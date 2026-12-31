/*
 * libhakios-capture.dylib: inside cameracaptured, iOS 27's camera daemon, the flashlight.
 *
 * iOS 27 has no mediaserverd: the capture stack (CMCapture) runs in cameracaptured, and so does the
 * flashlight's server (com.apple.coremedia.flashlight). Control Center's button and AVFlashlight reach
 * it through FigFlashlightRemote; the server makes a FigFlashlightLocal for each client, which asks
 * the capture stack's device vendor (+[BWFigCaptureDeviceVendor sharedCaptureDeviceVendor]) for the
 * back camera's device and stream and sets the stream's "TorchLevel" (0 to 1). There is no camera of
 * Apple's here: no vendor, no device, and the flashlight is never available.
 *
 * Where the kernel has a flashlight (boot-arg torch=3, bsd/dev/board/torch.c: /dev/hakios-torch takes a
 * level of 0 to 1000), each FigFlashlightLocal is given a device and a stream of ours
 * (-_createDeviceAndStream), whose "TorchLevel" goes to the kernel; it says it is available
 * (-isAvailable, and in the "FlashlightAvailable" notification a client is sent as it connects),
 * and the capture stack's thermal monitor does not take the level down
 * (-[FigCaptureThermalMonitor maxTorchLevel] 1, -[FigFlashlightLocal isOverheated] NO): the kernel's
 * driver guards the light itself -- Android's current at most, a time limit, the module's fault and
 * temperature flags, the PMIC's and the battery's temperature. Everything else of FigFlashlightLocal is
 * Apple's: the levels, the notifications its clients get, the power-off.
 *
 * Methods are found by name and checked by their type encoding; a build where they differ is left
 * alone and says so. Where there is no /dev/hakios-torch nothing is changed. Messages the capture stack
 * sends our device or stream that they do not have are answered with 0 and named once in the log.
 *
 * The camera (only where the kernel has one: cam=5, or camera_virtual=1 in QEMU, /dev/hakios-camera): the capture stack's device vendor
 * is made with the create function of our capture device (components/camera/src/camera_device.c, its formats N104's
 * with HAKIOS_IOS27) in place of the one iOS looks for among the iPhones' ISP drivers in IOKit
 * (FigCaptureGetCaptureDeviceCreateFunction, which finds none here and fails after 8 s): the factory
 * +[BWFigCaptureDeviceVendor sharedCaptureDeviceVendorWithDefaultDeviceCreateFunction:] is given it when it
 * is given none. What the capture graph asks of hardware this phone has none of is refused or passed by,
 * as on 16.5 (see each below): video stabilization, the microphone of a capture session, the photograph's
 * SIS bracket and noise reduction -- and on iOS 27 its unified bracketing (NRF), its HDR and its packed 10-bit
 * buffers, which leave the photograph the pipeline 16.5 had; and the software HEVC encoder is registered for HEIC
 * photographs.
 *
 * (iOS 16.5 did all this in mediaserverd, by the addresses of the code it replaced:
 * userland/userland/src/inject_media.c.)
 */
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include "camera_direct.h"

static int torch = -1;                  /* /dev/hakios-torch */
static Class device_class, stream_class;
static Ivar device_ivar, stream_ivar;
static unsigned level_said;

static void
say(const char *format, ...) __printflike(1, 2);
static void preview_path(void);
static void live_photo_path(void);
static void photograph_path(void);
static void stitcher_render(id self, SEL selector, void *sample_buffer, id input);

static void
say(const char *format, ...)
{
	char line[256];
	va_list ap;
	int n;

	va_start(ap, format);
	n = vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 1) {
		n = (int)sizeof(line) - 1;
	}
	if (n > 0) {
		write(2, line, (size_t)n);
	}
}

/* a method's type encoding without the offsets ("B16@0:8" -> "B@:") */
static bool
types_are(Method m, const char *want)
{
	const char *t = m ? method_getTypeEncoding(m) : NULL;
	char out[48];
	size_t n = 0;

	if (t == NULL) {
		return false;
	}
	for (; *t != '\0' && n + 2 < sizeof(out); t++) {
		if (*t == '{') {                /* a structure by its braces only: "^{opaqueCMSampleBuffer=}" -> "^{}" */
			int depth = 1;

			out[n++] = '{';
			while (depth > 0 && t[1] != '\0') {
				t++;
				depth += *t == '{' ? 1 : *t == '}' ? -1 : 0;
			}
			out[n++] = '}';
		} else if (*t < '0' || *t > '9') {
			out[n++] = *t;
		}
	}
	out[n] = '\0';
	return strcmp(out, want) == 0;
}

static void
torch_set(uint32_t level)
{
	ssize_t written = write(torch, &level, sizeof(level));

	if (written != (ssize_t)sizeof(level) || level_said < 40) {
		level_said++;
		say("hakios: cameracaptured: the flashlight at %u of 1000%s\n", level,
		    written == (ssize_t)sizeof(level) ? "" : " (NOT TAKEN by /dev/hakios-torch)");
	}
}

/* ---- our device and stream ------------------------------------------------------------------------ */

/* the stream's -supportedProperties: none of the optional ones FigFlashlightLocal sets up */
static id
stream_properties(__unused id self, __unused SEL selector)
{
	static CFDictionaryRef none;

	if (none == NULL) {
		none = CFDictionaryCreate(NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	}
	return (id)none;
}

/* the stream's -setProperty:value: -- "TorchLevel", 0 to 1, as thousandths to the kernel */
static int
stream_set(__unused id self, __unused SEL selector, id key, id value)
{
	float level = 0;

	if (key != NULL && CFGetTypeID((CFTypeRef)key) == CFStringGetTypeID() && CFEqual((CFTypeRef)key, CFSTR("TorchLevel"))) {
		if (value != NULL && CFGetTypeID((CFTypeRef)value) == CFNumberGetTypeID()) {
			CFNumberGetValue((CFNumberRef)value, kCFNumberFloatType, &level);
		}
		level = level < 0 ? 0 : level > 1 ? 1 : level;
		torch_set((uint32_t)(level * 1000 + 0.5f));
	}
	return 0;
}

/* anything else asked of our device or stream: 0, and its name once */
static long
answer_zero(id self, SEL selector)
{
	static char said[16][96];
	static unsigned count;
	static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
	const char *name = sel_getName(selector);
	bool known = false;

	pthread_mutex_lock(&lock);
	for (unsigned i = 0; i < count && !known; i++) {
		known = strncmp(said[i], name, sizeof(said[i]) - 1) == 0;
	}
	if (!known && count < 16) {
		strlcpy(said[count++], name, sizeof(said[0]));
		say("hakios: cameracaptured: the flashlight's %s was asked -%s: answered 0\n", class_getName(object_getClass(self)), name);
	}
	pthread_mutex_unlock(&lock);
	return 0;
}

/* +resolveInstanceMethod: of our classes: every selector they lack answers 0 (answer_zero) */
static BOOL
resolve(Class cls, __unused SEL cmd, SEL selector)
{
	return class_addMethod(cls, selector, (IMP)answer_zero, "q@:");
}

static Class
make_class(const char *name, bool stream)
{
	Class made = objc_allocateClassPair(objc_getClass("NSObject"), name, 0);

	if (made == NULL) {
		return objc_getClass(name);
	}
	if (stream) {
		class_addMethod(made, sel_registerName("supportedProperties"), (IMP)stream_properties, "@@:");
		class_addMethod(made, sel_registerName("setProperty:value:"), (IMP)stream_set, "i@:@@");
	}
	class_addMethod(object_getClass((id)made), sel_registerName("resolveInstanceMethod:"), (IMP)resolve, "B@::");
	objc_registerClassPair(made);
	return made;
}

/* ---- FigFlashlightLocal --------------------------------------------------------------------------- */

typedef int (*int_fn)(id, SEL);
static int_fn original_create;

/* -[FigFlashlightLocal _createDeviceAndStream]: ours, set where Apple's would be */
static int
create_device_and_stream(id self, SEL selector)
{
	id device, stream;

	if (torch < 0) {
		return original_create(self, selector);
	}
	device = class_createInstance(device_class, 0);
	stream = class_createInstance(stream_class, 0);
	/*
	 * Retained there as Apple's own would be: object_setIvar() stores without retaining where the runtime
	 * does not know the ivar to be strong -- it did not here -- and the release below then freed our stream
	 * under FigFlashlightLocal: cameracaptured died in objc_msgSend at its first message to it (far 0x10, the
	 * freed object's class zeroed).
	 */
	object_setIvarWithStrongDefault(self, device_ivar, device);
	object_setIvarWithStrongDefault(self, stream_ivar, stream);
	((void (*)(id, SEL))objc_msgSend)(device, sel_registerName("release"));
	((void (*)(id, SEL))objc_msgSend)(stream, sel_registerName("release"));
	say("hakios: cameracaptured: a flashlight client gets the kernel's flashlight\n");
	return 0;
}

static BOOL
is_available(__unused id self, __unused SEL selector)
{
	return YES;
}

/*
 * What a client is told of the flashlight's availability, as it connects (-[FigFlashlightLocal notifyForCurrentState])
 * and as the capture devices come and go (-_handleDeviceAvailabilityChangedNotification:): not -isAvailable, which
 * answers a client that asks, but -[BWFigCaptureDeviceVendor isActiveDefaultDeviceAvailableToFlashlight:] of the
 * camera's device vendor -- none without the camera (cam=5), and a message to nil is NO. SpringBoard, which takes the
 * flashlight's state from what it is told, was told "not available", and the lock screen's flashlight button stayed
 * off (29.11: "FlashlightAvailable = 0" to SpringBoard while -isAvailable said yes). The flashlight is the kernel's: in
 * that notification it is available, as -isAvailable says; the others go as Apple's code posts them.
 */
typedef void (*post_fn)(id, SEL, CFStringRef, id);
static post_fn original_post;

static void
post_notification(id self, SEL selector, CFStringRef name, id value)
{
	if (name != NULL && CFStringCompare(name, CFSTR("FlashlightAvailable"), 0) == kCFCompareEqualTo) {
		value = (id)kCFBooleanTrue;
	}
	original_post(self, selector, name, value);
}

static BOOL
is_overheated(__unused id self, __unused SEL selector)
{
	return NO;
}

static float
max_torch_level(__unused id self, __unused SEL selector)
{
	return 1.0f;
}

static bool
replace(const char *class_name, const char *selector, const char *types, IMP with, IMP *original)
{
	Class cls = objc_getClass(class_name);
	Method m = cls ? class_getInstanceMethod(cls, sel_registerName(selector)) : NULL;

	if (!types_are(m, types)) {
		say("hakios: cameracaptured: no -[%s %s] of type %s: left alone\n", class_name, selector, types);
		return false;
	}
	if (original != NULL) {
		*original = method_getImplementation(m);
	}
	method_setImplementation(m, with);
	return true;
}

static void
flashlight_init(void)
{
	Class local = objc_getClass("FigFlashlightLocal");
	IMP was;

	device_ivar = local ? class_getInstanceVariable(local, "_device") : NULL;
	stream_ivar = local ? class_getInstanceVariable(local, "_stream") : NULL;
	if (device_ivar == NULL || stream_ivar == NULL) {
		say("hakios: cameracaptured: FigFlashlightLocal has no _device and _stream: the flashlight is left alone\n");
		return;
	}
	device_class = make_class("HakiosFlashlightDevice", false);
	stream_class = make_class("HakiosFlashlightStream", true);
	if (!replace("FigFlashlightLocal", "_createDeviceAndStream", "i@:", (IMP)create_device_and_stream, &was)) {
		return;
	}
	original_create = (int_fn)was;
	replace("FigFlashlightLocal", "isAvailable", "B@:", (IMP)is_available, NULL);
	{
		IMP was = NULL;

		if (replace("FigFlashlightLocal", "_postNotification:withValue:", "v@:^{}@", (IMP)post_notification, &was)) {
			original_post = (post_fn)was;
		}
	}
	replace("FigFlashlightLocal", "isOverheated", "B@:", (IMP)is_overheated, NULL);
	replace("FigCaptureThermalMonitor", "maxTorchLevel", "f@:", (IMP)max_torch_level, NULL);
	say("hakios: cameracaptured: the flashlight is the kernel's (/dev/hakios-torch)\n");
}

/* ---- the camera ----------------------------------------------------------------------------------- */

static bool camera;                     /* /dev/hakios-camera is there */
extern OSStatus hakios_camera_device_create(CFAllocatorRef allocator, CFDictionaryRef options, void **out);

typedef id (*factory_fn)(Class, SEL, void *);
static factory_fn original_factory;

/* +[BWFigCaptureDeviceVendor sharedCaptureDeviceVendorWithDefaultDeviceCreateFunction:]: ours where none is given */
static id
vendor_factory(Class self, SEL selector, void *create)
{
	static bool said;

	if (create == NULL && camera) {
		create = (void *)hakios_camera_device_create;
		if (!said) {
			said = true;
			say("hakios: cameracaptured: the camera's device vendor is made with our capture device (camera_device.c)\n");
		}
	}
	return original_factory(self, selector, create);
}

/*
 * Video stabilization, of which this hardware has none: the capture graph's VIS pipeline needs the ISP's
 * processing session, and without it the graph is torn down -- the preview too. 0 is "none", in the
 * method the stack computes it by and in the type the application's configuration brings.
 */
static int
no_stabilization(__unused id self, __unused SEL selector)
{
	return 0;
}

/*
 * The microphone, which the capture stack has none of here: a session's audio source node's start comes
 * back with 'nope' (the HAL's "no such thing"), and the graph took that for the whole session's error.
 * That one error is swallowed: the node gives no sound and the rest -- the preview, the photograph -- runs.
 */
#define ERROR_NO_SUCH_THING     1852797029      /* 'nope' */

typedef BOOL (*start_fn)(id, SEL, id *);
static start_fn original_audio_start;

static BOOL
audio_source_start(id self, SEL selector, id *error)
{
	BOOL started = original_audio_start(self, selector, error);
	id made = error != NULL ? *error : NULL;
	static bool said;

	if (started || made == NULL || ((long (*)(id, SEL))objc_msgSend)(made, sel_registerName("code")) != ERROR_NO_SUCH_THING) {
		return started;
	}
	*error = NULL;
	if (!said) {
		said = true;
		say("hakios: cameracaptured: no capture audio on this phone: the session's audio source gives nothing\n");
	}
	return YES;
}

/* A photograph's quality prioritization, "speed" at the most: one frame, no SIS bracket nothing here fuses */
typedef int (*int_getter)(id, SEL);
static int_getter original_quality;

static int
quality_prioritization(id self, SEL selector)
{
	int asked = original_quality(self, selector);

	return asked > 1 ? 1 : asked;
}

/*
 * A photograph's noise reduction and fusion scheme, 2 at the most: N104's plist says 4 (unified bracketing), and
 * the graph had FigCaptureStillImageUnifiedBracketingSinkPipeline make its BWUBNode, whose processor coordinator
 * is NRF's: NRF's DenoiseFusePipeline needs kernels with imageblock inputs (adjustEvmPyramidColor), which a GPU
 * without tile shaders has no way to run, so the coordinator failed when the graph went live, and every
 * photograph with it (-16808, "Processor coordinator setup previously failed"; logs/235342-run.log in
 * hakios-sm7325). Scheme 2 is what iOS 16.5 had for this phone (D22's plist): FigCaptureStillImageSinkPipeline,
 * whose noise reduction is BWGNRNode -- passed by below, as it was there.
 */
static int_getter original_scheme;

static int
fusion_scheme(id self, SEL selector)
{
	int asked = original_scheme(self, selector);
	static bool said;

	if (asked > 2 && !said) {
		said = true;
		say("hakios: cameracaptured: a photograph's noise reduction and fusion scheme %d taken as 2 (GNR, as on 16.5)\n",
		    asked);
	}
	return asked > 2 ? 2 : asked;
}

/*
 * The same on iOS 26, which has no FigCaptureSourceAttributes: a capture source is made with the plist's attributes, a
 * dictionary, and the scheme is read from it.
 */
typedef id (*backing_init_fn)(id, SEL, uint32_t, id, id, id, id, id, id);
static backing_init_fn original_backing_init;

static id
source_backing_init(id self, SEL selector, uint32_t media, id attributes, id properties, id formats, id missing, id synchronized,
    id unsynchronized)
{
	CFStringRef key = CFSTR("StillImageNoiseReductionAndFusionScheme");
	CFMutableDictionaryRef copy = NULL;
	CFTypeRef value;
	int scheme = 0, most = 2;
	id made;

	if (attributes != NULL && CFGetTypeID((CFTypeRef)attributes) == CFDictionaryGetTypeID() &&
	    (value = CFDictionaryGetValue((CFDictionaryRef)attributes, key)) != NULL && CFGetTypeID(value) == CFNumberGetTypeID() &&
	    CFNumberGetValue((CFNumberRef)value, kCFNumberIntType, &scheme) && scheme > most) {
		CFNumberRef number = CFNumberCreate(NULL, kCFNumberIntType, &most);

		copy = CFDictionaryCreateMutableCopy(NULL, 0, (CFDictionaryRef)attributes);
		if (copy != NULL && number != NULL) {
			CFDictionarySetValue(copy, key, number);
			say("hakios: cameracaptured: a photograph's noise reduction and fusion scheme %d taken as 2\n", scheme);
		}
		if (number != NULL) {
			CFRelease(number);
		}
	}
	made = original_backing_init(self, selector, media, copy != NULL ? (id)copy : attributes, properties, formats, missing,
	    synchronized, unsynchronized);
	if (copy != NULL) {
		CFRelease(copy);
	}
	return made;
}

/*
 * N104's formats give their photographs as packed 10-bit buffers ('pf20', "UsesPacked10BitFirmwareStillImage
 * OutputPixelFormat"), which the camera's ISP here does not write (camera_device.c: 420f, 420v, BGRA): the
 * photograph's buffer stayed empty ("StillImage: 4224x2376 pf20 buffers are not for this ISP"). 8-bit stills.
 */
static BOOL
no_packed_stills(__unused id self, __unused SEL selector)
{
	static bool said;

	if (!said) {
		said = true;
		say("hakios: cameracaptured: a photograph's buffers are 8-bit, not packed 10-bit\n");
	}
	return NO;
}

/*
 * No HDR photographs: with scheme 2 the still image pipeline put a BWHDRNode before the noise reduction wherever
 * the format says HDR (N104's do), and the node's sample buffer processor is the iPhone's, which is not here:
 * -[BWHDRNode _setupSampleBufferProcessor] read through NULL when the graph went live, and cameracaptured died of
 * it at every start of the camera (SIGSEGV, far 8; logs/092322-run.log in hakios-sm7325). A bracket of exposures
 * has nothing to fuse it here anyway. (The pipeline's configuration takes it with a direct setter, -setHdrSupported:,
 * which the runtime does not see: the format's answer is where it comes from.)
 */
static BOOL
no_hdr(__unused id self, __unused SEL selector)
{
	static bool said;

	if (!said) {
		said = true;
		say("hakios: cameracaptured: no HDR photographs (no HDR processor here)\n");
	}
	return NO;
}

/* A photograph's noise reduction (BWGNRNode) is the iPhone's and never hands the picture back: passed by */
static void
gnr_render(id self, __unused SEL selector, void *sample_buffer, __unused id input)
{
	id output = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("output"));

	if (output != nil) {
		((void (*)(id, SEL, void *))objc_msgSend)(output, sel_registerName("emitSampleBuffer:"), sample_buffer);
	}
}

/* No sample buffer at all (the silent audio source's) is not passed on: nodes take it into arrays and abort */
typedef void (*emit_fn)(id, SEL, void *);
static emit_fn original_emit;

static void
emit_sample_buffer(id self, SEL selector, void *sample_buffer)
{
	if (sample_buffer != NULL) {
		original_emit(self, selector, sample_buffer);
	}
}

/* The portrait filters' prewarming: nobody takes a portrait here */
static void
no_prewarm(__unused id self, __unused SEL selector, __unused unsigned version, __unused BOOL styles)
{
}

/*
 * The photograph's encoder: HEIC is HEVC, and VideoToolbox here has only the iPhone's hardware HEVC encoders.
 * Apple's software codec (VCPHEVC.videocodec) has an encoder its own registration leaves out; it is
 * registered here, as the codec registers its decoder. In QEMU a video's pictures go to the computer instead
 * (video_encoder.c).
 */
void *hakios_video_encoder(void *create);        /* video_encoder.c */

static void
register_hevc_encoder(void)
{
	void *codec = dlopen("/System/Library/VideoCodecs/VCPHEVC.videocodec", RTLD_NOW | RTLD_LOCAL);
	void *vt = dlopen("/System/Library/Frameworks/VideoToolbox.framework/VideoToolbox", RTLD_NOW | RTLD_GLOBAL);
	void *create = codec != NULL ? dlsym(codec, "HEVCVideoEncoder_CreateInstance") : NULL;
	int (*register_encoder)(uint32_t, CFDictionaryRef, void *) = vt != NULL ? dlsym(vt, "VTRegisterVideoEncoderWithInfo") : NULL;
	CFStringRef *id_key = vt != NULL ? dlsym(vt, "kVTVideoEncoderList_EncoderID") : NULL;
	CFStringRef *name_key = vt != NULL ? dlsym(vt, "kVTVideoEncoderList_EncoderName") : NULL;
	CFStringRef *hardware_key = vt != NULL ? dlsym(vt, "kVTVideoEncoderList_IsHardwareAccelerated") : NULL;

	if (create == NULL || register_encoder == NULL || id_key == NULL || name_key == NULL || hardware_key == NULL) {
		say("hakios: cameracaptured: no software HEVC encoder to register\n");
		return;
	}
	const void *keys[] = { *id_key, *name_key, *hardware_key };
	const void *values[] = { CFSTR("com.apple.videotoolbox.videoencoder.hevc.vcp"), CFSTR("HEVC (VCPHEVC, software)"),
		kCFBooleanFalse };
	CFDictionaryRef info = CFDictionaryCreate(NULL, keys, values, 3, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	int status = register_encoder('hvc1', info, hakios_video_encoder(create));

	CFRelease(info);
	say("hakios: cameracaptured: the software HEVC encoder registered for 'hvc1' (%d)\n", status);
}

static bool
replace_class_method(const char *class_name, const char *selector, const char *types, IMP with, IMP *original)
{
	Class cls = objc_getClass(class_name);
	Method m = cls ? class_getClassMethod(cls, sel_registerName(selector)) : NULL;

	if (!types_are(m, types)) {
		say("hakios: cameracaptured: no +[%s %s] of type %s: left alone\n", class_name, selector, types);
		return false;
	}
	if (original != NULL) {
		*original = method_getImplementation(m);
	}
	method_setImplementation(m, with);
	return true;
}

static void
camera_init(void)
{
	IMP was;

	if (!replace_class_method("BWFigCaptureDeviceVendor", "sharedCaptureDeviceVendorWithDefaultDeviceCreateFunction:",
	    "@@:^?", (IMP)vendor_factory, &was)) {
		say("hakios: cameracaptured: the camera is left alone\n");
		return;
	}
	original_factory = (factory_fn)was;
	replace("FigVideoCaptureConnectionConfiguration", "videoStabilizationMethod", "i@:", (IMP)no_stabilization, NULL);
	replace("FigVideoCaptureConnectionConfiguration", "videoStabilizationType", "i@:", (IMP)no_stabilization, NULL);
	if (replace("BWAudioSourceNode", "start:", "B@:^@", (IMP)audio_source_start, &was)) {
		original_audio_start = (start_fn)was;
	}
	if (replace("FigCaptureStillImageSettings", "qualityPrioritization", "i@:", (IMP)quality_prioritization, &was)) {
		original_quality = (int_getter)was;
	}
	if (objc_getClass("FigCaptureSourceAttributes") != NULL) {
		if (replace("FigCaptureSourceAttributes", "stillImageNoiseReductionAndFusionScheme", "i@:", (IMP)fusion_scheme, &was)) {
			original_scheme = (int_getter)was;
		}
	} else if (replace("FigCaptureSourceBacking", "initWithMediaType:attributes:cachedProperties:formats:missingFormatNames:"
	    "synchronizedStreamUniqueIDs:unsynchronizedStreamUniqueIDs:", "@@:I@@@@@@", (IMP)source_backing_init, &was)) {
		original_backing_init = (backing_init_fn)was;
	}
	replace("FigCaptureSourceVideoFormat", "usesPacked10BitFirmwareStillImageOutputPixelFormat", "B@:",
	    (IMP)no_packed_stills, NULL);
	replace("FigCaptureSourceVideoFormat", "isHDRSupported", "B@:", (IMP)no_hdr, NULL);
	replace("BWGNRNode", "renderSampleBuffer:forInput:", "v@:^{}@", (IMP)gnr_render, NULL);
	/*
	 * The preview stitcher joins the wide camera's preview with the ultra wide's (the frame's outside); there is
	 * one camera here, and its Core Image kernels (BWPreviewStitcherNodeCoreImageArchive's, compiled anew by
	 * our Metal compiler) gave pictures of zeros: the preview's frames were displayed (BWImageQueueSinkNode, about
	 * 8 a second) and every one of them was black, green where the zoom button's glass took its colour. The wide
	 * camera's buffer is passed on as it is; the Preview Scaler after it makes it the preview's size. (The virtual
	 * camera's is put in its place on the screen first: stitcher_render().)
	 */
	replace("BWPreviewStitcherNode", "renderSampleBuffer:forInput:", "v@:^{}@", (IMP)stitcher_render, NULL);
	if (replace("BWNodeOutput", "emitSampleBuffer:", "v@:^{}", (IMP)emit_sample_buffer, &was)) {
		original_emit = (emit_fn)was;
	}
	replace_class_method("BWCoreImageFilterRenderer", "prewarmPortraitFilterVersion:semanticStyleFilters:", "v@:IB",
	    (IMP)no_prewarm, NULL);
	preview_path();
	live_photo_path();
	photograph_path();
	register_hevc_encoder();
	say("hakios: cameracaptured: the camera is the kernel's (/dev/hakios-camera)\n");
}

/*
 * The Preview Scaler (a BWPixelTransferNode of the preview sink, crop mode 1) crops each buffer to the rect in its
 * metadata ("FinalCropRect"), which the preview stitcher wrote NaN (its camera information has no base zoom factor
 * here): the transfer from a NaN rect is -21774 and the preview stays dark. In crop mode 0 the node takes the whole
 * buffer: the preview is the camera's picture as it is, its overscan included, but a picture.
 */
typedef void (*crop_mode_fn)(id, SEL, int);
static crop_mode_fn original_set_crop_mode;

/*
 * The stitcher, passed by (below), also turned the camera's landscape buffer (4032x3024) into the preview's
 * portrait (828x1792), by the rotation the graph gives it (setRotationDegrees:). Passed by, the Preview Scaler
 * scaled the landscape buffer into the portrait one and wrote only bands of it: the rest of each frame stayed the
 * YCbCr black of an unwritten buffer (logs/054046-run.log, fb_yuv's profile). The rotation is handed to the
 * Preview Scaler instead.
 */
typedef void (*rotation_fn)(id, SEL, int);
static rotation_fn original_stitcher_rotation;
static int stitcher_rotation = -1;

static void
stitcher_set_rotation(id self, SEL sel, int degrees)
{
	stitcher_rotation = degrees;
	original_stitcher_rotation(self, sel, degrees);
}

/*
 * iOS's preview is as large as the screen: the photograph's picture in its middle, and round it what the ultra wide
 * camera sees, which Camera.app covers where it is not to be seen. The stitcher puts the two together. With the stitcher
 * passed by, the Preview Scaler made the picture itself as large as the screen: 1.6 times too high (a circle was an
 * egg). Here the virtual camera's picture is scaled to the screen's width and put where the graph told the stitcher the
 * picture's middle is; the rest is black. The Preview Scaler then only turns the buffer.
 */
extern bool hakios_camera_gives_pictures;               /* camera_device.c: the frames are the virtual camera's */
static pthread_mutex_t place_lock = PTHREAD_MUTEX_INITIALIZER;
static CVPixelBufferPoolRef place_pool;
static struct direct_place place_of_pool;
static OSType format_of_pool;

static bool
ivar_read(id self, const char *name, const char *type, void *value, size_t size)
{
	Ivar v = class_getInstanceVariable(object_getClass(self), name);
	const char *is = v != NULL ? ivar_getTypeEncoding(v) : NULL;

	if (is == NULL || strncmp(is, type, strlen(type)) != 0) {
		return false;
	}
	memcpy(value, (const char *)self + ivar_getOffset(v), size);
	return true;
}

static CVPixelBufferPoolRef
picture_pool(int width, int height, OSType format)
{
	CFMutableDictionaryRef want = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks), surface = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	int numbers[3] = { width, height, (int)format };
	CFStringRef keys[3] = { kCVPixelBufferWidthKey, kCVPixelBufferHeightKey, kCVPixelBufferPixelFormatTypeKey };
	CVPixelBufferPoolRef pool = NULL;

	for (int i = 0; i < 3; i++) {
		CFNumberRef n = CFNumberCreate(NULL, kCFNumberIntType, &numbers[i]);

		CFDictionarySetValue(want, keys[i], n);
		CFRelease(n);
	}
	CFDictionarySetValue(want, kCVPixelBufferIOSurfacePropertiesKey, surface);
	(void)CVPixelBufferPoolCreate(NULL, NULL, want, &pool);
	CFRelease(surface);
	CFRelease(want);
	return pool;
}

static CVPixelBufferRef
place_buffer(const struct direct_place *p, OSType format)
{
	CVPixelBufferRef made = NULL;

	if (place_pool == NULL || memcmp(p, &place_of_pool, sizeof(*p)) != 0 || format != format_of_pool) {
		CVPixelBufferPoolRelease(place_pool);
		place_pool = picture_pool((int)p->canvas_width, (int)p->canvas_height, format);
		place_of_pool = *p;
		format_of_pool = format;
	}
	if (place_pool != NULL) {
		(void)CVPixelBufferPoolCreatePixelBuffer(NULL, place_pool, &made);
	}
	return made;
}

/* the picture FROM in its place in TO, black before and after it */
static void
place_picture(CVPixelBufferRef from, CVPixelBufferRef to, const struct direct_place *p, bool video_range)
{
	struct direct_picture f = {
		.y = CVPixelBufferGetBaseAddressOfPlane(from, 0), .uv = CVPixelBufferGetBaseAddressOfPlane(from, 1),
		.y_stride = CVPixelBufferGetBytesPerRowOfPlane(from, 0), .uv_stride = CVPixelBufferGetBytesPerRowOfPlane(from, 1),
		.width = (uint32_t)CVPixelBufferGetWidth(from), .height = (uint32_t)CVPixelBufferGetHeight(from),
	};
	uint8_t *y = CVPixelBufferGetBaseAddressOfPlane(to, 0), *uv = CVPixelBufferGetBaseAddressOfPlane(to, 1);
	size_t y_stride = CVPixelBufferGetBytesPerRowOfPlane(to, 0), uv_stride = CVPixelBufferGetBytesPerRowOfPlane(to, 1);
	uint32_t right = p->left + p->picture_width, after = p->canvas_width - right;

	for (uint32_t r = 0; r < p->canvas_height; r++) {
		memset(y + r * y_stride, video_range ? 16 : 0, p->left);
		memset(y + r * y_stride + right, video_range ? 16 : 0, after);
		if (r % 2 == 0) {
			memset(uv + r / 2 * uv_stride, 128, p->left);
			memset(uv + r / 2 * uv_stride + right, 128, after);
		}
	}
	/* (the values are the source's range already: nothing to convert) */
	direct_scale(&f, 1, y + p->left, y_stride, uv + p->left, uv_stride, p->picture_width, p->canvas_height, 0, p->canvas_height,
	    false, false);
}

/* a sample buffer of BUFFER with all that is known of SAMPLE, or NULL */
static CMSampleBufferRef
sample_with_buffer(CMSampleBufferRef sample, CVPixelBufferRef buffer)
{
	CMVideoFormatDescriptionRef format = NULL;
	CMSampleTimingInfo timing;
	CMSampleBufferRef made = NULL;
	CVPixelBufferRef was = CMSampleBufferGetImageBuffer(sample);

	CVBufferPropagateAttachments(was, buffer);
	if (CMSampleBufferGetSampleTimingInfo(sample, 0, &timing) != 0 ||
	    CMVideoFormatDescriptionCreateForImageBuffer(NULL, buffer, &format) != 0) {
		return NULL;
	}
	if (CMSampleBufferCreateReadyWithImageBuffer(NULL, buffer, format, &timing, &made) == 0) {
		static const CMAttachmentMode modes[2] = { kCMAttachmentMode_ShouldNotPropagate, kCMAttachmentMode_ShouldPropagate };

		for (int i = 0; i < 2; i++) {
			CFDictionaryRef all = CMCopyDictionaryOfAttachments(NULL, sample, modes[i]);

			if (all != NULL) {
				CMSetAttachments(made, all, modes[i]);
				CFRelease(all);
			}
		}
	}
	CFRelease(format);
	return made;
}

static CMSampleBufferRef
placed_sample(id stitcher, CMSampleBufferRef sample)
{
	static int told;
	CVPixelBufferRef from = CMSampleBufferGetImageBuffer(sample), to;
	OSType format = from != NULL ? CVPixelBufferGetPixelFormatType(from) : 0;
	bool video_range = format == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
	struct direct_place p;
	int out[2] = { 0, 0 };
	double centre[2] = { 0.5, 0.5 };
	CMSampleBufferRef made = NULL;

	if (!video_range && format != kCVPixelFormatType_420YpCbCr8BiPlanarFullRange) {
		return NULL;
	}
	if (!ivar_read(stitcher, "_outputDimensions", "{?=\"width\"i\"height\"i}", out, sizeof(out)) &&
	    !ivar_read(stitcher, "_outputDimensions", "{?=ii}", out, sizeof(out))) {
		return NULL;
	}
	(void)ivar_read(stitcher, "_primaryCaptureRectCenter", "{CGPoint=", centre, sizeof(centre));
	if (out[0] <= 0 || out[1] <= 0 || !direct_place((uint32_t)CVPixelBufferGetWidth(from), (uint32_t)CVPixelBufferGetHeight(from),
	    (uint32_t)out[0], (uint32_t)out[1], centre[0], stitcher_rotation >= 0 ? stitcher_rotation : 90, &p)) {
		return NULL;
	}
	to = place_buffer(&p, format);
	if (to == NULL) {
		return NULL;
	}
	if (CVPixelBufferLockBaseAddress(from, kCVPixelBufferLock_ReadOnly) == 0) {
		if (CVPixelBufferLockBaseAddress(to, 0) == 0) {
			place_picture(from, to, &p, video_range);
			CVPixelBufferUnlockBaseAddress(to, 0);
			made = sample_with_buffer(sample, to);
		}
		CVPixelBufferUnlockBaseAddress(from, kCVPixelBufferLock_ReadOnly);
	}
	if (told < 4 && made != NULL) {
		told++;
		say("hakios: cameracaptured: the preview's picture is %u of %u wide from %u (screen %dx%d, middle at %.3f, %.3f, turned %d)\n",
		    p.picture_width, p.canvas_width, p.left, out[0], out[1], centre[0], centre[1], stitcher_rotation);
	}
	CVPixelBufferRelease(to);
	return made;
}

static void
stitcher_render(id self, SEL selector, void *sample_buffer, id input)
{
	CMSampleBufferRef placed = NULL;

	if (sample_buffer != NULL && hakios_camera_gives_pictures) {
		pthread_mutex_lock(&place_lock);
		placed = placed_sample(self, sample_buffer);
		pthread_mutex_unlock(&place_lock);
	}
	gnr_render(self, selector, placed != NULL ? placed : sample_buffer, input);
	if (placed != NULL) {
		CFRelease(placed);
	}
}

/*
 * A Live Photo's movie begins before the photograph is asked for: BWIrisStagingNode keeps the last seconds' pictures, each
 * as a JPEG of the phone's own encoder ("RequireHardwareCodec"), and BWPhotoDecompressorNode makes pictures of them again.
 * There is no such encoder here (-16994 for every picture): nothing was kept, the node was never "ready to receive
 * requests", and the photograph waited for its movie and was not saved. A copy of the picture is kept instead.
 */
enum { KEPT_MOST = 240 };               /* pictures: what is kept, and on its way to the encoder */
static pthread_mutex_t kept_lock = PTHREAD_MUTEX_INITIALIZER;
static CVPixelBufferPoolRef kept_pool;
static size_t kept_width, kept_height;
static OSType kept_format;

static CVPixelBufferRef
kept_buffer(size_t width, size_t height, OSType format)
{
	static CFDictionaryRef limit;
	CVPixelBufferRef made = NULL;

	pthread_mutex_lock(&kept_lock);
	if (limit == NULL) {
		int most = KEPT_MOST;
		CFNumberRef n = CFNumberCreate(NULL, kCFNumberIntType, &most);
		const void *key = kCVPixelBufferPoolAllocationThresholdKey, *value = n;

		limit = CFDictionaryCreate(NULL, &key, &value, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
		CFRelease(n);
	}
	if (kept_pool == NULL || width != kept_width || height != kept_height || format != kept_format) {
		CVPixelBufferPoolRelease(kept_pool);
		kept_pool = picture_pool((int)width, (int)height, format);
		kept_width = width;
		kept_height = height;
		kept_format = format;
		say("hakios: cameracaptured: a Live Photo's pictures, %zux%zu, are kept as they are (no JPEG encoder here)\n", width, height);
	}
	if (kept_pool != NULL) {
		(void)CVPixelBufferPoolCreatePixelBufferWithAuxAttributes(NULL, kept_pool, limit, &made);
	}
	pthread_mutex_unlock(&kept_lock);
	return made;
}

/* the picture itself, planes and all, of FROM in TO, a buffer of the same size and format */
static bool
copy_picture(CVPixelBufferRef from, CVPixelBufferRef to)
{
	size_t planes = CVPixelBufferGetPlaneCount(from);

	if (planes == 0 || planes != CVPixelBufferGetPlaneCount(to) ||
	    CVPixelBufferLockBaseAddress(from, kCVPixelBufferLock_ReadOnly) != 0) {
		return false;
	}
	if (CVPixelBufferLockBaseAddress(to, 0) != 0) {
		CVPixelBufferUnlockBaseAddress(from, kCVPixelBufferLock_ReadOnly);
		return false;
	}
	for (size_t p = 0; p < planes; p++) {
		const uint8_t *in = CVPixelBufferGetBaseAddressOfPlane(from, p);
		uint8_t *out = CVPixelBufferGetBaseAddressOfPlane(to, p);
		size_t in_row = CVPixelBufferGetBytesPerRowOfPlane(from, p), out_row = CVPixelBufferGetBytesPerRowOfPlane(to, p);
		size_t rows = CVPixelBufferGetHeightOfPlane(from, p), row = in_row < out_row ? in_row : out_row;

		for (size_t r = 0; r < rows; r++) {
			memcpy(out + r * out_row, in + r * in_row, row);
		}
	}
	CVPixelBufferUnlockBaseAddress(to, 0);
	CVPixelBufferUnlockBaseAddress(from, kCVPixelBufferLock_ReadOnly);
	return true;
}

static CMSampleBufferRef
keep_sample(__unused id self, __unused SEL selector, CMSampleBufferRef sample)
{
	CVPixelBufferRef from = sample != NULL ? CMSampleBufferGetImageBuffer(sample) : NULL, to;
	CMSampleBufferRef made = NULL;

	if (from == NULL) {
		return NULL;
	}
	to = kept_buffer(CVPixelBufferGetWidth(from), CVPixelBufferGetHeight(from), CVPixelBufferGetPixelFormatType(from));
	if (to != NULL && copy_picture(from, to)) {
		made = sample_with_buffer(sample, to);
	}
	CVPixelBufferRelease(to);
	return made;
}

typedef void (*render_fn)(id, SEL, void *, id);
static render_fn original_decompressor;

static void
kept_render(id self, SEL selector, void *sample_buffer, id input)
{
	if (sample_buffer != NULL && CMSampleBufferGetImageBuffer(sample_buffer) != NULL) {
		gnr_render(self, selector, sample_buffer, input);
	} else {
		original_decompressor(self, selector, sample_buffer, input);
	}
}

/*
 * A photograph (HEIC) is cut into tiles for the phone's tile encoder, which CMPhoto takes to be there on every device: there
 * is none here, and each photograph ended with -17102. CMPhoto has an option to have the picture encoded by an ordinary
 * encoder, the one registered above. The thumbnail in the file has options of its own, inside the picture's: it is made in
 * the background, and when it fails the whole photograph does, at the next step.
 */
static CFDictionaryRef
whole_picture(id options)
{
	CFStringRef *hardware = dlsym(RTLD_DEFAULT, "kCMPhotoCompressionOption_RequireHardwareCodec");
	CFStringRef *thumbnail = dlsym(RTLD_DEFAULT, "kCMPhotoCompressionOption_IncludeThumbnailWithOptions");
	CFMutableDictionaryRef all = options != nil && CFGetTypeID((CFTypeRef)options) == CFDictionaryGetTypeID() ?
	    CFDictionaryCreateMutableCopy(NULL, 0, (CFDictionaryRef)options) :
	    CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	CFTypeRef small = thumbnail != NULL ? CFDictionaryGetValue(all, *thumbnail) : NULL;

	CFDictionarySetValue(all, CFSTR("UseVTCompression"), kCFBooleanTrue);
	if (hardware != NULL) {
		CFDictionaryRemoveValue(all, *hardware);
	}
	if (small != NULL && CFGetTypeID(small) == CFDictionaryGetTypeID()) {
		CFDictionaryRef its = whole_picture((id)small);

		CFDictionarySetValue(all, *thumbnail, its);
		CFRelease(its);
	}
	return all;
}

typedef int (*main_image_fn)(id, SEL, void *, id, id, long long *);
typedef int (*aux_image_fn)(id, SEL, void *, int, void *, id, long long, long long *);
typedef int (*thumbnail_fn)(id, SEL, void *, id, long long);
static main_image_fn original_main_image;
static aux_image_fn original_aux_image;
static thumbnail_fn original_thumbnail;

static int
add_main_image(id self, SEL selector, void *picture, id metadata, id options, long long *handle)
{
	CFDictionaryRef whole = whole_picture(options);
	int status = original_main_image(self, selector, picture, metadata, (id)whole, handle);

	CFRelease(whole);
	return status;
}

static int
add_aux_image(id self, SEL selector, void *picture, int type, void *metadata, id options, long long parent, long long *handle)
{
	CFDictionaryRef whole = whole_picture(options);
	int status = original_aux_image(self, selector, picture, type, metadata, (id)whole, parent, handle);

	CFRelease(whole);
	return status;
}

static int
add_thumbnail(id self, SEL selector, void *picture, id options, long long parent)
{
	CFDictionaryRef whole = whole_picture(options);
	int status = original_thumbnail(self, selector, picture, (id)whole, parent);

	CFRelease(whole);
	return status;
}

static void
photograph_path(void)
{
	IMP was;

	if (replace("BWCMPhotoEncoderManager", "addMainImage:metadata:options:imageHandleOut:", "i@:^{}@@^q", (IMP)add_main_image,
	    &was)) {
		original_main_image = (main_image_fn)was;
	}
	if (replace("BWCMPhotoEncoderManager", "addAuxImage:type:auxImageMetadata:options:parentImageHandle:auxImageHandleOut:",
	    "i@:^{}i^{}@q^q", (IMP)add_aux_image, &was)) {
		original_aux_image = (aux_image_fn)was;
	}
	if (replace("BWCMPhotoEncoderManager", "addThumbnailImage:options:parentImageHandle:", "i@:^{}@q", (IMP)add_thumbnail,
	    &was)) {
		original_thumbnail = (thumbnail_fn)was;
	}
}

static void
live_photo_path(void)
{
	IMP was;

	/* (the one without the other would give a decompressor pictures, or a movie JPEGs) */
	if (replace("BWPhotoDecompressorNode", "renderSampleBuffer:forInput:", "v@:^{}@", (IMP)kept_render, &was)) {
		original_decompressor = (render_fn)was;
		replace("BWIntermediateJPEGCompressor", "newJPEGSampleBufferFromUncompressedSampleBuffer:", "^{}@:^{}",
		    (IMP)keep_sample, NULL);
	}
}

static void
set_crop_mode(id self, SEL sel, int mode)
{
	static int told;
	id name = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("name"));

	if (mode == 1 && !told) {
		told = 1;
		say("hakios: cameracaptured: a pixel transfer's crop mode 1 (the buffer's FinalCropRect) taken as 0\n");
	}
	original_set_crop_mode(self, sel, mode == 1 ? 0 : mode);
	/* (a movie's, "Movie File Zoomer", is not turned: the file says how it was held) */
	if (mode == 1 && name != nil && CFEqual((CFStringRef)name, CFSTR("Preview Scaler"))) {
		SEL rotate = sel_registerName("setRotationDegrees:");
		int degrees = stitcher_rotation >= 0 ? stitcher_rotation : 90;

		if (class_respondsToSelector(object_getClass(self), rotate)) {
			((void (*)(id, SEL, int))objc_msgSend)(self, rotate, degrees);
			say("hakios: cameracaptured: the Preview Scaler turns the camera's buffer by %d degrees (the stitcher's, which is "
			    "passed by%s)\n", degrees, stitcher_rotation >= 0 ? "" : "; none given yet: 90");
		} else {
			say("hakios: cameracaptured: the Preview Scaler has no setRotationDegrees: the preview stays unturned\n");
		}
	}
}

static void
preview_path(void)
{
	IMP crop, rotation;

	if (replace("BWPreviewStitcherNode", "setRotationDegrees:", "v@:i", (IMP)stitcher_set_rotation, &rotation)) {
		original_stitcher_rotation = (rotation_fn)rotation;
	}

	if (replace("BWPixelTransferNode", "setCropMode:", "v@:i", (IMP)set_crop_mode, &crop)) {
		original_set_crop_mode = (crop_mode_fn)crop;
	}
}

/* CMCapture may come after this library: the methods are replaced once its classes are there */
static void
image_added(__unused const struct mach_header *header, __unused intptr_t slide)
{
	static bool done;

	/* (iOS 26 has no FigFlashlightLocal: flashlight_init() says so, and the camera needs only the vendor) */
	if (done || objc_getClass("BWFigCaptureDeviceVendor") == NULL) {
		return;
	}
	done = true;
	if (torch >= 0) {
		flashlight_init();
	}
	if (camera) {
		camera_init();
	}
}

__attribute__((constructor)) static void
capture_init(void)
{
	torch = open("/dev/hakios-torch", O_WRONLY);
	camera = access("/dev/hakios-camera", F_OK) == 0;
	if (torch < 0 && !camera) {
		return;                 /* neither a flashlight (torch=3) nor a camera (cam=5, camera_virtual=1): Apple's code */
	}
	_dyld_register_func_for_add_image(image_added);
}
