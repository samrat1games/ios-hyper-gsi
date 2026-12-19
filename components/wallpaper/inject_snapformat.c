/*
 * libhakios-snapformat.dylib: poster snapshots as PNG, not ATX (2026-11-28, wallpaper agent).
 *
 * The gallery's tiles ("Add New Wallpaper") and Settings > Wallpaper's previews are poster SNAPSHOTS: the poster extension
 * captures its own scene (PosterUIFoundation's PUIPosterSnapshotCaptureController / _PUIPosterSnapshotCapture) and writes
 * the picture to a file PosterBoard hands out (PUIImageEncoder). The file's format is +[PUIImageOnDiskFormat
 * defaultFormat], which on 24A437 is always +defaultATX = +atxWithBlockSize:0x44 twiddling:YES -- an ASTC 4x4 texture,
 * compressed on the processor. That is what upstream found for SpringBoard's application snapshots (inject_sb.c,
 * snapshot_output_format): seconds per picture here, past the time the snapshot is given, so the extension is ended
 * (runningboardd "namespace 15 code 0") and the tile stays empty or comes and goes; and an ASTC picture is a format
 * (MTLPixelFormat 204) metal2vulkan has no layout for ("texture layouts are DroidVM's linear ones (block-compressed
 * formats; format 204 first)"). The poster extensions themselves draw fine (live, they are shown).
 *
 * Here those three class methods answer +png (lossless, with the transparency a poster's layers need; PNG is also what
 * Darwin falls back to without ASTC). Readers and writers alike, so the file names (their extension comes from the format)
 * agree in every process: PosterBoard, Settings, SpringBoard and the poster extensions. Boot-arg poster_atx=1: Apple's.
 * In PosterBoard and the extensions each snapshot's end is said too (error, time taken): "hakios: snapshot(PROCESS): ...".
 *
 * (2026-11-28 ~18:30, tile fix step 1) Owner: Astronomy tiles show only the planets' lit rim, Collections' tiles are wrong
 * too, the same posters are right live. Run 5's 55 tiles all came from PosterBoard's gallery cache (/private/var persists),
 * no capture ran. So: (a) PosterBoard's gallery cache URL gets the suffix GALLERY_CACHE_SUFFIX (+[PBFPosterExtensionDataStore
 * galleryCacheURLForRole:baseURL: / galleryCacheURLForBaseURL:]): a fresh, empty cache, every tile captured again (the old
 * one stays where it is); (b) every picture a PUIImageEncoder saves is looked at first, downscaled to 40x87 premultiplied
 * (no copy of the full picture: extensions have small memory limits): "picture N <class> WxH alpha A info I -> opaque O,
 * partial P, empty E, colour-without-alpha C (of 3480), mean light L: <file>". Colour without alpha = the poster drew its
 * colour but left alpha 0 (an opaque layer live hides that; a PNG tile does not); mostly empty / dark opaque = the content is
 * missing from the render server's snapshot itself.
 */
#define GALLERY_CACHE_SUFFIX "-hakios1128b"
#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <stdlib.h>
#include <mach/mach_time.h>
#include <mach-o/dyld.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

static void
say(const char *format, ...)
{
	static int fd = -2;
	static unsigned said;
	char line[512];
	int n;
	va_list ap;

	if (said++ >= 120) {
		return;
	}
	if (fd == -2) {
		fd = open("/dev/console", O_WRONLY | O_NOCTTY);
	}
	n = snprintf(line, sizeof(line), "hakios: snapshot(%s): ", getprogname());
	va_start(ap, format);
	vsnprintf(line + n, sizeof(line) - (size_t)n, format, ap);
	va_end(ap);
	strlcat(line, "\n", sizeof(line));
	write(fd >= 0 ? fd : 2, line, strlen(line));
}

static void
describe(id object, char *out, size_t size)
{
	CFStringRef d = object != nil ? CFCopyDescription((CFTypeRef)object) : NULL;

	strlcpy(out, object != nil ? "?" : "none", size);
	if (d != NULL) {
		CFIndex length = CFStringGetLength(d), take = length < (CFIndex)(size / 2) ? length : (CFIndex)(size / 2);
		CFStringRef head = CFStringCreateWithSubstring(NULL, d, CFRangeMake(0, take));
		if (head != NULL) {
			CFStringGetCString(head, out, (CFIndex)size, kCFStringEncodingUTF8);
			CFRelease(head);
		}
		CFRelease(d);
	}
	for (char *c = out; *c; c++) {
		if (*c == '\n') {
			*c = ' ';
		}
	}
}

