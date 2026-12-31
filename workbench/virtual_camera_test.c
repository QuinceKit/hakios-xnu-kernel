/*
 * The virtual camera's driver (drivers/board/virtual_camera.c), run as a host program, and the checks of the
 * memory it shares with the host's program (include/board/virtual_camera.h). The test is that program: what it writes
 * there may be right, wrong, or nothing at all, and /dev/hakios-camera is to give frames all the same.
 *
 *   virtual_camera_test SCENARIO      one scenario a process: the driver keeps its state in statics
 */
#include <unistd.h>

#include "fakekernel.h"

#pragma GCC diagnostic ignored "-Wformat"
#define KERNEL 1
#include "board/board.c"
#include "board/virtual_camera.c"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

#define DEVICE  "hakios-camera"
#define W       64u
#define H       48u
#define S       80u
#define BYTES   (S * H * 3 / 2)

static uint8_t *window;                 /* the camera's part, on the heap: the sanitizer sees a byte read past it */
static struct hakios_vcam *host;        /* its words */
static uint32_t screen_says[4] = { 828 * 4, 1792, 0x10000, 0x1000000 };

void *
HakiosHostWindowEnd(uint32_t bytes, uint32_t screen[4])
{
	CHECK(bytes == HAKIOS_VCAM_BYTES, "%u bytes asked for", bytes);
	memcpy(screen, screen_says, sizeof(screen_says));
	return window;
}

static const struct hakios_vcam good = { .magic = HAKIOS_VCAM_MAGIC, .version = HAKIOS_VCAM_VERSION, .width = W, .height = H,
	.stride = S, .format = HAKIOS_VCAM_NV12, .buffers = 3, .offset = { 0x1000, 0x4000, 0x8000 } };

static void
start(bool shared_memory)
{
	board = "qemu-virt";
	boot_args = "camera_virtual=1";
	if (shared_memory) {
		window = calloc(1, HAKIOS_VCAM_BYTES);
		host = (struct hakios_vcam *)(void *)window;
	}
	hakios_virtual_camera_init();
	CHECK(fake_dev_open(DEVICE, 0) == 0, "opened");
}

/* a frame of one value, as the host's program gives it */
static void
give(uint8_t value)
{
	uint32_t next = (host->newest + 1) % host->buffers;

	memset(window + host->offset[next], value, BYTES);
	__atomic_store_n(&host->newest, next, __ATOMIC_RELEASE);
	__atomic_store_n(&host->sequence, host->sequence + 1, __ATOMIC_RELEASE);
}

static struct {
	struct hakios_camera_frame f;
	uint8_t data[1280 * 960 * 3 / 2 + 64];
} got;
static size_t got_bytes;

static int
take(size_t bytes)
{
	memset(&got, 0xee, sizeof(got));
	return fake_dev_pread(DEVICE, &got, bytes, 0, &got_bytes);
}

/* the newest frame is a dark one of WIDTH x HEIGHT */
static bool
dark(uint32_t width, uint32_t height)
{
	size_t y = (size_t)width * height;

	if (got.f.width != width || got.f.height != height || got.f.stride != width || got_bytes != sizeof(got.f) + y * 3 / 2) {
		return false;
	}
	for (size_t i = 0; i < y * 3 / 2; i++) {
		if (got.data[i] != (i < y ? 0 : 128)) {
			return false;
		}
	}
	return true;
}

/* ---- the header ------------------------------------------------------------------------------------------------ */

