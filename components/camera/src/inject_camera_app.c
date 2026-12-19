/*
 * libhakios-camapp.dylib: Camera.app's preview given a size (iOS 26/27; etc/inject.conf names Camera).
 *
 * The preview is an AVSpatialOverCaptureVideoPreviewLayer whose one sublayer shows the session's image queue
 * (contents a CASlotProxy). AVFoundation sizes that sublayer from the over-capture geometry: the wide camera's
 * frame within the ultra wide's, from their base zoom factors -- and there is one camera here, whose camera
 * information has no base zoom factor (cameracaptured's preview stitcher reads it as 0 too). The size came out
 * 0x0 at the layer's centre (a layer dump on com.hakios.layers, logs/041316-run.log in hakios-sm7325): the frames
 * reached the image queue about 8 a second, cameracaptured and the window server did their work, and the preview
 * was black. A sublayer of the preview layer given an empty or NaN size takes the preview layer's bounds instead:
 * the picture fills the preview, as AVLayerVideoGravityResizeAspectFill would with one camera.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <fcntl.h>
#include <math.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct { double x, y, w, h; } rect;

static void
say(const char *format, ...)
{
	char line[512];
	va_list ap;
	int fd;

	va_start(ap, format);
	vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	fd = open("/dev/console", O_WRONLY | O_NOCTTY);
	if (fd >= 0) {
		write(fd, line, strlen(line));
		close(fd);
	}
}

static Class preview_class;

static bool
usable(rect r)
{
	return isfinite(r.x) && isfinite(r.y) && isfinite(r.w) && isfinite(r.h) && r.w > 0 && r.h > 0;
}

static void (*original_set_bounds)(id, SEL, rect);
static void (*original_set_frame)(id, SEL, rect);

static bool
is_preview(id layer)
{
	for (Class c = object_getClass(layer); c != Nil; c = class_getSuperclass(c)) {
		if (c == preview_class) {
			return true;
		}
	}
	return false;
}

static bool
fix(id self, rect *r, const char *what)
{
	static int told;
	id super;
	rect bounds;

	if (usable(*r) || preview_class == Nil) {
		return false;
	}
	super = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("superlayer"));
	if (super == nil || !is_preview(super)) {
		return false;
	}
	bounds = ((rect (*)(id, SEL))objc_msgSend)(super, sel_registerName("bounds"));
	if (!usable(bounds)) {
		return false;
	}
	if (!told) {
		told = 1;
		say("hakios: Camera: the preview's picture layer was given %s %g,%g %gx%g: the preview layer's %gx%g instead\n", what,
		    r->x, r->y, r->w, r->h, bounds.w, bounds.h);
	}
	*r = bounds;
	return true;
}

static void
set_bounds(id self, SEL sel, rect r)
{
	(void)fix(self, &r, "bounds");
	original_set_bounds(self, sel, r);
}

static void
set_frame(id self, SEL sel, rect r)
{
	(void)fix(self, &r, "frame");
	original_set_frame(self, sel, r);
}

/*
 * And where AVFoundation gives the sublayer no size at all (it stays at its first, 0x0), at the preview layer's
 * layout: each sublayer without a usable size gets the preview layer's bounds, centred.
 */
typedef void (*layout_fn)(id, SEL);
static layout_fn original_layouts[2];
static Class layout_classes[2];

static char sized_here;

static void
fix_sublayers(id self)
{
	static int told;
	rect bounds = ((rect (*)(id, SEL))objc_msgSend)(self, sel_registerName("bounds"));
	id sublayers = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("sublayers"));
	long count = sublayers != nil ? ((long (*)(id, SEL))objc_msgSend)(sublayers, sel_registerName("count")) : 0;

	if (!usable(bounds)) {
		return;
	}
	for (long i = 0; i < count; i++) {
		id sub = ((id (*)(id, SEL, long))objc_msgSend)(sublayers, sel_registerName("objectAtIndex:"), i);
		rect b = ((rect (*)(id, SEL))objc_msgSend)(sub, sel_registerName("bounds"));
		struct { double x, y; } centre = { bounds.x + bounds.w / 2, bounds.y + bounds.h / 2 };

		/* (one that was given the preview's size here keeps following it: a later size of the preview's would stretch it) */
		bool ours = objc_getAssociatedObject(sub, &sized_here) != nil;

		if (usable(b) && (!ours || (b.w == bounds.w && b.h == bounds.h))) {
			continue;
		}
		if (!ours) {
			objc_setAssociatedObject(sub, &sized_here, sub, OBJC_ASSOCIATION_ASSIGN);
		}
		if (told < 12) {
			told++;
			say("hakios: Camera: the preview's sublayer %s had bounds %g,%g %gx%g at layout: the preview's %gx%g instead\n",
			    object_getClassName(sub), b.x, b.y, b.w, b.h, bounds.w, bounds.h);
		}
		original_set_bounds(sub, sel_registerName("setBounds:"), (rect){ 0, 0, bounds.w, bounds.h });
		((void (*)(id, SEL, typeof(centre)))objc_msgSend)(sub, sel_registerName("setPosition:"), centre);
	}
}