static bool
types_are(Method m, const char *want)
{
	const char *t = m ? method_getTypeEncoding(m) : NULL;
	char out[48];
	size_t n = 0;

	if (t == NULL) {
		return false;
	}
	for (; *t != '\0' && n + 1 < sizeof(out); t++) {
		if ((*t < '0' || *t > '9') && strchr("rnNoORV", *t) == NULL) {
			out[n++] = *t;
		}
	}
	out[n] = '\0';
	return strcmp(out, want) == 0;
}

/* ---- the format ---- */

static id (*original_png)(id, SEL);
static unsigned png_answers;

static id
png_instead(id self, SEL selector)
{
	(void)selector;
	if (png_answers++ == 0) {
		say("poster snapshots are PNG, not ATX (PUIImageOnDiskFormat; poster_atx=1: Apple's)");
	}
	return original_png(self, sel_registerName("png"));
}

static id
png_instead_atx(id self, SEL selector, unsigned long block, bool twiddling)
{
	(void)block, (void)twiddling;
	return png_instead(self, selector);
}

/* ---- each snapshot's end, said ---- */

static void (*original_capture_start)(id, SEL);
static void (*original_capture_finish)(id, SEL, id);
static void (*original_snapshotter_finished)(id, SEL, id, id, id);
static uint64_t capture_began;

static double
ms_since(uint64_t then)
{
	mach_timebase_info_data_t tb;

	mach_timebase_info(&tb);
	return then ? (double)(mach_absolute_time() - then) * tb.numer / tb.denom / 1e6 : -1;
}

/* -[_PUIPosterSnapshotCapture start] (the extension) */
static void
capture_start(id self, SEL selector)
{
	capture_began = mach_absolute_time();
	original_capture_start(self, selector);
}

/* -[_PUIPosterSnapshotCapture _finishCaptureWithError:] (the extension) */
static void
capture_finish(id self, SEL selector, id error)
{
	char text[300];

	describe(error, text, sizeof(text));
	say("capture finished after %.0f ms: %s", ms_since(capture_began), error ? text : "no error");
	original_capture_finish(self, selector, error);
}

/* -[PUIPosterSnapshotter sceneSnapshotterDidFinish:result:error:] (PosterBoard) */
static void
snapshotter_finished(id self, SEL selector, id snapshotter, id result, id error)
{
	char text[300];

	describe(error, text, sizeof(text));
	say("snapshot of an extension finished: result %s, %s", result ? "given" : "none", error ? text : "no error");
	original_snapshotter_finished(self, selector, snapshotter, result, error);
}

/* ---- (a) a fresh gallery cache (PosterBoard) ---- */

static id (*original_cache_role)(id, SEL, id, id);
static id (*original_cache_base)(id, SEL, id);

static id
fresh_cache_url(id url)
{
	static unsigned said;
	id last, parent, fresh, out;
	char path[400] = "?";

	if (url == nil) {
		return url;
	}
	last = ((id (*)(id, SEL))objc_msgSend)(url, sel_registerName("lastPathComponent"));
	if (last == nil || CFStringHasSuffix((CFStringRef)last, CFSTR(GALLERY_CACHE_SUFFIX))) {
		return url;
	}
	parent = ((id (*)(id, SEL))objc_msgSend)(url, sel_registerName("URLByDeletingLastPathComponent"));
	fresh = ((id (*)(id, SEL, id))objc_msgSend)(last, sel_registerName("stringByAppendingString:"), (id)CFSTR(GALLERY_CACHE_SUFFIX));
	out = parent && fresh ? ((id (*)(id, SEL, id))objc_msgSend)(parent, sel_registerName("URLByAppendingPathComponent:"), fresh) : nil;
	if (out == nil) {
		return url;
	}
	if (said++ < 4) {
		id p = ((id (*)(id, SEL))objc_msgSend)(out, sel_registerName("path"));
		if (p != nil) {
			CFStringGetCString((CFStringRef)p, path, sizeof(path), kCFStringEncodingUTF8);
		}
		say("gallery cache moved to a fresh folder: %s", path);
	}
	return out;
}

static id
cache_role(id self, SEL selector, id role, id base)
{
	return fresh_cache_url(original_cache_role(self, selector, role, base));
}