static void
hostile_headers(void)
{
	static const struct { const char *what; size_t at; uint32_t value; } bad[] = {
		{ "magic", offsetof(struct hakios_vcam, magic), 0 }, { "version", offsetof(struct hakios_vcam, version), 2 },
		{ "no width", offsetof(struct hakios_vcam, width), 0 }, { "odd width", offsetof(struct hakios_vcam, width), 63 },
		{ "width past the stride", offsetof(struct hakios_vcam, width), S + 2 },
		{ "huge width", offsetof(struct hakios_vcam, width), 0xfffffffe },
		{ "no height", offsetof(struct hakios_vcam, height), 0 }, { "odd height", offsetof(struct hakios_vcam, height), 47 },
		{ "height past the next buffer", offsetof(struct hakios_vcam, height), 200 },
		{ "huge height", offsetof(struct hakios_vcam, height), 0x80000000 },
		{ "no stride", offsetof(struct hakios_vcam, stride), 0 }, { "odd stride", offsetof(struct hakios_vcam, stride), 81 },
		{ "huge stride", offsetof(struct hakios_vcam, stride), 0xfffffff0 },
		{ "format", offsetof(struct hakios_vcam, format), 1 }, { "no buffers", offsetof(struct hakios_vcam, buffers), 0 },
		{ "one buffer", offsetof(struct hakios_vcam, buffers), 1 }, { "four buffers", offsetof(struct hakios_vcam, buffers), 4 },
		{ "newest", offsetof(struct hakios_vcam, newest), 3 }, { "newest far", offsetof(struct hakios_vcam, newest), ~0u },
		{ "a buffer over the words", offsetof(struct hakios_vcam, offset), 0 },
		{ "a buffer not aligned", offsetof(struct hakios_vcam, offset), 0x1004 },
		{ "a buffer past the end", offsetof(struct hakios_vcam, offset) + 8, HAKIOS_VCAM_BYTES - 64 },
		{ "a buffer far past it", offsetof(struct hakios_vcam, offset) + 8, 0xffffffc0 },
		{ "two buffers in one place", offsetof(struct hakios_vcam, offset) + 4, 0x1040 },
	};
	struct hakios_vcam c = good;

	CHECK(hakios_vcam_usable(&c, HAKIOS_VCAM_BYTES), "a good one");
	for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		c = good;
		memcpy((uint8_t *)&c + bad[i].at, &bad[i].value, 4);
		CHECK(!hakios_vcam_usable(&c, HAKIOS_VCAM_BYTES), "%s", bad[i].what);
	}
	/* a third buffer that is not used may say anything; the last byte of the part may be used, and no more */
	c = good;
	c.buffers = 2;
	c.offset[2] = ~0u;
	CHECK(hakios_vcam_usable(&c, HAKIOS_VCAM_BYTES), "two buffers");
	CHECK(hakios_vcam_usable(&c, 0x4000 + BYTES) && !hakios_vcam_usable(&c, 0x4000 + BYTES - 1), "to the last byte");
	/* the usual screen leaves room, a larger one does not, and no sum wraps */
	CHECK(hakios_vcam_room(828 * 4, 1792, 0x10000, 0x1000000), "828x1792");
	CHECK(hakios_vcam_room(0, 0, 0, 0), "no screen");
	CHECK(!hakios_vcam_room(1320 * 4, 2868, 0x10000, 0x1000000), "1320x2868");
	CHECK(!hakios_vcam_room(~0u, ~0u, 0, 0) && !hakios_vcam_room(4, 4, 0, ~0u) && !hakios_vcam_room(4, 4, ~0u, 0), "nonsense");
}

/* ---- the device ------------------------------------------------------------------------------------------------- */

static void
frames_of_the_host(void)
{
	start(true);
	*host = good;
	give(70);
	CHECK(take(sizeof(got.f)) == 0 && got_bytes == sizeof(got.f), "the header alone");
	CHECK(memcmp(got.f.magic, HAKIOS_CAMERA_MAGIC, 8) == 0 && got.f.header_bytes == sizeof(got.f) && got.f.width == W &&
	    got.f.height == H && got.f.stride == S && got.f.format == HAKIOS_CAMERA_FORMAT_NV12 && got.f.gain_unity != 0 &&
	    got.f.darwin_back == 0 && got.f.darwin_front == 1, "%ux%u, stride %u", got.f.width, got.f.height, got.f.stride);
	CHECK(host->in_use == 0, "a look at the header is no use of the camera");
	CHECK(take(sizeof(got.f) + BYTES) == 0 && got_bytes == sizeof(got.f) + BYTES, "a frame: %zu bytes", got_bytes);
	CHECK(got.data[0] == 70 && got.data[BYTES - 1] == 70 && got.data[BYTES] == 0xee, "its bytes, and no more");
	CHECK(host->in_use == 1, "in use");
	uint32_t was = host->beat;
	uint64_t sequence = got.f.sequence;

	give(71);
	CHECK(take(sizeof(got.f) + BYTES) == 0 && got.data[0] == 71 && got.f.sequence == sequence + 1, "the next one: %u", got.data[0]);
	CHECK(host->beat != was, "the guest's word moves");
	CHECK(take(sizeof(got.f) + BYTES) == 0 && got.data[0] == 71, "nothing new: the newest again");
	CHECK(fake_dev_close(DEVICE) == 0 && host->in_use == 0, "closed: not in use");
}

static void
dark_without_a_host(void)
{
	size_t whole = sizeof(got.f) + 1280 * 960 * 3 / 2;

	start(false);
	CHECK(take(whole) == 0 && dark(1280, 960), "no shared memory: %ux%u, %zu bytes", got.f.width, got.f.height, got_bytes);
}

/* the host's program not started, started, wrong for a while, silent, gone */
static void
host_comes_and_goes(void)
{
	size_t whole = sizeof(got.f) + 1280 * 960 * 3 / 2, small = sizeof(got.f) + W * H * 3 / 2;

	start(true);
	CHECK(take(whole) == 0 && dark(1280, 960), "not started");
	CHECK(host->in_use == 1, "it is told that the camera is used");
	*host = good;
	give(50);
	CHECK(take(whole) == 0 && got.f.width == W && got_bytes == sizeof(got.f) + BYTES && got.data[0] == 50, "started: a short read");
	host->offset[host->newest] = 0xffffffc0;
	CHECK(take(small) == 0 && dark(W, H), "a buffer outside: dark, in the shape there was");
	host->offset[host->newest] = good.offset[host->newest];
	CHECK(take(sizeof(got.f) + BYTES) == 0 && got.data[0] == 50, "right again");
	usleep((QUIET_MS + 100) * 1000);
	CHECK(take(small) == 0 && dark(W, H), "silent: dark");
	give(51);
	CHECK(take(sizeof(got.f) + BYTES) == 0 && got.data[0] == 51, "back");
	host->magic = 0;
	CHECK(take(small) == 0 && dark(W, H), "gone: dark");
}

