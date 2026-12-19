/*
 * Settings' row icons, looked at (2026-11-24): libhakios-prefsicons.dylib, put into Settings (Preferences) by the kernel
 * (etc/inject.conf). Settings showed some top-level rows without their icon (Wi-Fi, Bluetooth, Battery, Camera, Sounds,
 * Focus, Privacy ...) and others with it (Airplane Mode, General, Appearance). Every one of them is a "graphic icon"
 * (com.apple.graphic-icon.NAME: an SF Symbol on a coloured tile, MobileCoreTypes' Info.plist), drawn by IconServices;
 * Settings' own pre-drawn cache is gone in 27 (+[PKIconImageCache settingsIconCacheWithScale:] answers nil), so each cell
 * asks -[PSTableCell loadISIconFromSpecifier:] (a fast path when IconServices has the image already, else an operation
 * that draws it and sets it on the main queue).
 *
 * This only looks, it changes nothing:
 *  - each loadISIconFromSpecifier: is logged with the row and its type, and 4 s later what the cell shows (no image,
 *    or the image's size and how many of its pixels are coloured tile / white symbol / clear);
 *  - 6 s after Settings starts, each type of TYPES is drawn here directly (+[UIImage ps_synchronousIconWithTypeIdentifier:])
 *    and measured the same way, and its symbol alone (+[UIImage systemImageNamed:]).
 * Lines on /dev/console: "hakios-icons: ...".
 */
#import <UIKit/UIKit.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <stdarg.h>
#include <string.h>
#include <unistd.h>

static void
say(const char *format, ...)
{
	static int said;
	char line[400];
	int n = snprintf(line, sizeof(line), "hakios-icons: ");
	va_list ap;

	if (said++ > 200) {
		return;
	}
	va_start(ap, format);
	n += vsnprintf(line + n, sizeof(line) - (size_t)n, format, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 2) n = sizeof(line) - 2;
	line[n++] = '\n';
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK);
	if (fd >= 0) {
		write(fd, line, (size_t)n);
		close(fd);
	}
}

/* "WxH tile N white N clear N" for CG: drawn into 48x48 RGBA, pixels counted by kind */
static NSString *
measure_cg(CGImageRef cg)
{
	if (cg == NULL) {
		return @"no CGImage";
	}
	enum { S = 48 };
	static uint8_t px[S * S * 4];
	memset(px, 0, sizeof(px));
	CGColorSpaceRef rgb = CGColorSpaceCreateDeviceRGB();
	CGContextRef c = CGBitmapContextCreate(px, S, S, 8, S * 4, rgb, kCGImageAlphaPremultipliedLast);
	CGColorSpaceRelease(rgb);
	if (c == NULL) {
		return @"no context";
	}
	CGContextDrawImage(c, CGRectMake(0, 0, S, S), cg);
	CGContextRelease(c);
	int clear = 0, white = 0, tile = 0;
	for (int i = 0; i < S * S; i++) {
		uint8_t r = px[i * 4], g = px[i * 4 + 1], b = px[i * 4 + 2], a = px[i * 4 + 3];
		if (a < 16) clear++;
		else if (r > 200 && g > 200 && b > 200) white++;
		else tile++;
	}
	return [NSString stringWithFormat:@"%zux%zu tile %d white %d clear %d", CGImageGetWidth(cg), CGImageGetHeight(cg),
	    tile, white, clear];
}

static NSString *
measure(UIImage *image)
{
	if (image == nil) {
		return @"nil";
	}
	return measure_cg(image.CGImage);
}

/* TYPE drawn by IconServices itself at 40x40@2, IGNORE: past its caches */
static NSString *
draw_fresh(NSString *type, BOOL ignore)
{
	Class ti = objc_getClass("ISTypeIcon"), di = objc_getClass("ISImageDescriptor");
	if (ti == Nil || di == Nil) {
		return @"no ISTypeIcon/ISImageDescriptor";
	}
	id icon = ((id (*)(id, SEL, id))objc_msgSend)([ti alloc], sel_registerName("initWithType:"), type);
	id d = ((id (*)(id, SEL, CGSize, CGFloat))objc_msgSend)([di alloc], sel_registerName("initWithSize:scale:"),
	    CGSizeMake(40, 40), 2.0);
	if (ignore) {
		((void (*)(id, SEL, BOOL))objc_msgSend)(d, sel_registerName("setIgnoreCache:"), YES);
	}
	CFAbsoluteTime t0 = CFAbsoluteTimeGetCurrent();
	id image = ((id (*)(id, SEL, id))objc_msgSend)(icon, sel_registerName("prepareImageForDescriptor:"), d);
	double ms = (CFAbsoluteTimeGetCurrent() - t0) * 1000;
	CGImageRef cg = NULL;
	BOOL placeholder = NO;
	if ([image respondsToSelector:sel_registerName("CGImage")]) {
		cg = ((CGImageRef (*)(id, SEL))objc_msgSend)(image, sel_registerName("CGImage"));
	}
	if ([image respondsToSelector:sel_registerName("placeholder")]) {
		placeholder = ((BOOL (*)(id, SEL))objc_msgSend)(image, sel_registerName("placeholder"));
	}
	return [NSString stringWithFormat:@"%@%@ %@ in %.0f ms", image != nil ? NSStringFromClass([image class]) : @"nil",
	    placeholder ? @" PLACEHOLDER" : @"", measure_cg(cg), ms];
}