static id
cache_base(id self, SEL selector, id base)
{
	return fresh_cache_url(original_cache_base(self, selector, base));
}

/* ---- (b) each saved picture, looked at ---- */

typedef struct { double x, y, w, h; } rect_t;
static struct {
	bool ok;
	size_t (*width)(void *), (*height)(void *);
	uint32_t (*alpha)(void *), (*info)(void *);
	void *(*space)(void);
	void *(*context)(void *, size_t, size_t, size_t, size_t, void *, uint32_t);
	void (*blend)(void *, int);
	void (*draw)(void *, rect_t, void *);
	void (*release_context)(void *), (*release_space)(void *);
	unsigned long (*type_image)(void);
} cg;

static void
cg_load(void)
{
	static bool tried;

	if (tried) {
		return;
	}
	tried = true;
	cg.width = dlsym(RTLD_DEFAULT, "CGImageGetWidth");
	cg.height = dlsym(RTLD_DEFAULT, "CGImageGetHeight");
	cg.alpha = dlsym(RTLD_DEFAULT, "CGImageGetAlphaInfo");
	cg.info = dlsym(RTLD_DEFAULT, "CGImageGetBitmapInfo");
	cg.space = dlsym(RTLD_DEFAULT, "CGColorSpaceCreateDeviceRGB");
	cg.context = dlsym(RTLD_DEFAULT, "CGBitmapContextCreate");
	cg.blend = dlsym(RTLD_DEFAULT, "CGContextSetBlendMode");
	cg.draw = dlsym(RTLD_DEFAULT, "CGContextDrawImage");
	cg.release_context = dlsym(RTLD_DEFAULT, "CGContextRelease");
	cg.release_space = dlsym(RTLD_DEFAULT, "CGColorSpaceRelease");
	cg.type_image = dlsym(RTLD_DEFAULT, "CGImageGetTypeID");
	cg.ok = cg.width && cg.height && cg.alpha && cg.info && cg.space && cg.context && cg.blend && cg.draw &&
	    cg.release_context && cg.release_space && cg.type_image;
	if (!cg.ok) {
		say("pictures not looked at: CoreGraphics functions not found");
	}
}

#define LOOK_W 40
#define LOOK_H 87

static void
look_at(id encoder, id image, char kind)
{
	static unsigned looked;
	void *cgimage = NULL;
	char cls[80] = "?", file[200] = "?";

	if (looked >= 40) {
		return;
	}
	cg_load();
	if (!cg.ok || image == nil) {
		return;
	}
	if (kind == '^') {
		cgimage = (void *)image;
		strlcpy(cls, "CGImage", sizeof(cls));
	} else {
		strlcpy(cls, object_getClassName(image), sizeof(cls));
		if (CFGetTypeID((CFTypeRef)image) == cg.type_image()) {
			cgimage = (void *)image;
		} else if (((bool (*)(id, SEL, SEL))objc_msgSend)(image, sel_registerName("respondsToSelector:"), sel_registerName("CGImage"))) {
			cgimage = ((void *(*)(id, SEL))objc_msgSend)(image, sel_registerName("CGImage"));
		}
	}
	id url = encoder ? ((id (*)(id, SEL))objc_msgSend)(encoder, sel_registerName("url")) : nil;
	id last = url ? ((id (*)(id, SEL))objc_msgSend)(url, sel_registerName("path")) : nil;
	if (last != nil) {
		char full[600];
		if (CFStringGetCString((CFStringRef)last, full, sizeof(full), kCFStringEncodingUTF8)) {
			size_t n = strlen(full);
			strlcpy(file, n > sizeof(file) - 1 ? full + n - (sizeof(file) - 1) : full, sizeof(file));
		}
	}
	looked++;
	if (cgimage == NULL) {
		say("picture %u %s: no CGImage to look at: %s", looked, cls, file);
		return;
	}
	unsigned char *px = calloc(LOOK_W * LOOK_H, 4);
	void *space = cg.space();
	/* 8 bits, premultiplied RGBA (kCGImageAlphaPremultipliedLast = 1 | kCGBitmapByteOrder32Big = 4 << 12) */
	void *ctx = px && space ? cg.context(px, LOOK_W, LOOK_H, 8, LOOK_W * 4, space, 1u | (4u << 12)) : NULL;
	if (ctx == NULL) {
		say("picture %u %s: no bitmap to look with", looked, cls);
	} else {
		unsigned opaque = 0, partial = 0, empty = 0, colour = 0;
		unsigned long light = 0;
		cg.blend(ctx, 17 /* kCGBlendModeCopy */);
		cg.draw(ctx, (rect_t){ 0, 0, LOOK_W, LOOK_H }, cgimage);
		for (unsigned i = 0; i < LOOK_W * LOOK_H; i++) {
			unsigned char *p = px + i * 4;
			unsigned m = p[0] > p[1] ? p[0] : p[1];
			m = m > p[2] ? m : p[2];
			light += (p[0] * 3u + p[1] * 6u + p[2]) / 10u;
			if (p[3] >= 248) {
				opaque++;
			} else if (p[3] >= 8) {
				partial++;
			} else if (m > 16) {
				colour++;
			} else {
				empty++;
			}
		}
		say("picture %u %s %zux%zu alpha %u info 0x%x -> opaque %u, partial %u, empty %u, colour-without-alpha %u (of %u), mean light %lu: %s",
		    looked, cls, cg.width(cgimage), cg.height(cgimage), cg.alpha(cgimage), cg.info(cgimage), opaque, partial, empty,
		    colour, LOOK_W * LOOK_H, light / (LOOK_W * LOOK_H), file);
		cg.release_context(ctx);
	}
	if (space) {
		cg.release_space(space);
	}
	free(px);
}