/* a reader that stops reading: the host is told so, or its webcam would stay on */
static void
not_in_use_without_reads(void)
{
	start(true);
	*host = good;
	give(1);
	CHECK(take(sizeof(got.f) + BYTES) == 0 && host->in_use == 1, "in use");
	for (int i = 0; i < 200 && __atomic_load_n(&host->in_use, __ATOMIC_ACQUIRE) != 0; i++) {
		usleep(20000);
	}
	CHECK(host->in_use == 0, "not in use a second or so later");
	CHECK(take(sizeof(got.f) + BYTES) == 0 && host->in_use == 1, "in use again");
}

/* a reader busy with each frame for longer than a frame lasts is not held up as well; a quick one gets no more than there are */
static void
slow_reader(void)
{
	uint64_t began;

	start(true);
	*host = good;
	give(1);
	CHECK(take(sizeof(got.f) + BYTES) == 0, "a first frame");
	usleep(FRAME_MS * 1000);
	give(2);
	began = now_ms();
	CHECK(take(sizeof(got.f) + BYTES) == 0 && got.data[0] == 2 && now_ms() - began < FRAME_MS / 2, "the next at once, not after %u ms",
	    (unsigned)(now_ms() - began));
	give(3);
	began = now_ms();
	CHECK(take(sizeof(got.f) + BYTES) == 0 && got.data[0] == 3 && now_ms() - began >= FRAME_MS / 2 - 1, "too soon: after %u ms",
	    (unsigned)(now_ms() - began));
}

static void
commands(void)
{
	struct hakios_camera_command c = { .command = HAKIOS_CAMERA_SENSOR, .a = 1, .b = ~0u };

	start(true);
	CHECK(fake_dev_write(DEVICE, &c, sizeof(c)) == 0 && take(sizeof(got.f)) == 0 && got.f.sensor == 1, "the front camera");
	c.a = 2;
	CHECK(fake_dev_write(DEVICE, &c, sizeof(c)) == EINVAL && take(sizeof(got.f)) == 0 && got.f.sensor == 1, "there is no third");
	c.command = HAKIOS_CAMERA_EXPOSURE;
	CHECK(fake_dev_write(DEVICE, &c, sizeof(c)) == 0, "an exposure is taken");
	c.command = HAKIOS_CAMERA_KEEP;
	CHECK(fake_dev_write(DEVICE, &c, sizeof(c)) == EINVAL && fake_dev_write(DEVICE, &c, 3) == EINVAL, "no other command");
	CHECK(take(sizeof(got.f) - 1) == EINVAL, "a buffer too small for the header");
}

/* a screen whose pictures reach into the camera's part: nothing is written there */
static void
screen_too_large(void)
{
	screen_says[1] = 3000;
	start(true);
	CHECK(take(sizeof(got.f) + 1280 * 960 * 3 / 2) == 0 && dark(1280, 960), "dark frames");
	CHECK(host->in_use == 0 && host->beat == 0, "the screen's memory is left alone");
}

static void
only_when_asked(void)
{
	board = "qemu-virt";
	boot_args = "camera_virtual=0";
	hakios_virtual_camera_init();
	CHECK(fake_dev_open(DEVICE, 0) == -1, "camera_virtual=0");
}

static void
not_on_a_phone(void)
{
	board = "phone-cmd";
	boot_args = "camera_virtual=1";
	hakios_virtual_camera_init();
	CHECK(fake_dev_open(DEVICE, 0) == -1, "a phone has cameras of its own");
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "hostile_headers", hostile_headers }, { "frames_of_the_host", frames_of_the_host },
		{ "dark_without_a_host", dark_without_a_host }, { "host_comes_and_goes", host_comes_and_goes },
		{ "not_in_use_without_reads", not_in_use_without_reads }, { "slow_reader", slow_reader }, { "commands", commands },
		{ "screen_too_large", screen_too_large }, { "only_when_asked", only_when_asked },
		{ "not_on_a_phone", not_on_a_phone },
	};

	if (argc < 2) {
		for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
			printf("%s\n", scenarios[i].name);
		}
		return 0;
	}
	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (strcmp(argv[1], scenarios[i].name) == 0) {
			/* the driver's own lines are not the test's result */
			if (freopen("/dev/null", "w", stdout) == NULL) {
				return 2;
			}
			scenarios[i].run();
			fprintf(stderr, "%-26s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	fprintf(stderr, "no scenario %s\n", argv[1]);
	return 2;
}