static BOOL
replace(Class cls, SEL sel, IMP mine, IMP *orig)
{
	Method m = cls != Nil ? class_getInstanceMethod(cls, sel) : NULL;

	if (m == NULL) {
		return NO;
	}
	*orig = method_getImplementation(m);
	if (!class_addMethod(cls, sel, mine, method_getTypeEncoding(m))) {
		method_setImplementation(class_getInstanceMethod(cls, sel), mine);
	}
	return YES;
}

static id
get(id object, const char *selector)
{
	SEL sel = sel_registerName(selector);

	return object != nil && [object respondsToSelector:sel] ? ((id (*)(id, SEL))objc_msgSend)(object, sel) : nil;
}

static IMP orig_load;

static void
my_load(id cell, SEL sel, id specifier)
{
	((void (*)(id, SEL, id))orig_load)(cell, sel, specifier);

	NSString *name = get(specifier, "identifier") ?: @"?";
	id type = nil;
	SEL prop = sel_registerName("propertyForKey:");
	void **key = (void **)dlsym(RTLD_DEFAULT, "PSIconUTTypeIdentifierKey");
	if ([specifier respondsToSelector:prop] && key != NULL) {
		type = ((id (*)(id, SEL, id))objc_msgSend)(specifier, prop, (__bridge id)*key);
	}
	say("load %s (%s): now %s", name.UTF8String, [type description].UTF8String ?: "-",
	    measure(((UITableViewCell *)cell).imageView.image).UTF8String);
	__weak id weak = cell;
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 4 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
		UITableViewCell *c = weak;
		if (c == nil) {
			return;
		}
		NSString *shown = get(get(c, "specifier"), "identifier") ?: @"?";
		say("  4 s later %s: %s", shown.UTF8String, measure(c.imageView.image).UTF8String);
	});
}

static NSString *const TYPES[][2] = {
	{ @"airplane-mode", @"airplane" }, { @"gear", @"gear" }, { @"wifi", @"wifi" }, { @"battery", @"battery.100" },
	{ @"camera", @"camera.fill" }, { @"sound", @"speaker.wave.3.fill" }, { @"privacy", @"hand.raised.fill" },
	{ @"focus", @"moon.fill" },
};

static void
draw_types(void)
{
	Class ui = [UIImage class];
	SEL sync = sel_registerName("ps_synchronousIconWithTypeIdentifier:");

	for (size_t i = 0; i < sizeof(TYPES) / sizeof(TYPES[0]); i++) {
		NSString *type = [@"com.apple.graphic-icon." stringByAppendingString:TYPES[i][0]];
		CFAbsoluteTime t0 = CFAbsoluteTimeGetCurrent();
		UIImage *icon = [ui respondsToSelector:sync] ? ((id (*)(id, SEL, id))objc_msgSend)(ui, sync, type) : nil;
		double ms = (CFAbsoluteTimeGetCurrent() - t0) * 1000;
		UIImage *symbol = [UIImage systemImageNamed:TYPES[i][1]];
		say("type %s: icon %s in %.0f ms; symbol %s: %s", TYPES[i][0].UTF8String, measure(icon).UTF8String, ms,
		    TYPES[i][1].UTF8String, symbol != nil ? "found" : "MISSING");
	}
	/* drawn again by IconServices directly: the same types and some Settings never shows, past the caches and not */
	NSArray *more = @[ @"airplane-mode", @"gear", @"wifi", @"battery", @"camera", @"vpn", @"keyboard", @"people",
	    @"game-controller", @"internal-drive" ];
	for (int pass = 0; pass < 2; pass++) {
		for (NSString *name in more) {
			NSString *type = [@"com.apple.graphic-icon." stringByAppendingString:name];
			say("pass %d %s: fresh %s", pass, name.UTF8String, draw_fresh(type, YES).UTF8String);
			say("pass %d %s: cached %s", pass, name.UTF8String, draw_fresh(type, NO).UTF8String);
		}
		sleep(5);
	}
}

__attribute__((constructor)) static void
hakios_prefsicons_init(void)
{
	if (strcmp(getprogname(), "Preferences") != 0) {
		return;
	}
	Class cell = objc_getClass("PSTableCell");
	BOOL hooked = replace(cell, sel_registerName("loadISIconFromSpecifier:"), (IMP)my_load, &orig_load);
	say("in Settings: loadISIconFromSpecifier: %s", hooked ? "watched" : "MISSING");
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 6 * NSEC_PER_SEC),
	    dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{ draw_types(); });
}