/* (24A437: both return an object, the URL written: @32@0:8^{CGImage=}16^@24; a BOOL would pass through x0 as well) */
static void *(*original_save2)(id, SEL, id, id *);
static void *(*original_save3)(id, SEL, id, long, id *);
static char save2_kind, save3_kind;
static __thread int save_depth;

static void *
save2(id self, SEL selector, id image, id *error)
{
	void *ok;

	if (save_depth++ == 0) {
		look_at(self, image, save2_kind);
	}
	ok = original_save2(self, selector, image, error);
	save_depth--;
	return ok;
}

static void *
save3(id self, SEL selector, id image, long orientation, id *error)
{
	void *ok;

	if (save_depth++ == 0) {
		look_at(self, image, save3_kind);
	}
	ok = original_save3(self, selector, image, orientation, error);
	save_depth--;
	return ok;
}

static bool format_done, capture_done, snapshotter_done, cache_done, encoder_done;

static void
install_encoder(void)
{
	Class cls = objc_getClass("PUIImageEncoder");
	Method m;
	char ret[16], arg[32], types[64];

	if (encoder_done || cls == Nil) {
		return;
	}
	encoder_done = true;
	if ((m = class_getInstanceMethod(cls, sel_registerName("saveImage:error:"))) != NULL) {
		method_getReturnType(m, ret, sizeof(ret));
		method_getArgumentType(m, 2, arg, sizeof(arg));
		if ((ret[0] == 'B' || ret[0] == 'c' || ret[0] == '@') && (arg[0] == '@' || arg[0] == '^')) {
			save2_kind = arg[0];
			original_save2 = (void *(*)(id, SEL, id, id *))method_setImplementation(m, (IMP)save2);
		} else {
			strlcpy(types, method_getTypeEncoding(m) ?: "?", sizeof(types));
			say("-[PUIImageEncoder saveImage:error:] is %s: not looked at", types);
		}
	}
	if ((m = class_getInstanceMethod(cls, sel_registerName("saveImage:orientation:error:"))) != NULL) {
		method_getReturnType(m, ret, sizeof(ret));
		method_getArgumentType(m, 2, arg, sizeof(arg));
		char o[16];
		method_getArgumentType(m, 3, o, sizeof(o));
		if ((ret[0] == 'B' || ret[0] == 'c' || ret[0] == '@') && (arg[0] == '@' || arg[0] == '^') && strchr("qQlLiI", o[0]) != NULL) {
			save3_kind = arg[0];
			original_save3 = (void *(*)(id, SEL, id, long, id *))method_setImplementation(m, (IMP)save3);
		} else {
			strlcpy(types, method_getTypeEncoding(m) ?: "?", sizeof(types));
			say("-[PUIImageEncoder saveImage:orientation:error:] is %s: not looked at", types);
		}
	}
}