/* the preview's geometry on the screen, each time it is another: what a circle in the picture becomes (popsicle, 11-25) */
static void
tell(id self)
{
	static rect last, last_sub;
	static unsigned told;
	rect bounds = ((rect (*)(id, SEL))objc_msgSend)(self, sel_registerName("bounds"));
	id sublayers = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("sublayers"));
	long count = sublayers != nil ? ((long (*)(id, SEL))objc_msgSend)(sublayers, sel_registerName("count")) : 0;
	id sub = count > 0 ? ((id (*)(id, SEL, long))objc_msgSend)(sublayers, sel_registerName("objectAtIndex:"), 0) : nil;
	rect b = { 0 }, f;
	char gravity[64] = "", contents[64] = "";
	id value;

	if (told >= 24) {
		return;
	}
	if (sub != nil) {
		b = ((rect (*)(id, SEL))objc_msgSend)(sub, sel_registerName("bounds"));
	}
	if (memcmp(&last, &bounds, sizeof(last)) == 0 && memcmp(&last_sub, &b, sizeof(last_sub)) == 0) {
		return;
	}
	last = bounds;
	last_sub = b;
	told++;
	f = ((rect (*)(id, SEL, rect, id))objc_msgSend)(self, sel_registerName("convertRect:toLayer:"), bounds, nil);
	value = class_respondsToSelector(object_getClass(self), sel_registerName("videoGravity")) ?
	    ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("videoGravity")) : nil;
	if (value != nil) {
		((BOOL (*)(id, SEL, char *, unsigned long, unsigned long))objc_msgSend)(value, sel_registerName("getCString:maxLength:encoding:"), gravity,
		    sizeof(gravity), 4);
	}
	value = sub != nil ? ((id (*)(id, SEL))objc_msgSend)(sub, sel_registerName("contentsGravity")) : nil;
	if (value != nil) {
		((BOOL (*)(id, SEL, char *, unsigned long, unsigned long))objc_msgSend)(value, sel_registerName("getCString:maxLength:encoding:"),
		    contents, sizeof(contents), 4);
	}
	say("hakios: Camera: preview geometry: %s bounds %gx%g, on the window %g,%g %gx%g, gravity %s; its picture layer %gx%g, "
	    "contents %s\n", object_getClassName(self), bounds.w, bounds.h, f.x, f.y, f.w, f.h, gravity, b.w, b.h, contents);
}

static void
layout_0(id self, SEL sel)
{
	original_layouts[0](self, sel);
	fix_sublayers(self);
	tell(self);
}

static void
layout_1(id self, SEL sel)
{
	original_layouts[1](self, sel);
	fix_sublayers(self);
	tell(self);
}

typedef void (*add_fn)(id, SEL, id);
typedef void (*insert_fn)(id, SEL, id, unsigned);
static add_fn original_add;
static insert_fn original_insert;

static void
add_sublayer(id self, SEL sel, id layer)
{
	original_add(self, sel, layer);
	fix_sublayers(self);
}

static void
insert_sublayer(id self, SEL sel, id layer, unsigned index)
{
	original_insert(self, sel, layer, index);
	fix_sublayers(self);
}

static void
hook_layout(void)
{
	static const char *const names[2] = { "AVCaptureVideoPreviewLayer", "AVSpatialOverCaptureVideoPreviewLayer" };
	static const IMP with[2] = { (IMP)layout_0, (IMP)layout_1 };
	SEL layout = sel_registerName("layoutSublayers");

	for (int i = 0; i < 2; i++) {
		Class c = objc_getClass(names[i]);
		Method m = c != Nil ? class_getInstanceMethod(c, layout) : NULL;

		if (m == NULL) {
			continue;
		}
		/* (a method of its own, or one it inherits: the latter is added to the class, not replaced in CALayer) */
		if (class_addMethod(c, layout, with[i], method_getTypeEncoding(m))) {
			original_layouts[i] = (layout_fn)method_getImplementation(m);
		} else {
			original_layouts[i] = (layout_fn)method_setImplementation(m, with[i]);
		}
		layout_classes[i] = c;
	}
	{
		Class c = objc_getClass("AVCaptureVideoPreviewLayer");
		SEL add = sel_registerName("addSublayer:"), insert = sel_registerName("insertSublayer:atIndex:");
		Method a = c != Nil ? class_getInstanceMethod(c, add) : NULL, n = c != Nil ? class_getInstanceMethod(c, insert) : NULL;

		if (a != NULL) {
			original_add = (add_fn)method_getImplementation(a);
			if (!class_addMethod(c, add, (IMP)add_sublayer, method_getTypeEncoding(a))) {
				original_add = (add_fn)method_setImplementation(a, (IMP)add_sublayer);
			}
		}
		if (n != NULL) {
			original_insert = (insert_fn)method_getImplementation(n);
			if (!class_addMethod(c, insert, (IMP)insert_sublayer, method_getTypeEncoding(n))) {
				original_insert = (insert_fn)method_setImplementation(n, (IMP)insert_sublayer);
			}
		}
	}
}

