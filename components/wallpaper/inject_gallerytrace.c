/*
 * libhakios-gallerytrace.dylib: the gallery's tile requests in PosterBoard, counted (2026-11-28, wallpaper agent; log only).
 *
 * "Add New Wallpaper" shows its sections but most tiles stay empty: Astronomy's (live tiles) and one or two of Collections'
 * come; Emoji, Color, Photos never ask their extension for a capture (boot-r9-wp27-e.log: snapshot lines from
 * CollectionsPoster only). The way a tile is made, from PosterBoard's classes (24A437):
 *   PBFPosterGalleryAssetHelper -_kickoffPreviewGeneratorForPosterPreview:context: (or hero shots / a live view) ->
 *   PBFPosterGalleryDataProvider / PBFPosterSnapshotManager -enqueueRequest:completion: (crash cool-downs, throttling,
 *   one extension at a time) -> PUIPosterSnapshotter -enqueueSnapshotRequest:destinationProvider:completion: ->
 *   PUIPosterSceneSnapshotter -start, -_mainQueue_captureSnapshotWithScene: (deferred while the scene's content is not
 *   ready, it is in an extended render session, or its complications are not rendered), -_mainQueue_finishWithError:result:
 *   -> PBFPosterGalleryAssetHelper -_receiveUpdatedAssetForPosterPreview:snapshotContext:snapshotBundle:fetchError:.
 * Each step is counted with its last argument (and error), and every 10 s, while anything changed, one line per step is
 * written straight to the console ("hakios: gallery(PosterBoard): ..."): the log keeps only its tail, so the counts are
 * said again rather than once. Methods are wrapped only where every argument is an object or a block; a method found with
 * other types is said with them. One thing is changed: a capture no longer waits for the tile's widgets (see ATTEMPT).
 */
#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <mach/mach_time.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static void
say(const char *format, ...)
{
	static int fd = -2;
	static unsigned said;
	char line[700];
	int n;
	va_list ap;

	if (said++ >= 1500) {
		return;
	}
	if (fd == -2) {
		fd = open("/dev/console", O_WRONLY | O_NOCTTY);
	}
	n = snprintf(line, sizeof(line), "hakios: gallery(%s): ", getprogname());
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

	strlcpy(out, object != nil ? "?" : "nil", size);
	if (d != NULL) {
		CFIndex length = CFStringGetLength(d), take = length < (CFIndex)(size - 1) / 2 ? length : (CFIndex)(size - 1) / 2;
		CFStringRef head = CFStringCreateWithSubstring(NULL, d, CFRangeMake(0, take));
		if (head != NULL) {
			CFStringGetCString(head, out, (CFIndex)size, kCFStringEncodingUTF8);
			CFRelease(head);
		}
		CFRelease(d);
	}
	for (char *c = out; *c; c++) {
		if (*c == '\n' || *c == '\r') {
			*c = ' ';
		}
	}
}

static long long
integer_of(id object, const char *selector)
{
	SEL sel = sel_registerName(selector);
	Method m = object != nil ? class_getInstanceMethod(object_getClass(object), sel) : NULL;
	const char *t = m ? method_getTypeEncoding(m) : NULL;

	if (t == NULL) {
		return -1;
	}
	switch (*t) {
	case 'q': case 'Q': case 'l': case 'L': return ((long long (*)(id, SEL))objc_msgSend)(object, sel);
	case 'i': case 'I': return ((int (*)(id, SEL))objc_msgSend)(object, sel);
	case 'B': case 'c': case 'C': return ((bool (*)(id, SEL))objc_msgSend)(object, sel);
	default: return -2;
	}
}

static id
send(id object, const char *selector)
{
	SEL sel = sel_registerName(selector);
	return object != nil && class_respondsToSelector(object_getClass(object), sel) ? ((id (*)(id, SEL))objc_msgSend)(object, sel) : nil;
}

