/*
 * (popsicle, 2026-12-01) The moving picture on the GPU, in cameracaptured (see gpu_isp.h): the kernel of
 * gpu_isp_kernel.c (its metallib in gisp_metallib.h, made by work/gpuisp/mk-kernel.sh + the harness, and checked there
 * against camera_isp.c on the PC: every byte the same), run through the Metal device the daemon has (metal2vulkan).
 *
 * The frame is read by the worker straight into a Metal buffer's memory (gpu_isp_frame(): the buffer's contents): no
 * copy of the 12 MB, and the processor's own readers of it (the levels, the focus, a photograph) read it as before.
 * (Not newBufferWithBytesNoCopy on memory of our own: the phone's Turnip has no host-memory import, metal2vulkan refuses
 * it -- "no-copy buffer refused: HostMemory", all62 12-01; lavapipe on the PC has it.) The kernel writes a staging buffer; its lines are copied into the graph's pixel buffer.
 * Anything that fails -- no device, the library or the pipeline refused, a command buffer that does not complete --
 * says so once and the picture is the processor's again (camera_device.c's render_piece): never no picture.
 * /private/var/tmp/camera-cpu present at the stream's start: the processor's, for comparing.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <CoreVideo/CoreVideo.h>
#include <dispatch/dispatch.h>
#include <fcntl.h>
#include <mach/mach_time.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "camera_isp.h"
#include "gpu_isp.h"
#include "gpu_isp_internal.h"
#include "gisp_metallib.h"

typedef struct { unsigned long w, h, d; } mtl_size;

extern id MTLCreateSystemDefaultDevice(void);
extern void *objc_autoreleasePoolPush(void);
extern void objc_autoreleasePoolPop(void *);

#define PAGE            16384
#define MSG(ret, ...)   ((ret (*)(__VA_ARGS__))objc_msgSend)

#include <pthread.h>

/* (gpu_isp_frame() and gpu_isp_render(): the worker's, and the self-test's once at the start) */
static pthread_mutex_t gpu_lock = PTHREAD_MUTEX_INITIALIZER;

static struct {
	bool            tried, ok, off;
	unsigned        failures;
	id              device, pipeline, queue, params, out;
	size_t          out_len;
	/* the frame's memory, the GPU's view of it */
	uint8_t         *frame;
	size_t          frame_len;
	id              frame_buffer;
	uint64_t        frames, gpu_ns, copy_ns;
} G;

static void
told(const char *format, ...)
{
	char line[400];
	va_list ap;

	va_start(ap, format);
	vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	camera_say("gpu: %s", line);       /* (hakios_camera_say: "hakios: camera: gpu: ...") */
	/* (and on the console itself: before the camera's first stream the daemon's standard error is the Metal plug-in's
	 * pipe, which shows only its last line -- all62's self-test lines were lost there) */
	static int console = -2;

	if (console == -2) {
		console = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
	}
	if (console >= 0) {
		char out[440];
		int n = snprintf(out, sizeof(out), "hakios: camera: gpu: %s\n", line);

		(void)write(console, out, (size_t)(n < (int)sizeof(out) ? n : (int)sizeof(out) - 1));
	}
}

static void
error_text(id error, char *text, size_t size)
{
	id d = error != nil ? MSG(id, id, SEL)(error, sel_registerName("localizedDescription")) : nil;

	text[0] = 0;
	if (d == nil || !CFStringGetCString((CFStringRef)d, text, (CFIndex)size, kCFStringEncodingUTF8)) {
		snprintf(text, size, "%s", error != nil ? "(no description)" : "(no error)");
	}
}