/*
 * (2026-12-01) The Camera app opens at 2x: it sets -[AVCaptureDevice videoZoomFactor] to 2.0 when the stream starts
 * ("stream: zoom 2.00x"), where 1.0 is the full wide frame the owner wants. Only the app's OWN default is changed: the
 * FIRST set to 2x-or-more (its startup default, whenever in the slow start it comes) is turned into 1.0, once; every set
 * after it -- the owner's tap to 2x once the preview is up (~7 s) -- passes through unchanged. The one override is also
 * only taken in the first 30 s, so a 2x chosen much later is never mistaken for the default.
 */
#include <time.h>
#define ZOOM_DEFAULT_GUARD_S    30.0

static double (*original_set_zoom)(id, SEL, double);     /* the method returns void; the double is its argument */
static double launch_seconds;
static bool default_zoom_done;

static double
now_seconds(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

/* the startup default is taken once: a set OR a ramp to 2x-or-more, early -> 1.0x; the owner's later 2x passes */
static bool
take_default(double factor, const char *how)
{
	if (!default_zoom_done && factor >= 1.75 && now_seconds() - launch_seconds < ZOOM_DEFAULT_GUARD_S) {
		default_zoom_done = true;
		say("hakios: Camera: the app's startup default zoom (%s %.2fx) -> 1.0x (opens at the full wide; a later tap to 2x passes)\n",
		    how, factor);
		return true;
	}
	return false;
}

static void
set_video_zoom_factor(id self, SEL sel, double factor)
{
	if (take_default(factor, "set")) {
		factor = 1.0;
	}
	((void (*)(id, SEL, double))original_set_zoom)(self, sel, factor);
}

/* -[AVCaptureDevice rampToVideoZoomFactor:withRate:] -- the Camera app's smooth zoom (it ramps to 2x at startup) */
static void (*original_ramp_zoom)(id, SEL, double, float);
static void
ramp_to_video_zoom_factor(id self, SEL sel, double factor, float rate)
{
	if (take_default(factor, "ramp")) {
		/* to 1.0 at the fastest rate (or a plain set if that hook took): the preview opens at the wide, no visible ramp */
		if (original_set_zoom != NULL) {
			((void (*)(id, SEL, double))original_set_zoom)(self, sel_registerName("setVideoZoomFactor:"), 1.0);
		} else {
			original_ramp_zoom(self, sel, 1.0, 1e9f);
		}
		return;
	}
	original_ramp_zoom(self, sel, factor, rate);
}

static IMP
hook_method(Class c, const char *name, IMP mine, const char *want)
{
	Method m = c != Nil ? class_getInstanceMethod(c, sel_registerName(name)) : NULL;

	if (m == NULL || strcmp(method_getTypeEncoding(m) ?: "", want) != 0) {
		say("hakios: Camera: -[AVCaptureDevice %s] %s (%s): left alone\n", name, m ? "has another shape" : "missing",
		    m ? method_getTypeEncoding(m) : "");
		return NULL;
	}
	return method_setImplementation(m, mine);
}

static void
hook_default_zoom(void)
{
	Class dev = objc_getClass("AVCaptureDevice");

	original_set_zoom = (double (*)(id, SEL, double))hook_method(dev, "setVideoZoomFactor:", (IMP)set_video_zoom_factor, "v24@0:8d16");
	original_ramp_zoom = (void (*)(id, SEL, double, float))hook_method(dev, "rampToVideoZoomFactor:withRate:",
	    (IMP)ramp_to_video_zoom_factor, "v28@0:8d16f24");
	if (original_set_zoom != NULL || original_ramp_zoom != NULL) {
		say("hakios: Camera: the app's startup zoom is forced to 1.0x (opens at the full wide, not 2x)\n");
	}
}

/*
 * (12-03) The zoom LABEL. The app opens at videoZoomFactor 2.0 (the iPhone 11's Dual Wide numbers: 1.0 = the ultra wide,
 * 2.0 = the wide), and its label is videoZoomFactor x -[AVCaptureDevice displayVideoZoomFactorMultiplier]. AVFCapture's
 * -[AVCaptureFigVideoDevice _initWithFigCaptureSource:] sets that multiplier to 0.5 only for an UltraWide / DualWide /
 * Triple device type (Telephoto: the gestalt's relative zoom), 1.0 otherwise -- ours is a plain wide-angle device, so the
 * label said "2x" at the wide's whole frame, where the owner's iPhone says "1x". The back camera's multiplier is 0.5 here:
 * "1x" at the wide, "0.5x" at ZoomFactor 1.0 (camera_device.c: the ultra wide's sensor below 2.0; its whole frame is
 * ZoomFactor ~1.55 = "0.77x", the real 17.7 mm against the wide's 23 mm). Boot-arg cam_mult=0: left at Apple's.
 * The device's zoom numbers are said on the console once a second while they change (the first 2 minutes).
 */
#include <dlfcn.h>
#include <pthread.h>
#include <sys/sysctl.h>

static double (*original_multiplier)(id, SEL);

static long
position_of(id device)
{
	SEL sel = sel_registerName("position");

	return class_respondsToSelector(object_getClass(device), sel) ? ((long (*)(id, SEL))objc_msgSend)(device, sel) : 0;
}

static double
display_multiplier(id self, SEL sel)
{
	if (position_of(self) == 1) {           /* AVCaptureDevicePositionBack */
		return 0.5;
	}
	return original_multiplier(self, sel);
}

static bool
boot_arg_off(const char *name)
{
	char args[1024] = "", key[64];
	size_t n = sizeof(args) - 1;

	if (sysctlbyname("kern.bootargs", args, &n, NULL, 0) != 0) {
		return false;
	}
	snprintf(key, sizeof(key), "%s=0", name);
	for (char *p = strstr(args, key); p != NULL; p = strstr(p + 1, key)) {
		if ((p == args || p[-1] == ' ') && (p[strlen(key)] == ' ' || p[strlen(key)] == 0)) {
			return true;
		}
	}
	return false;
}

/*
 * (12-03 all118 run: the multiplier above is not what the app labels by -- it read "2x" at videoZoomFactor 2.0 with the
 * multiplier at 0.5.) CameraUI's CAMZoomControl labels by its own two lists: _zoomFactors (the device's videoZoomFactor of
 * each zoom point) and _displayZoomFactors (each one's label); -[CAMZoomControl _displayZoomValueForZoomFactor:] and the
 * inverse interpolate between them. Ours came out the same list twice (2.0 -> "2x", 1.0 -> "1x"): a plain wide-angle
 * device. Such a pair of lists, with a 2.0 in it, gets labels of half: "1x" at 2.0 (the wide's whole frame), "0.5x" at 1.0
 * (camera_device.c: the ultra wide). Every list set is said once on the console.
 */
static void (*original_set_display_factors)(id, SEL, id);
static void (*original_set_zoom_factors)(id, SEL, id);

static long
array_count(id a)
{
	return a != nil ? ((long (*)(id, SEL))objc_msgSend)(a, sel_registerName("count")) : 0;
}

static double
array_double(id a, long i)
{
	id n = ((id (*)(id, SEL, long))objc_msgSend)(a, sel_registerName("objectAtIndex:"), i);

	return n != nil ? ((double (*)(id, SEL))objc_msgSend)(n, sel_registerName("doubleValue")) : 0;
}

static void
array_text(id a, char *out, size_t size)
{
	size_t used = 0;

	out[0] = 0;
	for (long i = 0, n = array_count(a); i < n && used + 12 < size; i++) {
		used += (size_t)snprintf(out + used, size - used, "%s%.3g", i ? " " : "", array_double(a, i));
	}
}

/*
 * (12-03 all119 run) The lists the app gives the control: [1 5] / [1 5] for our plain wide-angle back camera ("2x" at the
 * open's 2.0), and [1 2 10] / [0.5 1 5] -- a triple camera's, in the ultra wide's units -- for another of its controls. The
 * back camera here IS three (camera_device.c: the ultra wide below 2.0, the wide 2.0 .. 10, the tele 5.016x the wide from
 * 10), so the plain list becomes the triple's: buttons "0.5", "1", "5", the dial's labels between them alike.
 */
static id
number_array(const double *v, long n)
{
	Class num = objc_getClass("NSNumber"), arr = objc_getClass("NSArray");
	id items[8];

	if (n > 8 || num == Nil || arr == Nil) {
		return nil;
	}
	for (long i = 0; i < n; i++) {
		items[i] = ((id (*)(id, SEL, double))objc_msgSend)((id)num, sel_registerName("numberWithDouble:"), v[i]);
	}
	return ((id (*)(id, SEL, const id *, unsigned long))objc_msgSend)((id)arr, sel_registerName("arrayWithObjects:count:"), items,
	    (unsigned long)n);
}

static bool
array_is(id a, const double *v, long n)
{
	if (array_count(a) != n) {
		return false;
	}
	for (long i = 0; i < n; i++) {
		if (fabs(array_double(a, i) - v[i]) > 1e-6) {
			return false;
		}
	}
	return true;
}

static bool label_fix = true, fixing;

/*
 * (12-03, owner: "the selfie camera is super zoomed in now -- put the SELFIE camera ONLY back how it was") The zoom hooks
 * below are the BACK camera's (three sensors behind one): with the front camera open the app gets its own answers again.
 * Which camera is open: the device of the last AVCaptureDeviceInput the app made (CAMCaptureEngine makes one at each
 * switch). Until one is made: the back.
 */
static volatile bool front_open;

static bool
back_open(void)
{
	return !front_open;
}

/*
 * (12-03 all121: with the most zoom 40 the plain list is [1 40] -- the list ENDS at the most zoom -- and [1 5] matched no more.)
 * The control's lists, once either is set: [1 M] (labels the same or half -- the multiplier) becomes the triple camera's
 * [1 2 10 M] / [0.5 1 5 M/2]; [1 2 M] / [0.5 1 M/2] (the app's own for its dual device) gets the tele's point 10 / 5 too.
 */
static void
zoom_points_fix(id self)
{
	id zooms = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("_zoomFactors"));
	id labels = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("_displayZoomFactors"));
	long n = array_count(zooms);
	char z[160], d[160];

	array_text(zooms, z, sizeof(z));
	array_text(labels, d, sizeof(d));
	if (!label_fix || fixing) {
		return;
	}

	double most = n > 0 ? array_double(zooms, n - 1) : 0;
	double first = n > 0 ? array_double(zooms, 0) : 0;
	bool plain = n == 2 && fabs(first - 1) < 1e-6 && most > 10;
	bool dual = n == 3 && fabs(first - 1) < 1e-6 && fabs(array_double(zooms, 1) - 2) < 1e-6 && most > 10;

	if (plain || dual) {
		double tz[4] = { 1, 2, 10, most }, tl[4] = { 0.5, 1, 5, most / 2 };

		if (array_is(zooms, tz, 4) && array_is(labels, tl, 4)) {
			return;
		}
		fixing = true;
		original_set_zoom_factors(self, sel_registerName("_setZoomFactors:"), number_array(tz, 4));
		original_set_display_factors(self, sel_registerName("_setDisplayZoomFactors:"), number_array(tl, 4));
		fixing = false;
		say("hakios: Camera: zoom points: factors [%s] labels [%s] -> the triple camera's [1 2 10 %g] / [0.5 1 5 %g]\n", z, d, most,
		    most / 2);
	} else if (n == 4 && fabs(array_double(zooms, 2) - 10) < 1e-6 && array_count(labels) != 4) {
		/* (ours, its labels set again by the app alone) */
		double tl[4] = { 0.5, 1, 5, most / 2 };

		fixing = true;
		original_set_display_factors(self, sel_registerName("_setDisplayZoomFactors:"), number_array(tl, 4));
		fixing = false;
		say("hakios: Camera: zoom points: labels [%s] for [%s] -> [0.5 1 5 %g]\n", d, z, most / 2);
	} else {
		say("hakios: Camera: zoom points: factors [%s] labels [%s] (left)\n", z, d);
	}
}

