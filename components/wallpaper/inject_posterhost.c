/*
 * libhakios-posterhost.dylib: the wallpaper editor's HOST side, said (2026-11-27, wallpaper agent).
 *
 * Settings > Wallpaper > Customize on iOS 27 (24A437) is a black screen. What iOS does there, from the classes of
 * PosterBoardUIServices and SpringBoard.framework:
 *   Settings (WallpaperSettings) makes a PRUISModalController with an entry point (PRUISModalEntryPointEditing /
 *   ...EditHomeScreen) and -presentFromWindowScene:. Its own window shows a PRUISInlinePosterEditingViewController,
 *   which asks +[PRUISExternallyHostedPosterEditingService isExternalEditingSupported]: when yes, Settings shows a
 *   placeholder and SpringBoard is asked (-beginEditingWithRequest:completion:) to show the editor --
 *   SBPosterBoardModalEditingManager -> SBPosterEditingTransientOverlayViewController, a transient overlay holding a
 *   PRUISModalRemoteViewController, i.e. an FBScene of PosterBoard's (PBFModalRootViewController) hosted as layers;
 *   when no, Settings hosts that PRUISModalRemoteViewController itself (_fallbackViewController).
 *   Either way the editor's pixels are PosterBoard's window context, drawn by the window server through a layer host,
 *   with the poster extension's editing scene nested in it.
 * The black screen is one of: SpringBoard never shows its overlay (Settings' placeholder left), the scene never
 * connects or is deactivated with an error, it connects but its layers (context ids) are not in the host's tree, or
 * they are and the window server draws nothing of them (16.5's switcher, inject_sb.c). This library says which:
 * each step above once it happens, the deactivation error, and 0.5 s and 3 s after the host's view appears its
 * window, the scene's layers and the layer hosts under it with their context ids (PosterBoard's side says its
 * window's context id: inject_poster.c). Nothing is changed: every replaced method calls what it replaced.
 *
 * Lines "hakios: posterhost(PROCESS): ..." straight to /dev/console (a process given the Metal device has its fd 2
 * in HakiosMetalCA.m's pipe, which keeps only its first 40 lines). Hooks are put in on the main queue, never in the
 * constructor (SpringBoard's UI classes: 16.5's crash loop), and again whenever an image is added until all are in
 * (Settings loads PosterBoardUIServices with the Wallpaper pane). Each method is checked by its type encoding.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define SAID_MAX 400

typedef struct { double x, y, w, h; } rect_t;

static unsigned said;

static void
say(const char *format, ...)
{
	static int fd = -2;
	char line[600];
	int n;
	va_list ap;

	if (said++ >= SAID_MAX) {
		return;
	}
	if (fd == -2) {
		fd = open("/dev/console", O_WRONLY | O_NOCTTY);
	}
	n = snprintf(line, sizeof(line), "hakios: posterhost(%s): ", getprogname());
	va_start(ap, format);
	vsnprintf(line + n, sizeof(line) - (size_t)n, format, ap);
	va_end(ap);
	n = (int)strlen(line);
	if (n > 0 && line[n - 1] != '\n' && n + 1 < (int)sizeof(line)) {
		line[n++] = '\n';
		line[n] = 0;
	}
	write(fd >= 0 ? fd : 2, line, strlen(line));
}

/* an object's description, at most SIZE - 1 characters, on one line */
static const char *
describe(id object, char *out, size_t size)
{
	CFStringRef d;

	if (object == nil) {
		strlcpy(out, "nil", size);
		return out;
	}
	d = CFCopyDescription((CFTypeRef)object);
	if (d == NULL || !CFStringGetCString(d, out, (CFIndex)size, kCFStringEncodingUTF8)) {
		/* (too long for OUT: CFStringGetCString gives nothing; the first SIZE / 2 characters then) */
		out[0] = 0;
		if (d != NULL) {
			CFIndex length = CFStringGetLength(d), take = length < (CFIndex)(size / 2) ? length : (CFIndex)(size / 2);
			CFStringRef head = CFStringCreateWithSubstring(NULL, d, CFRangeMake(0, take));
			if (head != NULL) {
				CFStringGetCString(head, out, (CFIndex)size, kCFStringEncodingUTF8);
				CFRelease(head);
			}
		}
	}
	if (d != NULL) {
		CFRelease(d);
	}
	for (char *c = out; *c; c++) {
		if (*c == '\n' || *c == '\r') {
			*c = ' ';
		}
	}
	return out;
}

static bool
responds(id object, const char *selector)
{
	return object != nil && class_respondsToSelector(object_getClass(object), sel_registerName(selector));
}

static id
send(id object, const char *selector)
{
	return responds(object, selector) ? ((id (*)(id, SEL))objc_msgSend)(object, sel_registerName(selector)) : nil;
}