enum step { KICK, HERO, LIVE, RECV, ENQ, COOL, PUIENQ, START, ATTEMPT, FINISH, DEACT };

struct target {
	const char *cls, *sel, *name;
	enum step step;
	int describe_arg;               /* which argument's description is kept (0 = the receiver's extension) */
	/* found */
	bool done, watched;
	char types[40];
	/* counted */
	unsigned count, nils, errors;
	char last[200], last_error[220];
};

static struct target targets[] = {
	{"PBFPosterGalleryAssetHelper", "_kickoffPreviewGeneratorForPosterPreview:context:", "tile asked of the preview generator", KICK, 1},
	{"PBFPosterGalleryAssetHelper", "_setupHeroShotsForPosterPreview:context:", "tile from hero shots", HERO, 1},
	{"PBFPosterGalleryAssetHelper", "_setupLiveDisplayStyleForPreview:", "tile shown live", LIVE, 1},
	{"PBFPosterGalleryAssetHelper", "_receiveUpdatedAssetForPosterPreview:snapshotContext:snapshotBundle:fetchError:",
	    "tile picture came back", RECV, 1},
	{"PBFPosterSnapshotManager", "enqueueRequest:completion:", "snapshot manager request", ENQ, 1},
	{"PBFPosterSnapshotManager", "_notifyObservers:ofProviderEnteringCrashCooldown:", "extension in crash cool-down", COOL, 2},
	{"PUIPosterSnapshotter", "enqueueSnapshotRequest:destinationProvider:completion:", "request to an extension", PUIENQ, 1},
	{"PUIPosterSceneSnapshotter", "start", "extension scene snapshot started", START, 0},
	{"PUIPosterSceneSnapshotter", "_mainQueue_captureSnapshotWithScene:", "capture attempt", ATTEMPT, 0},
	{"PUIPosterSceneSnapshotter", "_mainQueue_finishWithError:result:", "extension snapshot finished", FINISH, 0},
	{"PUIPosterSceneSnapshotter", "sceneWillDeactivate:withError:", "snapshot scene deactivated", DEACT, 0},
};
#define TARGETS (sizeof(targets) / sizeof(targets[0]))

static volatile unsigned changes;
static unsigned not_ready, extended, waited_widgets;

/*
 * (2026-11-28 ~18:50, run 7: kick 55 -> recv 55, nil 0, err 0, enq 0: every tile is answered from a snapshot bundle PosterBoard
 * already has, no extension is asked.) Suspected: bundles made in runs 1-2, when the extensions had no Metal device (Astronomy
 * aborted 40x then) -- still "valid", so never made again. Each distinct bundle (first 24) is said: dateCreated, ondiskFormat,
 * bundleURL, and its compositeSnapshot downscaled as snapformat's picture check ("bundle N ...").
 */
typedef struct { double x, y, w, h; } rect_t;
static struct {
	bool tried, ok;
	void *(*space)(void);
	void *(*context)(void *, size_t, size_t, size_t, size_t, void *, uint32_t);
	void (*blend)(void *, int);
	void (*draw)(void *, rect_t, void *);
	void (*release_context)(void *), (*release_space)(void *);
	size_t (*width)(void *), (*height)(void *);
} cg;