/*
 * (12-03 all120: the dial stopped at "2.5x" and the "5" button was off) The app's own most for the device:
 * -[CAMCaptureCapabilities maximumZoomFactorForMode:device:videoConfiguration:videoStabilizationStrength:shouldResolveDevice:]
 * answered 5.0 for our plain back camera. The back camera here has the telephoto at 10 (camera_device.c): its most is 40
 * ("20x", the tele's middle quarter). Not the front (CAMCaptureDevice 1). Each mode/device answered is said once.
 */
#define BACK_MAX_ZOOM   40.0

static double (*original_max_zoom)(id, SEL, long, long, long, long, bool);

/*
 * (12-03, owner: the selfie camera zoomed in hugely, photos black: the app opened the FRONT camera at the back's most, 40)
 * A CAMCaptureDevice of the back: CameraUI's own CAMCaptureDevicePositionForDevice() (0 back, 1 front: devices 1 and 8-12
 * are front ones, its table) -- "device != 1" let the front's other numbers through. Not found: none is taken for a back one.
 */
static bool
back_device(long device)
{
	static long (*position_for)(long);
	static bool looked;

	if (!looked) {
		looked = true;
		position_for = (long (*)(long))dlsym(RTLD_DEFAULT, "CAMCaptureDevicePositionForDevice");
	}
	if (position_for != NULL) {
		return position_for(device) == 0;
	}
	/* (its table in 27.0 24A437: devices 1..13 -> 1 0 0 0 0 0 0 1 1 1 1 1 2; 0 and the rest: 0) */
	return !(device == 1 || (device >= 8 && device <= 13));
}