/* the encoding of SELECTOR's return type on OBJECT's class, first character ('?' when it has none) */
static char
returns(id object, const char *selector)
{
	Method m = object != nil ? class_getInstanceMethod(object_getClass(object), sel_registerName(selector)) : NULL;
	const char *t = m != NULL ? method_getTypeEncoding(m) : NULL;

	while (t != NULL && *t != 0 && strchr("rnNoORV", *t) != NULL) {
		t++;
	}
	return t != NULL && *t != 0 ? *t : '?';
}

static long long
send_integer(id object, const char *selector)
{
	switch (returns(object, selector)) {
	case 'I': return ((unsigned (*)(id, SEL))objc_msgSend)(object, sel_registerName(selector));
	case 'i': return ((int (*)(id, SEL))objc_msgSend)(object, sel_registerName(selector));
	case 'Q': case 'q': case 'L': case 'l':
		return ((long long (*)(id, SEL))objc_msgSend)(object, sel_registerName(selector));
	case 'B': case 'c': case 'C': return ((bool (*)(id, SEL))objc_msgSend)(object, sel_registerName(selector));
	default: return -1;
	}
}

static double
send_double(id object, const char *selector)
{
	switch (returns(object, selector)) {
	case 'd': return ((double (*)(id, SEL))objc_msgSend)(object, sel_registerName(selector));
	case 'f': return ((float (*)(id, SEL))objc_msgSend)(object, sel_registerName(selector));
	default: return -1;
	}
}

static rect_t
send_rect(id object, const char *selector)
{
	rect_t none = {-1, -1, -1, -1};
	return returns(object, selector) == '{' ? ((rect_t (*)(id, SEL))objc_msgSend)(object, sel_registerName(selector)) : none;
}

static id
ivar(id object, const char *name)
{
	Ivar v = object != nil ? class_getInstanceVariable(object_getClass(object), name) : NULL;
	return v != NULL ? object_getIvar(object, v) : nil;
}

/* LAYER and those under it: class, name, frame, hidden, opacity; a layer host's context id. At most LEFT lines. */
static void
walk(id layer, int depth, int *left)
{
	char name[80];
	rect_t f;
	id sublayers;

	if (layer == nil || depth > 14 || *left <= 0) {
		return;
	}
	f = send_rect(layer, "frame");
	describe(send(layer, "name"), name, sizeof(name));
	(*left)--;
	say("  %*s%s \"%s\" %.0f,%.0f %.0fx%.0f hidden %lld opacity %.2f%s%lld\n", depth * 2, "", object_getClassName(layer), name,
	    f.x, f.y, f.w, f.h, send_integer(layer, "isHidden"), send_double(layer, "opacity"),
	    responds(layer, "contextId") ? " CONTEXT " : "", responds(layer, "contextId") ? send_integer(layer, "contextId") : 0LL);
	sublayers = send(layer, "sublayers");
	if (sublayers != nil) {
		CFIndex n = CFArrayGetCount((CFArrayRef)sublayers);
		for (CFIndex i = 0; i < n && *left > 0; i++) {
			walk((id)CFArrayGetValueAtIndex((CFArrayRef)sublayers, i), depth + 1, left);
		}
	}
}

/* what a host view controller has on screen: its window, the hosted scene and its layers, the layers under its view */
static void
dump_host(id controller, const char *when)
{
	char text[300];
	id view = send(controller, "viewIfLoaded"), window = send(view, "window");
	id scene = ivar(controller, "_scene"), presentation = ivar(controller, "_scenePresentationView");
	rect_t wf = send_rect(window, "frame"), vf = send_rect(view, "frame");
	int left = 40;

	say("%s %s (%s): view %.0f,%.0f %.0fx%.0f hidden %lld alpha %.2f; window %s level %.0f hidden %lld alpha %.2f "
	    "%.0fx%.0f context %lld\n", object_getClassName(controller), when, controller ? "" : "nil", vf.x, vf.y, vf.w, vf.h,
	    send_integer(view, "isHidden"), send_double(view, "alpha"), window ? object_getClassName(window) : "none",
	    send_double(window, "windowLevel"), send_integer(window, "isHidden"), send_double(window, "alpha"), wf.w, wf.h,
	    send_integer(window, "_contextId"));
	if (scene != nil) {
		id layers = send(send(scene, "layerManager"), "layers");
		say("  scene %s active %lld content state %lld, client process %s\n",
		    describe(send(scene, "identifier"), text, sizeof(text)), send_integer(scene, "isActive"),
		    send_integer(scene, "contentState"), describe(send(send(scene, "clientProcess"), "bundleIdentifier"),
		    (char[120]){0}, 120));
		if (layers != nil) {
			id all = responds(layers, "array") ? send(layers, "array") : send(layers, "allObjects");
			CFIndex n = all != nil ? CFArrayGetCount((CFArrayRef)all) : 0;
			say("  scene layers: %ld\n", (long)n);
			for (CFIndex i = 0; i < n && i < 8; i++) {
				id l = (id)CFArrayGetValueAtIndex((CFArrayRef)all, i);
				say("    %s context %lld level %.0f type %lld\n", object_getClassName(l), send_integer(l, "contextID"),
				    send_double(l, "level"), send_integer(l, "type"));
			}
		}
	} else {
		say("  no scene (yet)\n");
	}
	walk(send(presentation != nil ? presentation : view, "layer"), 1, &left);
}