static void
install_cache(void)
{
	Class cls;
	Method m;

	if (cache_done || strcmp(getprogname(), "PosterBoard") != 0 || (cls = objc_getClass("PBFPosterExtensionDataStore")) == Nil) {
		return;
	}
	cache_done = true;
	m = class_getClassMethod(cls, sel_registerName("galleryCacheURLForRole:baseURL:"));
	if (m != NULL && types_are(m, "@@:@@")) {
		original_cache_role = (id (*)(id, SEL, id, id))method_setImplementation(m, (IMP)cache_role);
	} else {
		say("+galleryCacheURLForRole:baseURL: not as expected: gallery cache left where it is");
	}
	m = class_getClassMethod(cls, sel_registerName("galleryCacheURLForBaseURL:"));
	if (m != NULL && types_are(m, "@@:@")) {
		original_cache_base = (id (*)(id, SEL, id))method_setImplementation(m, (IMP)cache_base);
	}
}

static void
install(void)
{
	Class cls;
	Method m;

	install_encoder();
	install_cache();
	if (!format_done && (cls = objc_getClass("PUIImageOnDiskFormat")) != Nil) {
		Class meta = object_getClass((id)cls);
		Method png = class_getClassMethod(cls, sel_registerName("png"));

		format_done = true;
		if (png == NULL || !types_are(png, "@@:")) {
			say("+[PUIImageOnDiskFormat png] not as expected: formats left as they are");
		} else {
			original_png = (id (*)(id, SEL))method_getImplementation(png);
			unsigned replaced = 0;
			m = class_getClassMethod(cls, sel_registerName("defaultFormat"));
			if (m != NULL && types_are(m, "@@:")) {
				method_setImplementation(m, (IMP)png_instead);
				replaced++;
			}
			m = class_getClassMethod(cls, sel_registerName("defaultATX"));
			if (m != NULL && types_are(m, "@@:")) {
				method_setImplementation(m, (IMP)png_instead);
				replaced++;
			}
			m = class_getClassMethod(cls, sel_registerName("atxWithBlockSize:twiddling:"));
			if (m != NULL && (types_are(m, "@@:QB") || types_are(m, "@@:qB"))) {
				method_setImplementation(m, (IMP)png_instead_atx);
				replaced++;
			}
			(void)meta;
			if (replaced != 3) {
				say("%u of 3 PUIImageOnDiskFormat methods replaced (the others are not as expected)", replaced);
			}
		}
	}
	if (!capture_done && (cls = objc_getClass("_PUIPosterSnapshotCapture")) != Nil) {
		capture_done = true;
		Method s = class_getInstanceMethod(cls, sel_registerName("start"));
		Method f = class_getInstanceMethod(cls, sel_registerName("_finishCaptureWithError:"));
		if (s != NULL && f != NULL && types_are(s, "v@:") && types_are(f, "v@:@")) {
			original_capture_start = (void (*)(id, SEL))method_setImplementation(s, (IMP)capture_start);
			original_capture_finish = (void (*)(id, SEL, id))method_setImplementation(f, (IMP)capture_finish);
		}
	}
	if (!snapshotter_done && strcmp(getprogname(), "PosterBoard") == 0 &&
	    (cls = objc_getClass("PUIPosterSnapshotter")) != Nil) {
		snapshotter_done = true;
		m = class_getInstanceMethod(cls, sel_registerName("sceneSnapshotterDidFinish:result:error:"));
		if (m != NULL && types_are(m, "v@:@@@")) {
			original_snapshotter_finished = (void (*)(id, SEL, id, id, id))method_setImplementation(m, (IMP)snapshotter_finished);
		}
	}
}

static void
image_added(const struct mach_header *header, intptr_t slide)
{
	(void)header, (void)slide;
	/* (not from dyld's callback itself, under its lock: the runtime's lock may be taken the other way round) */
	if (!format_done || !capture_done || !encoder_done ||
	    (!cache_done && strcmp(getprogname(), "PosterBoard") == 0)) {
		dispatch_async(dispatch_get_main_queue(), ^{ install(); });
	}
}

__attribute__((constructor)) static void
snapformat_init(void)
{
	char args[1024] = "";
	size_t size = sizeof(args) - 1;

	if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && strstr(args, "poster_atx=1") != NULL) {
		say("ATX snapshots left as Apple makes them (poster_atx=1)");
		return;
	}
	/* (the format classes are in PosterUIFoundation, mapped with the program in all of these; where they are not yet,
	 * when the image comes: before any snapshot is taken) */
	install();
	_dyld_register_func_for_add_image(image_added);
}