static double
max_zoom(id self, SEL sel, long mode, long device, long video, long stabilization, bool resolve)
{
	static long said[16][2];
	static int nsaid;
	double r = original_max_zoom(self, sel, mode, device, video, stabilization, resolve), out = r;
	bool known = false;

	if (label_fix && back_open() && back_device(device) && r > 1.0 && r < BACK_MAX_ZOOM) {
		out = BACK_MAX_ZOOM;
	}
	for (int i = 0; i < nsaid; i++) {
		known |= said[i][0] == mode && said[i][1] == device;
	}
	if (!known && nsaid < 16) {
		said[nsaid][0] = mode;
		said[nsaid][1] = device;
		nsaid++;
		say("hakios: Camera: the most zoom for mode %ld device %ld: %.2f -> %.2f\n", mode, device, r, out);
	}
	return out;
}

static void
set_display_zoom_factors(id self, SEL sel, id labels)
{
	original_set_display_factors(self, sel, labels);
	zoom_points_fix(self);
}

static void
set_zoom_factors(id self, SEL sel, id zooms)
{
	original_set_zoom_factors(self, sel, zooms);
	zoom_points_fix(self);
}

/*
 * (12-03 all122: the setters above fought the app -- it set [1 40] again and again, the two lists apart in between: the
 * camera opened at 0.5 and the buttons did nothing.) Now the app's lists are kept as it sets them, and what the control
 * READS is the triple camera's whenever they are a plain [1 M] or a dual [1 2 M]: both getters, always the same pair.
 */