static bool
setup(void)
{
	char text[256];
	id error = nil;

	G.tried = true;
	if (access("/private/var/tmp/camera-cpu", F_OK) == 0) {
		told("/private/var/tmp/camera-cpu: the processor makes the picture");
		return false;
	}
	G.device = MTLCreateSystemDefaultDevice();
	if (G.device == nil) {
		told("no Metal device here: the processor makes the picture");
		return false;
	}
	dispatch_data_t data = dispatch_data_create(gisp_metallib, sizeof(gisp_metallib), NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
	id library = MSG(id, id, SEL, dispatch_data_t, id *)(G.device, sel_registerName("newLibraryWithData:error:"), data, &error);

	if (library == nil) {
		error_text(error, text, sizeof(text));
		told("the kernel's library refused (%s): the processor makes the picture", text);
		return false;
	}
	id function = MSG(id, id, SEL, CFStringRef)(library, sel_registerName("newFunctionWithName:"), CFSTR("gisp"));

	if (function == nil) {
		told("no gisp in the kernel's library: the processor makes the picture");
		return false;
	}
	uint64_t began = mach_absolute_time();

	error = nil;
	G.pipeline = MSG(id, id, SEL, id, id *)(G.device, sel_registerName("newComputePipelineStateWithFunction:error:"), function, &error);
	if (G.pipeline == nil) {
		error_text(error, text, sizeof(text));
		told("the kernel's pipeline refused (%s): the processor makes the picture", text);
		return false;
	}
	G.queue = MSG(id, id, SEL)(G.device, sel_registerName("newCommandQueue"));
	G.params = MSG(id, id, SEL, unsigned long, unsigned long)(G.device, sel_registerName("newBufferWithLength:options:"),
	    sizeof(struct gisp_params), 0);
	if (G.queue == nil || G.params == nil) {
		told("no command queue or buffer: the processor makes the picture");
		return false;
	}
	mach_timebase_info_data_t tb;

	mach_timebase_info(&tb);
	told("the picture is made on the GPU (pipeline in %.0f ms)", (double)(mach_absolute_time() - began) * tb.numer / tb.denom / 1e6);
	return true;
}

static bool
ready(void)
{
	if (!G.tried) {
		G.ok = setup();
	}
	return G.ok && !G.off;
}

static uint8_t *frame_locked(size_t bytes);

uint8_t *
gpu_isp_frame(size_t bytes)
{
	pthread_mutex_lock(&gpu_lock);
	uint8_t *frame = frame_locked(bytes);
	pthread_mutex_unlock(&gpu_lock);
	return frame;
}

static uint8_t *
frame_locked(size_t bytes)
{
	size_t len = (bytes + PAGE - 1) / PAGE * PAGE;

	if (!ready()) {
		return NULL;
	}
	if (G.frame != NULL && G.frame_len >= len) {
		return G.frame;
	}
	if (G.frame_buffer != nil) {
		MSG(void, id, SEL)(G.frame_buffer, sel_registerName("release"));
		G.frame_buffer = nil;
	}
	G.frame = NULL;
	G.frame_len = 0;
	/* (MTLResourceStorageModeShared, the default: the processor and the GPU both see it) */
	G.frame_buffer = MSG(id, id, SEL, unsigned long, unsigned long)(G.device, sel_registerName("newBufferWithLength:options:"),
	    len, 0);
	G.frame = G.frame_buffer != nil ? MSG(uint8_t *, id, SEL)(G.frame_buffer, sel_registerName("contents")) : NULL;
	if (G.frame == NULL) {
		told("no Metal buffer of %zu for the frame: the processor makes the picture", len);
		if (G.frame_buffer != nil) {
			MSG(void, id, SEL)(G.frame_buffer, sel_registerName("release"));
			G.frame_buffer = nil;
		}
		G.off = true;
		return NULL;
	}
	G.frame_len = len;
	return G.frame;
}

bool
gpu_isp_owns(const uint8_t *frame)
{
	return frame != NULL && frame == G.frame;
}

static void
failed(const char *what)
{
	if (++G.failures >= 3) {
		G.off = true;
		told("%s (%u times): the processor makes the picture from now on", what, G.failures);
	} else {
		told("%s: this frame by the processor", what);
	}
}

static bool render_locked(const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *frame, CVPixelBufferRef pb,
    uint32_t width, uint32_t height, bool video_range);

bool
gpu_isp_render(const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *frame, CVPixelBufferRef pb, uint32_t width,
    uint32_t height, bool video_range)
{
	pthread_mutex_lock(&gpu_lock);
	bool done = render_locked(isp, f, frame, pb, width, height, video_range);
	pthread_mutex_unlock(&gpu_lock);
	return done;
}

static bool
render_locked(const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *frame, CVPixelBufferRef pb, uint32_t width,
    uint32_t height, bool video_range)
{
	struct gisp_params P;
	bool done = false;

	if (!ready() || frame == NULL || (const uint8_t *)f != frame) {
		return false;
	}
	/* (the worker's frame is in the processor's memory, cached for its own readers: copied into the GPU's) */
	size_t frame_bytes = (size_t)f->header_bytes + (size_t)f->stride * f->height;
	uint64_t c0 = mach_absolute_time();

	if (frame != G.frame) {
		if (frame_locked(frame_bytes) == NULL) {
			return false;
		}
		memcpy(G.frame, frame, frame_bytes);
	}
	uint64_t in_ticks = mach_absolute_time() - c0;

	isp_gpu_params(isp, f, width, height, video_range, &P);

	size_t out_len = P.uv_off + (size_t)P.y_stride * ((height + 1) / 2);

	if (G.out == nil || G.out_len < out_len) {
		if (G.out != nil) {
			MSG(void, id, SEL)(G.out, sel_registerName("release"));
		}
		G.out = MSG(id, id, SEL, unsigned long, unsigned long)(G.device, sel_registerName("newBufferWithLength:options:"), out_len, 0);
		G.out_len = G.out != nil ? out_len : 0;
		if (G.out == nil) {
			failed("no staging buffer");
			return false;
		}
	}
	void *pool = objc_autoreleasePoolPush();
	uint64_t t0 = mach_absolute_time();

	memcpy(MSG(void *, id, SEL)(G.params, sel_registerName("contents")), &P, sizeof(P));

	id cb = MSG(id, id, SEL)(G.queue, sel_registerName("commandBuffer"));
	id enc = cb != nil ? MSG(id, id, SEL)(cb, sel_registerName("computeCommandEncoder")) : nil;

	if (enc == nil) {
		failed("no command buffer or encoder");
		objc_autoreleasePoolPop(pool);
		return false;
	}
	SEL set = sel_registerName("setBuffer:offset:atIndex:");

	MSG(void, id, SEL, id)(enc, sel_registerName("setComputePipelineState:"), G.pipeline);
	MSG(void, id, SEL, id, unsigned long, unsigned long)(enc, set, G.params, 0, 0);
	MSG(void, id, SEL, id, unsigned long, unsigned long)(enc, set, G.frame_buffer, 0, 1);
	MSG(void, id, SEL, id, unsigned long, unsigned long)(enc, set, G.out, 0, 2);
	mtl_size groups = { (P.n + GISP_THREADS - 1) / GISP_THREADS, 1, 1 }, threads = { GISP_THREADS, 1, 1 };

	MSG(void, id, SEL, mtl_size, mtl_size)(enc, sel_registerName("dispatchThreadgroups:threadsPerThreadgroup:"), groups, threads);
	MSG(void, id, SEL)(enc, sel_registerName("endEncoding"));
	MSG(void, id, SEL)(cb, sel_registerName("commit"));

	/*
	 * (waited for 250 ms at most, not waitUntilCompleted: the worker blocked on a GPU that hangs holds the capture graph's
	 * stop, and the graph kills the daemon -- BWGraph _timedOutWaitingForOperationToComplete, all63 12-01. Too late
	 * once: the GPU is given up, its staging buffer may still be written)
	 */
	SEL status_sel = sel_registerName("status");
	long status = MSG(long, id, SEL)(cb, status_sel);     /* MTLCommandBufferStatusCompleted: 4, Error: 5 */
	static mach_timebase_info_data_t wtb;

	if (wtb.denom == 0) {
		mach_timebase_info(&wtb);
	}
	while (status < 4 && (mach_absolute_time() - t0) * wtb.numer / wtb.denom < 250000000ull) {
		usleep(300);
		status = MSG(long, id, SEL)(cb, status_sel);
	}
	uint64_t t1 = mach_absolute_time();

	if (status < 4) {
		G.off = true;
		told("the GPU took more than 250 ms for a frame: the processor makes the picture from now on");
		objc_autoreleasePoolPop(pool);
		return false;
	}
	if (status != 4) {
		char text[256];

		error_text(MSG(id, id, SEL)(cb, sel_registerName("error")), text, sizeof(text));
		told("the kernel's command buffer ended with status %ld (%s)", status, text);
		failed("a frame the GPU did not make");
	} else {
		const uint8_t *o = MSG(void *, id, SEL)(G.out, sel_registerName("contents"));
		uint8_t *y = CVPixelBufferGetBaseAddressOfPlane(pb, 0), *uv = CVPixelBufferGetBaseAddressOfPlane(pb, 1);
		size_t ys = CVPixelBufferGetBytesPerRowOfPlane(pb, 0), uvs = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
		size_t uv_row = ((size_t)width + 1) / 2 * 2;

		for (uint32_t r = 0; r < height; r++) {
			memcpy(y + r * ys, o + (size_t)r * P.y_stride, width);
		}
		for (uint32_t r = 0; r < (height + 1) / 2; r++) {
			memcpy(uv + r * uvs, o + P.uv_off + (size_t)r * P.y_stride, uv_row);
		}
		done = true;
		G.failures = 0;
		G.frames++;

		static mach_timebase_info_data_t tb;

		if (tb.denom == 0) {
			mach_timebase_info(&tb);
		}
		static uint64_t in_ns, since, last_frames;

		if (last_frames >= G.frames) {          /* (the self-test's count, set back to 0 after it) */
			last_frames = 0;
			since = 0;
		}

		G.gpu_ns += (t1 - t0) * tb.numer / tb.denom;
		G.copy_ns += (mach_absolute_time() - t1) * tb.numer / tb.denom;
		in_ns += in_ticks * tb.numer / tb.denom;
		if (G.frames == 1 || G.frames % 60 == 0) {
			uint64_t now = mach_absolute_time(), n = G.frames - last_frames;
			double secs = since != 0 ? (double)(now - since) * tb.numer / tb.denom / 1e9 : 0;

			n = n ? n : 1;
			told("%llu frames %ux%u on the GPU: %.1f ms the frame in, %.1f ms the kernel, %.1f ms the copy out, a frame; "
			    "%.1f frames a second", (unsigned long long)G.frames, width, height, in_ns / 1e6 / n, G.gpu_ns / 1e6 / n,
			    G.copy_ns / 1e6 / n, secs > 0 ? n / secs : 0);
			G.gpu_ns = G.copy_ns = in_ns = 0;
			since = now;
			last_frames = G.frames;
		}
	}
	objc_autoreleasePoolPop(pool);
	return done;
}

/*
 * The self-test, once, 30 s after cameracaptured starts (no camera needed): a made-up 4096x2304 RAW10 frame (as
 * work/gpuisp/ref.c's case 0: colour matrix, lens shading, white balance, a blown-out window) made into the 1654x1240
 * preview by the GPU and by the processor, and the two compared byte by byte. Skipped when the camera is already in use.
 */
static uint32_t st_seed = 12345;
static uint32_t
st_rnd(void)
{
	st_seed = st_seed * 1664525u + 1013904223u;
	return st_seed >> 8;
}

static void *
self_test(void *unused)
{
	(void)unused;
	sleep(30);
	pthread_setname_np("hakios-gpu-selftest");

	uint32_t W = 4096, H = 2304, stride = W / 4 * 5, hb = sizeof(struct hakios_camera_frame), width = 1654, height = 1240;
	size_t bytes = hb + (size_t)stride * H;
	static struct isp isp;
	CVPixelBufferRef pb = NULL;

	pthread_mutex_lock(&gpu_lock);
	if (G.frame != NULL) {
		pthread_mutex_unlock(&gpu_lock);
		told("self-test skipped: the camera is in use");
		return NULL;
	}
	uint8_t *buf = frame_locked(bytes);

	if (buf == NULL) {
		pthread_mutex_unlock(&gpu_lock);
		told("self-test: no GPU frame memory (see above)");
		return NULL;
	}
	struct hakios_camera_frame *f = (void *)buf;
	uint8_t *raw = buf + hb;

	memset(f, 0, hb);
	f->header_bytes = hb;
	f->width = W;
	f->height = H;
	f->stride = stride;
	f->format = 1;
	for (uint32_t y = 0; y < H; y++) {
		for (uint32_t gx = 0; gx < W / 4; gx++) {
			uint8_t *g = raw + (size_t)y * stride + gx * 5, low = 0;

			for (int k = 0; k < 4; k++) {
				uint32_t x = gx * 4 + k;
				int v = 64 + (int)(x * 700 / W) + (int)(y * 200 / H) + (int)(st_rnd() % 60) - 30;

				if (x > 2600 && x < 3300 && y > 300 && y < 900) {
					v = 900 + (int)(st_rnd() % 124) + ((x ^ y) & 1) * 40;
				}
				v = v < 0 ? 0 : v > 1023 ? 1023 : v;
				g[k] = (uint8_t)(v >> 2);
				low |= (uint8_t)((v & 3) << (k * 2));
			}
			g[4] = low;
		}
	}
	isp_init(&isp);
	isp.wb[0] = 2.05f;
	isp.wb[2] = 1.62f;
	isp.digital = 1.15f;
	{
		const float m[9] = { 1.62f, -0.48f, -0.14f, -0.21f, 1.45f, -0.24f, 0.03f, -0.57f, 1.54f };

		isp_set_ccm(&isp, m);
	}
	isp.lsc.on = true;
	for (int c = 0; c < 3; c++) {
		for (int y = 0; y < LSC_H; y++) {
			for (int x = 0; x < LSC_W; x++) {
				float dx = (x - 8) / 8.0f, dy = (y - 6) / 6.0f;

				isp.lsc.gain[c][y][x] = 1 + 0.6f * (dx * dx + dy * dy) + 0.05f * c;
			}
		}
	}
	size_t ys = ((size_t)width + 63) & ~63ul, uv_len = ys * ((height + 1) / 2);
	uint8_t *cy = malloc(ys * height), *cuv = malloc(uv_len);
	mach_timebase_info_data_t tb;
	uint64_t t0, t1, t2;
	bool gpu = false;

	mach_timebase_info(&tb);
	t0 = mach_absolute_time();
	if (cy != NULL && cuv != NULL) {
		isp_render_nv12(&isp, f, raw, cy, ys, cuv, ys, width, height, 0, height, false);
	}
	t1 = mach_absolute_time();
	if (CVPixelBufferCreate(NULL, width, height, kCVPixelFormatType_420YpCbCr8BiPlanarFullRange, NULL, &pb) == kCVReturnSuccess &&
	    CVPixelBufferLockBaseAddress(pb, 0) == kCVReturnSuccess) {
		gpu = render_locked(&isp, f, buf, pb, width, height, false);
	}
	t2 = mach_absolute_time();
	if (gpu && cy != NULL && cuv != NULL) {
		const uint8_t *gy = CVPixelBufferGetBaseAddressOfPlane(pb, 0), *guv = CVPixelBufferGetBaseAddressOfPlane(pb, 1);
		size_t gys = CVPixelBufferGetBytesPerRowOfPlane(pb, 0), guvs = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
		uint64_t same = 0, off1 = 0, more = 0;
		int worst = 0;

		for (uint32_t r = 0; r < height; r++) {
			for (uint32_t x = 0; x < width; x++) {
				int d = abs(gy[r * gys + x] - cy[r * ys + x]);

				same += d == 0, off1 += d == 1, more += d > 1;
				worst = d > worst ? d : worst;
			}
		}
		for (uint32_t r = 0; r < (height + 1) / 2; r++) {
			for (uint32_t x = 0; x < (width + 1) / 2 * 2; x++) {
				int d = abs(guv[r * guvs + x] - cuv[r * ys + x]);

				same += d == 0, off1 += d == 1, more += d > 1;
				worst = d > worst ? d : worst;
			}
		}
		told("self-test %s: GPU against the processor, %llu bytes the same, %llu off by 1, %llu more (worst %d); "
		    "the processor (one thread) %.0f ms, the GPU with the copy %.1f ms",
		    more == 0 ? "PASSED" : "FAILED", (unsigned long long)same, (unsigned long long)off1, (unsigned long long)more, worst,
		    (double)(t1 - t0) * tb.numer / tb.denom / 1e6, (double)(t2 - t1) * tb.numer / tb.denom / 1e6);
	} else {
		told("self-test: the GPU made no picture (see above)");
	}
	if (pb != NULL) {
		CVPixelBufferUnlockBaseAddress(pb, 0);
		CVPixelBufferRelease(pb);
	}
	free(cy);
	free(cuv);
	G.frames = 0;   /* (the camera's own count from its first frame) */
	pthread_mutex_unlock(&gpu_lock);
	return NULL;
}

__attribute__((constructor))
static void
gpu_isp_init(void)
{
	const char *name = getprogname();
	pthread_t t;

	if (name != NULL && strcmp(name, "cameracaptured") == 0 && access("/private/var/tmp/camera-cpu", F_OK) != 0 &&
	    pthread_create(&t, NULL, self_test, NULL) == 0) {
		pthread_detach(t);
	}
}