static void
look_counts(void *cgimage, char *out, size_t size)
{
	enum { W = 40, H = 87 };
	static unsigned char px[W * H * 4];

	if (!cg.tried) {
		cg.tried = true;
		cg.space = dlsym(RTLD_DEFAULT, "CGColorSpaceCreateDeviceRGB");
		cg.context = dlsym(RTLD_DEFAULT, "CGBitmapContextCreate");
		cg.blend = dlsym(RTLD_DEFAULT, "CGContextSetBlendMode");
		cg.draw = dlsym(RTLD_DEFAULT, "CGContextDrawImage");
		cg.release_context = dlsym(RTLD_DEFAULT, "CGContextRelease");
		cg.release_space = dlsym(RTLD_DEFAULT, "CGColorSpaceRelease");
		cg.width = dlsym(RTLD_DEFAULT, "CGImageGetWidth");
		cg.height = dlsym(RTLD_DEFAULT, "CGImageGetHeight");
		cg.ok = cg.space && cg.context && cg.blend && cg.draw && cg.release_context && cg.release_space && cg.width && cg.height;
	}
	snprintf(out, size, "no picture");
	if (!cg.ok || cgimage == NULL) {
		return;
	}
	memset(px, 0, sizeof(px));
	void *space = cg.space();
	void *ctx = space ? cg.context(px, W, H, 8, W * 4, space, 1u | (4u << 12)) : NULL;
	if (ctx != NULL) {
		unsigned opaque = 0, partial = 0, empty = 0, colour = 0;
		unsigned long light = 0;
		cg.blend(ctx, 17 /* copy */);
		cg.draw(ctx, (rect_t){ 0, 0, W, H }, cgimage);
		for (unsigned i = 0; i < W * H; i++) {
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
		snprintf(out, size, "%zux%zu opaque %u partial %u empty %u colour-without-alpha %u mean light %lu",
		    cg.width(cgimage), cg.height(cgimage), opaque, partial, empty, colour, light / (W * H));
		cg.release_context(ctx);
	}
	if (space) {
		cg.release_space(space);
	}
}

static void
look_at_bundle(id bundle)
{
	static void *seen[64];
	static unsigned nseen;
	char date[80], format[120], url[300], pic[160], cls[60];

	if (bundle == nil || nseen >= 24) {
		return;
	}
	for (unsigned i = 0; i < nseen; i++) {
		if (seen[i] == (void *)bundle) {
			return;
		}
	}
	seen[nseen++] = (void *)bundle;
	strlcpy(cls, object_getClassName(bundle), sizeof(cls));
	describe(send(bundle, "dateCreated"), date, sizeof(date));
	describe(send(bundle, "ondiskFormat"), format, sizeof(format));
	id u = send(bundle, "bundleURL");
	id path = send(u, "path");
	strlcpy(url, "?", sizeof(url));
	if (path != nil) {
		char full[700];
		if (CFStringGetCString((CFStringRef)path, full, sizeof(full), kCFStringEncodingUTF8)) {
			size_t n = strlen(full);
			strlcpy(url, n > sizeof(url) - 1 ? full + n - (sizeof(url) - 1) : full, sizeof(url));
		}
	}
	id image = send(bundle, "compositeSnapshot");
	void *cgimage = image != nil && class_respondsToSelector(object_getClass(image), sel_registerName("CGImage")) ?
	    ((void *(*)(id, SEL))objc_msgSend)(image, sel_registerName("CGImage")) : NULL;
	look_counts(cgimage, pic, sizeof(pic));
	say("bundle %u %s: created %s; format %s; composite %s: %s", nseen, cls, date, format, pic, url);
}

/*
 * (2026-11-28 ~19:05, run 9) THE SECOND CHANGE: a capture of a Metal poster is held until SLOW_MS after its first attempt.
 * With the stale tiles gone (gallery-tiles-reset.sh) every tile is captured 0.5-0.6 s after its scene starts; Emoji and
 * Color come out right, AegirPoster (Astronomy) only its glow/rim (mean light 2-17 of 255) and PhotosPosterProvider black
 * (2): live, both draw fully a moment later -- their textures / pictures are not there yet at the capture. The first
 * attempt of such a snapshotter (PUIPosterSceneSnapshotter, PosterBoard's main queue) starts the hold; attempts inside it
 * are swallowed and one is made at its end; its finish clears it. Said as "held" in the beat line.
 */
/* (19:40) run 10: held 10, still black -- not timing (Astronomy is right: real-time night lighting); hold OFF (0) */
#define SLOW_MS 0
static const char *const slow_posters[] = { "AegirPoster", "PhotosPosterProvider", "MercuryPoster" };
static struct { void *who; uint64_t until; bool held; } holds[32];
static unsigned held_count;
static void (*attempt_original)(id, SEL, id);
static void note(struct target *t, id self, int count, id *args);

static uint64_t
abs_of_ms(unsigned ms)
{
	mach_timebase_info_data_t tb;

	mach_timebase_info(&tb);
	return (uint64_t)ms * 1000000ull * tb.denom / tb.numer;
}

static bool
is_slow(id snapshotter)
{
	char text[200];

	describe(send(snapshotter, "extensionInstance"), text, sizeof(text));
	for (unsigned i = 0; i < sizeof(slow_posters) / sizeof(slow_posters[0]); i++) {
		if (strstr(text, slow_posters[i]) != NULL) {
			return true;
		}
	}
	return false;
}

static void
hold_clear(id snapshotter)
{
	for (unsigned i = 0; i < 32; i++) {
		if (holds[i].who == (void *)snapshotter) {
			holds[i].who = NULL;
		}
	}
}

static void
attempt_held(id self, SEL sel, id scene)
{
	uint64_t now = mach_absolute_time();
	int slot = -1, free_slot = -1;

	for (int i = 0; i < 32; i++) {
		if (holds[i].who == (void *)self) {
			slot = i;
		} else if (holds[i].who == NULL && free_slot < 0) {
			free_slot = i;
		}
	}
	if (SLOW_MS > 0 && slot < 0 && is_slow(self)) {
		slot = free_slot >= 0 ? free_slot : (int)(held_count % 32);
		holds[slot].who = (void *)self;
		holds[slot].until = now + abs_of_ms(SLOW_MS);
		holds[slot].held = false;
		held_count++;
	}
	if (slot >= 0 && now < holds[slot].until) {
		if (!holds[slot].held) {
			mach_timebase_info_data_t tb;
			mach_timebase_info(&tb);
			uint64_t wait_ns = (holds[slot].until - now) * tb.numer / tb.denom;
			holds[slot].held = true;
			CFRetain((CFTypeRef)self);
			if (scene != nil) {
				CFRetain((CFTypeRef)scene);
			}
			dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)wait_ns), dispatch_get_main_queue(), ^{
				id v[1] = { scene };
				note(&targets[ATTEMPT], self, 1, v);
				attempt_original(self, sel, scene);
				if (scene != nil) {
					CFRelease((CFTypeRef)scene);
				}
				CFRelease((CFTypeRef)self);
			});
		}
		return;
	}
	id v[1] = { scene };
	note(&targets[ATTEMPT], self, 1, v);
	attempt_original(self, sel, scene);
}