static id (*original_get_zooms)(id, SEL);
static id (*original_get_labels)(id, SEL);

static bool
triple_for(id zooms, double *most)
{
	long n = array_count(zooms);
	double first = n > 0 ? array_double(zooms, 0) : 0;

	*most = n > 0 ? array_double(zooms, n - 1) : 0;
	if (!label_fix || !back_open() || fabs(first - 1) > 1e-6 || *most <= 10) {
		return false;
	}
	return n == 2 || (n == 3 && fabs(array_double(zooms, 1) - 2) < 1e-6);
}

static id
get_zoom_factors(id self, SEL sel)
{
	id zooms = original_get_zooms(self, sel);
	double most;

	if (triple_for(zooms, &most)) {
		double tz[4] = { 1, 2, 10, most };

		return number_array(tz, 4);
	}
	return zooms;
}

static id
get_display_zoom_factors(id self, SEL sel)
{
	id zooms = original_get_zooms(self, sel_registerName("_zoomFactors"));
	double most;

	if (triple_for(zooms, &most)) {
		double tl[4] = { 0.5, 1, 5, most / 2 };

		return number_array(tl, 4);
	}
	return original_get_labels(self, sel);
}

/*
 * -[CAMViewfinderViewController _zoomFactorForSelectButtonDisplayZoomFactor:device:]: a button's label to the device's zoom.
 * The back camera's zoom is twice its label ("0.5" -> 1.0 the ultra wide, "1" -> 2.0 the wide, "5" -> 10 the tele).
 */
static double (*original_button_zoom)(id, SEL, double, long);
static int buttons_said;

static double
button_zoom(id self, SEL sel, double label, long device)
{
	double r = original_button_zoom(self, sel, label, device), out = label_fix && back_open() && back_device(device) ? label * 2 : r;

	if (buttons_said++ < 20) {
		say("hakios: Camera: button %.2fx on device %ld: zoom %.2f -> %.2f\n", label, device, r, out);
	}
	return out;
}

/*
 * The opening zoom: the back camera's first zoom set below 1.5 in the first 10 s of the app is its "1x" asked through a
 * list it had not yet: 2.0 (the wide), once. Every set is said (the first 30).
 */