static void
dump_later(id controller, double seconds, const char *when)
{
	CFRetain((CFTypeRef)controller);
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(seconds * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
		dump_host(controller, when);
		CFRelease((CFTypeRef)controller);
	});
}

/* ---- the replaced methods: each a block holding its own original ---- */

static bool
types_of(Method m, char *out, size_t size)
{
	const char *t = m ? method_getTypeEncoding(m) : NULL;
	size_t n = 0;

	if (t == NULL) {
		return false;
	}
	for (; *t != '\0' && n + 1 < size; t++) {
		if ((*t < '0' || *t > '9') && strchr("rnNoORV", *t) == NULL) {
			out[n++] = *t;
		}
	}
	out[n] = '\0';
	return true;
}

enum kind { SHOWN, TWO, ONE, BEGIN, SUPPORTED, PLAIN, MOVED };

struct target {
	const char *cls, *sel, *types;
	bool meta;
	enum kind kind;
	bool done;
};

static struct target targets[] = {
	/* Settings' side (and SpringBoard's, where the same classes host the editor) */
	{"PRUISModalController", "presentFromWindowScene:", "v@:@", false, ONE},
	{"PRUISExternallyHostedPosterEditingService", "isExternalEditingSupported", "B@:", true, SUPPORTED},
	{"PRUISExternallyHostedPosterEditingService", "beginEditingWithRequest:completion:", "v@:@@?", false, BEGIN},
	{"PRUISExternallyHostedPosterEditingService", "didEndEditingWithResponse:", "v@:@", false, ONE},
	{"PRUISInlinePosterEditingViewController", "viewDidLoad", "v@:", false, PLAIN},
	{"PRUISInlinePosterEditingViewController", "_getEditingViewControllerIfPossible", "v@:", false, PLAIN},
	{"PRUISInlinePosterEditingViewController", "didEndEditingWithResponse:", "v@:@", false, ONE},
	{"PRUISModalRemoteViewController", "_configureSceneIfNeededWithParentWindow:", "v@:@", false, ONE},
	{"PRUISModalRemoteViewController", "viewDidAppear:", "v@:B", false, SHOWN},
	{"PRUISModalRemoteViewController", "scene:clientDidConnect:", "v@:@@", false, TWO},
	{"PRUISModalRemoteViewController", "sceneDidDeactivate:withError:", "v@:@@", false, TWO},
	{"PRUISModalRemoteViewController", "sendRequestDismissalAction", "v@:", false, PLAIN},
	/* SpringBoard's */
	{"SBPosterBoardModalEditingManager", "beginExternalPosterEditingSessionWithEditingRequest:completion:", "v@:@@?", false, BEGIN},
	{"SBPosterEditingTransientOverlayViewController", "viewDidMoveToWindow:shouldAppearOrDisappear:", "v@:@B", false, MOVED},
	/* PosterBoard's: its modal root (the editor's window, hosted above) and the editing scene of the poster extension
	 * nested in it (a class without one of these says "not found" once) */
	{"PBFModalRootViewController", "viewDidAppear:", "v@:B", false, SHOWN},
	{"PREditingSceneViewController", "viewDidAppear:", "v@:B", false, SHOWN},
	{"PREditingSceneViewController", "scene:clientDidConnect:", "v@:@@", false, TWO},
	{"PREditingSceneViewController", "sceneDidDeactivate:withError:", "v@:@@", false, TWO},
};
#define TARGETS (sizeof(targets) / sizeof(targets[0]))

/* (a block literal as the id imp_implementationWithBlock takes; it copies the block) */
#define block_imp(...) imp_implementationWithBlock((id)(void *)(__VA_ARGS__))