static void
note(struct target *t, id self, int count, id *args)
{
	char text[200];

	t->count++;
	changes++;
	if (t->describe_arg == 0) {
		describe(send(self, "extensionInstance"), text, sizeof(text));
	} else if (t->describe_arg <= count) {
		describe(args[t->describe_arg - 1], text, sizeof(text));
	} else {
		text[0] = 0;
	}
	strlcpy(t->last, text, sizeof(t->last));
	switch (t->step) {
	case RECV:      /* (preview, context, bundle, error) */
		if (count >= 4) {
			look_at_bundle(args[2]);
			t->nils += args[2] == nil;
			if (args[3] != nil) {
				t->errors++;
				describe(args[3], t->last_error, sizeof(t->last_error));
			}
		}
		break;
	case FINISH:    /* (error, result) */
	case DEACT:     /* (scene, error) */
		if (t->step == FINISH) {
			hold_clear(self);
		}
		if (count >= 2 && args[t->step == FINISH ? 0 : 1] != nil) {
			t->errors++;
			describe(args[t->step == FINISH ? 0 : 1], t->last_error, sizeof(t->last_error));
		}
		if (t->step == FINISH && count >= 2) {
			t->nils += args[1] == nil;
		}
		break;
	case ATTEMPT:   /* (scene): why it may be deferred */
		{
			/*
			 * THE ONE CHANGE (suspected cause, 2026-11-28): the capture is deferred while
			 * _mainQueue_shouldWaitForComplicationRendering is set and _mainQueue_complicationRenderingCompleted is
			 * not (24A437 0x1b3f9b318: self+0x18 / +0x19): a tile with suggested widgets waits for them to be drawn,
			 * and the widgets (chronod's renderers) are never drawn here, so the capture waits until its timeout,
			 * fails, and the next request of that extension does the same -- one extension at a time, the rest never
			 * asked. The wait is taken away: the poster is captured without its widgets (the gallery draws the
			 * suggested widgets' own pictures over the tile anyway).
			 */
			Class cls = object_getClass(self);
			Ivar done = class_getInstanceVariable(cls, "_mainQueue_complicationRenderingCompleted");
			Ivar wait = class_getInstanceVariable(cls, "_mainQueue_shouldWaitForComplicationRendering");
			if (done != NULL && wait != NULL) {
				bool *done_p = (bool *)((char *)self + ivar_getOffset(done));
				bool *wait_p = (bool *)((char *)self + ivar_getOffset(wait));
				if (*wait_p && !*done_p) {
					waited_widgets++;
					*wait_p = false;
				}
			}
		}
		if (count >= 1 && args[0] != nil) {
			long long state = integer_of(args[0], "contentState");
			long long ext = integer_of(send(args[0], "clientSettings"), "pui_inExtendedRenderSession");
			not_ready += state >= 0 && state != 2;
			extended += ext > 0;
			snprintf(t->last_error, sizeof(t->last_error), "scene content state %lld, extended render session %lld", state, ext);
		}
		break;
	default:
		break;
	}
}