static void (*original_fig_set_zoom)(id, SEL, double);
static void (*original_fig_ramp_zoom)(id, SEL, double, float);
static bool opening_done;
static int zoom_sets_said;

static double
opening_zoom(id self, double factor, const char *how)
{
	double out = factor;
	long position = position_of(self);

	/* (12-03: the camera the app zooms is the one open -- the front's lists and labels are then the app's own) */
	if (position == 1 || position == 2) {
		front_open = position == 2;
	}
	if (label_fix && !opening_done && position == 1 && now_seconds() - launch_seconds < 10) {
		opening_done = true;
		if (factor < 1.5) {
			out = 2.0;
		}
	}
	if (zoom_sets_said++ < 30) {
		say("hakios: Camera: %s zoom %.3f -> %.3f\n", how, factor, out);
	}
	return out;
}

static void
fig_set_zoom(id self, SEL sel, double factor)
{
	original_fig_set_zoom(self, sel, opening_zoom(self, factor, "set"));
}

static void
fig_ramp_zoom(id self, SEL sel, double factor, float rate)
{
	original_fig_ramp_zoom(self, sel, opening_zoom(self, factor, "ramp"), rate);
}

/* -[AVCaptureDeviceInput initWithDevice:error:]: the camera the app opens (front_open) */
static id (*original_input_init)(id, SEL, id, id *);

static id
input_init(id self, SEL sel, id device, id *error)
{
	if (device != nil) {
		long position = position_of(device);

		if (position == 1 || position == 2) {
			bool front = position == 2;

			if (front != front_open) {
				say("hakios: Camera: the %s camera opened: the back's zoom hooks %s\n", front ? "front" : "back",
				    front ? "step aside" : "on");
			}
			front_open = front;
		}
	}
	return original_input_init(self, sel, device, error);
}

static IMP
hook_in(const char *class_name, const char *name, IMP mine)
{
	Class c = objc_getClass(class_name);
	Method m = c != Nil ? class_getInstanceMethod(c, sel_registerName(name)) : NULL;

	if (m == NULL) {
		say("hakios: Camera: no -[%s %s]: left alone\n", class_name, name);
		return NULL;
	}
	return method_setImplementation(m, mine);
}

static bool
hook_multiplier(void)
{
	Class c = objc_getClass("AVCaptureFigVideoDevice");
	Class zc = objc_getClass("CAMZoomControl");
	Method m = c != Nil ? class_getInstanceMethod(c, sel_registerName("displayVideoZoomFactorMultiplier")) : NULL;
	Method sd = zc != Nil ? class_getInstanceMethod(zc, sel_registerName("_setDisplayZoomFactors:")) : NULL;
	Method sz = zc != Nil ? class_getInstanceMethod(zc, sel_registerName("_setZoomFactors:")) : NULL;

	if (m == NULL || sd == NULL || sz == NULL) {
		return false;
	}
	{
		Class cc = objc_getClass("CAMCaptureCapabilities");
		Method mz = cc != Nil ? class_getInstanceMethod(cc, sel_registerName("maximumZoomFactorForMode:device:videoConfiguration:"
		    "videoStabilizationStrength:shouldResolveDevice:")) : NULL;

		if (mz != NULL) {
			original_max_zoom = (double (*)(id, SEL, long, long, long, long, bool))method_setImplementation(mz, (IMP)max_zoom);
		} else {
			say("hakios: Camera: no -[CAMCaptureCapabilities maximumZoomFactorForMode:...]: the most zoom left as it is\n");
		}
	}
	original_multiplier = (double (*)(id, SEL))method_setImplementation(m, (IMP)display_multiplier);
	/* (12-03 all123: the getters, not the setters -- see get_zoom_factors) */
	(void)sd;
	(void)sz;
	(void)set_display_zoom_factors;
	(void)set_zoom_factors;
	original_get_zooms = (id (*)(id, SEL))hook_in("CAMZoomControl", "_zoomFactors", (IMP)get_zoom_factors);
	original_get_labels = (id (*)(id, SEL))hook_in("CAMZoomControl", "_displayZoomFactors", (IMP)get_display_zoom_factors);
	if (original_get_zooms == NULL || original_get_labels == NULL) {
		say("hakios: Camera: the zoom control's lists cannot be read here: the labels left as they are\n");
		label_fix = false;
	}
	original_input_init = (id (*)(id, SEL, id, id *))hook_in("AVCaptureDeviceInput", "initWithDevice:error:", (IMP)input_init);
	original_button_zoom = (double (*)(id, SEL, double, long))hook_in("CAMViewfinderViewController",
	    "_zoomFactorForSelectButtonDisplayZoomFactor:device:", (IMP)button_zoom);
	original_fig_set_zoom = (void (*)(id, SEL, double))hook_in("AVCaptureFigVideoDevice", "setVideoZoomFactor:", (IMP)fig_set_zoom);
	original_fig_ramp_zoom = (void (*)(id, SEL, double, float))hook_in("AVCaptureFigVideoDevice", "rampToVideoZoomFactor:withRate:",
	    (IMP)fig_ramp_zoom);
	say("hakios: Camera: zoom labels: the back camera's halved (\"1x\" = the wide at 2.0, \"0.5x\" = the ultra wide at 1.0)\n");
	return true;
}