static IMP
replacement(struct target *t, IMP was)
{
	SEL sel = sel_registerName(t->sel);
	const char *name = t->cls, *selector = t->sel;

	switch (t->kind) {
	case SHOWN: {
		void (*original)(id, SEL, bool) = (void (*)(id, SEL, bool))was;
		return block_imp(^(id me, bool animated) {
			original(me, sel, animated);
			dump_host(me, "appeared");
			dump_later(me, 0.5, "0.5 s later");
			dump_later(me, 3.0, "3 s later");
		});
	}
	case TWO: {
		void (*original)(id, SEL, id, id) = (void (*)(id, SEL, id, id))was;
		return block_imp(^(id me, id a, id b) {
			char ta[200], tb[300];
			say("-[%s %s] %s / %s\n", name, selector, describe(a, ta, sizeof(ta)), describe(b, tb, sizeof(tb)));
			original(me, sel, a, b);
			if (strncmp(selector, "scene:clientDidConnect", 22) == 0) {
				dump_later(me, 0.5, "connected + 0.5 s");
			}
		});
	}
	case ONE: {
		void (*original)(id, SEL, id) = (void (*)(id, SEL, id))was;
		return block_imp(^(id me, id a) {
			char ta[300];
			say("-[%s %s] %s\n", name, selector, describe(a, ta, sizeof(ta)));
			original(me, sel, a);
		});
	}
	case BEGIN: {
		void (*original)(id, SEL, id, id) = (void (*)(id, SEL, id, id))was;
		return block_imp(^(id me, id request, id completion) {
			char tr[300];
			say("-[%s %s] request %s, completion %s\n", name, selector, describe(request, tr, sizeof(tr)),
			    completion ? "given" : "none");
			original(me, sel, request, completion);
			say("-[%s %s] returned\n", name, selector);
		});
	}
	case SUPPORTED: {
		bool (*original)(id, SEL) = (bool (*)(id, SEL))was;
		return block_imp(^bool (id me) {
			static int last = -1;
			bool yes = original(me, sel);
			if ((int)yes != last) {
				last = yes;
				say("+[%s %s] = %s (%s)\n", name, selector, yes ? "YES" : "NO",
				    yes ? "SpringBoard shows the editor, Settings a placeholder" : "Settings hosts PosterBoard's scene itself");
			}
			return yes;
		});
	}
	case PLAIN: {
		void (*original)(id, SEL) = (void (*)(id, SEL))was;
		return block_imp(^(id me) {
			say("-[%s %s]\n", name, selector);
			original(me, sel);
		});
	}
	case MOVED: {
		void (*original)(id, SEL, id, bool) = (void (*)(id, SEL, id, bool))was;
		return block_imp(^(id me, id window, bool appear) {
			id remote = ivar(me, "_remoteViewController");
			say("-[%s %s] window %s, appear %d, remote view controller %s\n", name, selector,
			    window ? object_getClassName(window) : "nil", (int)appear, remote ? "there" : "none");
			original(me, sel, window, appear);
		});
	}
	}
	return NULL;
}

static void
install_pass(void)
{
	unsigned done = 0, now = 0;

	for (unsigned i = 0; i < TARGETS; i++) {
		struct target *t = &targets[i];
		Class cls;
		Method m;
		char types[64] = "?";
		bool own = false;
		unsigned n = 0;

		if (t->done) {
			done++;
			continue;
		}
		if ((cls = objc_getClass(t->cls)) == Nil) {
			continue;
		}
		if (t->meta) {
			cls = object_getClass((id)cls);
		}
		t->done = true;
		done++;
		m = class_getInstanceMethod(cls, sel_registerName(t->sel));
		Method *own_methods = m ? class_copyMethodList(cls, &n) : NULL;
		for (unsigned k = 0; k < n; k++) {
			own |= own_methods[k] == m;
		}
		free(own_methods);
		if (m == NULL || !own || !types_of(m, types, sizeof(types)) || strcmp(types, t->types) != 0) {
			say("%c[%s %s] %s, not watched\n", t->meta ? '+' : '-', t->cls, t->sel,
			    m == NULL ? "not found" : !own ? "inherited" : types);
			continue;
		}
		method_setImplementation(m, replacement(t, method_getImplementation(m)));
		now++;
	}
	if (now > 0) {
		say("%u method(s) watched now, %u of %u targets settled\n", now, done, (unsigned)TARGETS);
	}
}

static volatile int pending;
static bool settled;

static void
install_soon(void)
{
	if (settled || __sync_lock_test_and_set(&pending, 1)) {
		return;
	}
	dispatch_async(dispatch_get_main_queue(), ^{
		unsigned left = 0;
		pending = 0;
		install_pass();
		for (unsigned i = 0; i < TARGETS; i++) {
			left += !targets[i].done;
		}
		settled = left == 0;
	});
}

static void
image_added(const struct mach_header *header, intptr_t slide)
{
	(void)header, (void)slide;
	install_soon();
}

__attribute__((constructor)) static void
posterhost_init(void)
{
	/* (the first pass a few seconds in: nothing of UIKit's or SpringBoard's touched while the process starts) */
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 4 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
		say("started; the wallpaper editor's host side is watched as its classes come\n");
		install_pass();
		_dyld_register_func_for_add_image(image_added);
	});
}