/* every argument an object or a block ('@', '@?'), returning void, a BOOL or an object (passed back through x0 as it
 * came: 18:35, the kickoff / hero / live / enqueue steps return B or @ and were "not counted" in run 5): 0 to 4 of them */
static int
object_arguments(const char *types)
{
	int n = 0;
	const char *t = types;

	if (*t == 'v' || *t == 'B' || *t == 'c') {
		t++;
	} else if (*t == '@') {
		t += t[1] == '?' ? 2 : 1;
	} else {
		return -1;
	}
	if (strncmp(t, "@:", 2) != 0) {
		return -1;
	}
	for (t += 2; *t; t++) {
		if (*t != '@') {
			return -1;
		}
		if (t[1] == '?') {
			t++;
		}
		n++;
	}
	return n <= 4 ? n : -1;
}

#define block_imp(...) imp_implementationWithBlock((id)(void *)(__VA_ARGS__))

static IMP
wrapper(struct target *t, IMP was, int n)
{
	SEL sel = sel_registerName(t->sel);

	/* (the original's x0 handed back: void, BOOL and object returns alike) */
	switch (n) {
	case 0: {
		void *(*o)(id, SEL) = (void *(*)(id, SEL))was;
		return block_imp(^void *(id me) { note(t, me, 0, NULL); return o(me, sel); });
	}
	case 1: {
		void *(*o)(id, SEL, id) = (void *(*)(id, SEL, id))was;
		return block_imp(^void *(id me, id a) { id v[1] = {a}; note(t, me, 1, v); return o(me, sel, a); });
	}
	case 2: {
		void *(*o)(id, SEL, id, id) = (void *(*)(id, SEL, id, id))was;
		return block_imp(^void *(id me, id a, id b) { id v[2] = {a, b}; note(t, me, 2, v); return o(me, sel, a, b); });
	}
	case 3: {
		void *(*o)(id, SEL, id, id, id) = (void *(*)(id, SEL, id, id, id))was;
		return block_imp(^void *(id me, id a, id b, id c) { id v[3] = {a, b, c}; note(t, me, 3, v); return o(me, sel, a, b, c); });
	}
	case 4: {
		void *(*o)(id, SEL, id, id, id, id) = (void *(*)(id, SEL, id, id, id, id))was;
		return block_imp(^void *(id me, id a, id b, id c, id d) { id v[4] = {a, b, c, d}; note(t, me, 4, v); return o(me, sel, a, b, c, d); });
	}
	}
	return NULL;
}