static void
cstring_of(id s, char *out, size_t size)
{
	out[0] = 0;
	if (s != nil) {
		CFStringGetCString((CFStringRef)s, out, (CFIndex)size, kCFStringEncodingUTF8);
	}
}

static void *
zoom_watch(void *arg)
{
	bool multiplier = arg != NULL, hooked = false;
	double last_zoom = -1, last_mult = -1;
	id *media = dlsym(RTLD_DEFAULT, "AVMediaTypeVideo");

	for (int tick = 0; tick < 2400; tick++) {         /* (50 ms ticks: the hook early; the numbers once a second) */
		if (multiplier && !hooked) {
			hooked = hook_multiplier();
		}
		usleep(50000);
		if (tick % 20 != 19 || media == NULL || *media == nil) {
			if (media == NULL) {
				media = dlsym(RTLD_DEFAULT, "AVMediaTypeVideo");
			}
			continue;
		}
		Class dc = objc_getClass("AVCaptureDevice");
		id dev = dc != Nil ? ((id (*)(id, SEL, id))objc_msgSend)((id)dc, sel_registerName("defaultDeviceWithMediaType:"), *media) : nil;

		if (dev == nil) {
			continue;
		}
		double zoom = ((double (*)(id, SEL))objc_msgSend)(dev, sel_registerName("videoZoomFactor"));
		double mult = ((double (*)(id, SEL))objc_msgSend)(dev, sel_registerName("displayVideoZoomFactorMultiplier"));

		if (zoom != last_zoom || mult != last_mult) {
			char type[96];
			double lo = ((double (*)(id, SEL))objc_msgSend)(dev, sel_registerName("minAvailableVideoZoomFactor"));
			double hi = ((double (*)(id, SEL))objc_msgSend)(dev, sel_registerName("maxAvailableVideoZoomFactor"));

			cstring_of(((id (*)(id, SEL))objc_msgSend)(dev, sel_registerName("deviceType")), type, sizeof(type));
			say("hakios: Camera: device %s position %ld: videoZoomFactor %.3f x multiplier %.2f = label %.2fx (range %.2f .. %.2f)\n",
			    type, position_of(dev), zoom, mult, zoom * mult, lo, hi);
			last_zoom = zoom;
			last_mult = mult;
		}
	}
	return NULL;
}

__attribute__((constructor))
static void
camera_app_init(void)
{
	const char *name = getprogname();
	Class layer = objc_getClass("CALayer");
	Method bounds, frame;

	if (name == NULL || strcmp(name, "Camera") != 0 || layer == Nil) {
		return;
	}
	launch_seconds = now_seconds();
	/*
	 * (12-03) hook_default_zoom() no longer: the app's 2.0 at the open IS the wide's whole frame ("1x" with the multiplier
	 * above), and 1.0 is now the ultra wide's (camera_device.c)
	 */
	(void)hook_default_zoom;
	{
		pthread_t t;
		bool multiplier = !boot_arg_off("cam_mult");

		if (pthread_create(&t, NULL, zoom_watch, multiplier ? (void *)1 : NULL) == 0) {
			pthread_detach(t);
		}
	}
	preview_class = objc_getClass("AVCaptureVideoPreviewLayer");
	bounds = class_getInstanceMethod(layer, sel_registerName("setBounds:"));
	frame = class_getInstanceMethod(layer, sel_registerName("setFrame:"));
	if (preview_class == Nil || bounds == NULL || frame == NULL) {
		say("hakios: Camera: no AVCaptureVideoPreviewLayer or CALayer setters here: the preview is left alone\n");
		return;
	}
	original_set_bounds = (void (*)(id, SEL, rect))method_setImplementation(bounds, (IMP)set_bounds);
	original_set_frame = (void (*)(id, SEL, rect))method_setImplementation(frame, (IMP)set_frame);
	hook_layout();
	say("hakios: Camera: a sublayer of the preview layer without a size takes the preview's\n");
}