static void
types_of(Method m, char *out, size_t size)
{
	const char *t = method_getTypeEncoding(m);
	size_t n = 0;

	for (; t != NULL && *t != '\0' && n + 1 < size; t++) {
		if ((*t < '0' || *t > '9') && strchr("rnNoORV", *t) == NULL) {
			out[n++] = *t;
		}
	}
	out[n] = '\0';
}

static void
install(void)
{
	for (unsigned i = 0; i < TARGETS; i++) {
		struct target *t = &targets[i];
		Class cls;
		Method m;
		int n;

		if (t->done || (cls = objc_getClass(t->cls)) == Nil) {
			continue;
		}
		t->done = true;
		if ((m = class_getInstanceMethod(cls, sel_registerName(t->sel))) == NULL) {
			strlcpy(t->types, "not found", sizeof(t->types));
			continue;
		}
		types_of(m, t->types, sizeof(t->types));
		if ((n = object_arguments(t->types)) < 0) {
			continue;
		}
		if (t->step == ATTEMPT && n == 1) {
			attempt_original = (void (*)(id, SEL, id))method_getImplementation(m);
			method_setImplementation(m, (IMP)attempt_held);
		} else {
			method_setImplementation(m, wrapper(t, method_getImplementation(m), n));
		}
		t->watched = true;
	}
}

static void
summary(void)
{
	static unsigned said_changes = ~0u, rounds;

	install();
	if (rounds++ == 0) {
		for (unsigned i = 0; i < TARGETS; i++) {
			if (!targets[i].watched) {
				say("-[%s %s] %s: not counted", targets[i].cls, targets[i].sel, targets[i].done ? targets[i].types : "class not there");
			}
		}
	}
	if (changes != said_changes) {
		said_changes = changes;
		for (unsigned i = 0; i < TARGETS; i++) {
			struct target *t = &targets[i];
			if (t->count == 0) {
				continue;
			}
			say("%s: %u (nil %u, errors %u); last %s%s%s", t->name, t->count, t->nils, t->errors, t->last,
			    t->last_error[0] ? "; " : "", t->last_error);
		}
		say("capture attempts with the scene not ready %u, in an extended render session %u, waiting for widgets %u "
		    "(that wait taken away)", not_ready, extended, waited_widgets);
	}
	/* (18:35) one short line every round, changed or not: the log keeps only its tail and other daemons' lines push the
	 * detailed ones out (boot-r9-wp27-h.log had none) */
	say("beat %u: kick %u hero %u live %u recv %u (nil %u err %u) enq %u cool %u pui %u start %u attempt %u held %u finish %u (err %u) deact %u",
	    rounds, targets[KICK].count, targets[HERO].count, targets[LIVE].count, targets[RECV].count, targets[RECV].nils,
	    targets[RECV].errors, targets[ENQ].count, targets[COOL].count, targets[PUIENQ].count, targets[START].count,
	    targets[ATTEMPT].count, held_count, targets[FINISH].count, targets[FINISH].errors, targets[DEACT].count);
	if (rounds < 360) {             /* every 10 s for 60 minutes */
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{ summary(); });
	}
}

/* (PosterBoard's frameworks and PosterUIFoundation are mapped with it: the constructor finds the classes; summary()
 * looks again every 10 s for any that were not there -- never from a dyld callback, under dyld's lock) */
__attribute__((constructor)) static void
gallerytrace_init(void)
{
	install();
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{ summary(); });
}
