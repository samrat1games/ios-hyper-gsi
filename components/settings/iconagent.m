/*
 * Icon drawing, looked at (2026-11-24): libhakios-iconagent.dylib, put into iconservicesagent and Settings (Preferences)
 * by the kernel (etc/inject.conf). It only looks; it changes nothing.
 *
 * Settings showed some top-level rows without icons. Its icons are "graphic icons" (an SF Symbol on a coloured tile).
 * Seen so far (libhakios-prefsicons, and this library's first form): asked of iconservicesagent at 28x28@2 (Settings'
 * size), Airplane Mode and General are drawn whole in ~100 ms, Wi-Fi, Camera, Sounds, Privacy, Focus come back fully
 * transparent in ~10 ms, alone and drawn again alike; at 40x40@2 all of them are whole but Battery (empty at every size;
 * its symbol battery.100 has no container recipe). Not a burst: the draws one at a time changed nothing.
 *
 * Here every stage of a graphic icon's drawing is logged with its size, time and how much of it is covered: the
 * generation of a request (agent), the image cache, the symbol (ISGraphicSymbolResource, IFSymbol), the tile
 * (ISContinuousRoundedRect, ISShapeCompositorResource), the compositor (ISCompositor), and every placeholder made.
 * Lines on /dev/console: "hakios-iconagent: PROCESS ...".
 */
#import <Foundation/Foundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <stdarg.h>
#include <string.h>
#include <unistd.h>

/* IconFoundation's IFImage initializer, declared for ARC */
@protocol HKIFImageInit
- (id)initWithCGImage:(CGImageRef)image scale:(CGFloat)scale;
@end

static void
say(const char *format, ...)
{
	static int said;
	char line[420];
	int n = snprintf(line, sizeof(line), "hakios-iconagent: %s ", getprogname());
	va_list ap;

	if (__atomic_fetch_add(&said, 1, __ATOMIC_RELAXED) > 400) {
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

static BOOL
replace(Class cls, SEL sel, IMP mine, IMP *orig, BOOL meta)
{
	Method m = cls == Nil ? NULL : meta ? class_getClassMethod(cls, sel) : class_getInstanceMethod(cls, sel);

	if (m == NULL) {
		return NO;
	}
	Class where = meta ? object_getClass(cls) : cls;
	*orig = method_getImplementation(m);
	if (!class_addMethod(where, sel, mine, method_getTypeEncoding(m))) {
		method_setImplementation(m, mine);
	}
	return YES;
}

static CGImageRef
cg_of(id image)
{
	if (image == nil) {
		return NULL;
	}
	if (CFGetTypeID((__bridge CFTypeRef)image) == CGImageGetTypeID()) {
		return (__bridge CGImageRef)image;
	}
	for (int i = 0; i < 2; i++) {
		SEL sel = sel_registerName(i == 0 ? "CGImage" : "cgImage");
		if ([image respondsToSelector:sel]) {
			return ((CGImageRef (*)(id, SEL))objc_msgSend)(image, sel);
		}
	}
	return NULL;
}

/* "WxH N%" for IMAGE: its pixel size and the share of its pixels that are not transparent; "nil"; "(class)" */
static NSString *
looks(id image)
{
	if (image == nil) {
		return @"nil";
	}
	CGImageRef cg = cg_of(image);
	if (cg == NULL) {
		return [NSString stringWithFormat:@"(%s, no picture)", object_getClassName(image)];
	}
	enum { S = 32 };
	uint8_t px[S * S * 4];
	memset(px, 0, sizeof(px));
	CGColorSpaceRef rgb = CGColorSpaceCreateDeviceRGB();
	CGContextRef c = CGBitmapContextCreate(px, S, S, 8, S * 4, rgb, kCGImageAlphaPremultipliedLast);
	CGColorSpaceRelease(rgb);
	if (c == NULL) {
		return @"(no context)";
	}
	CGContextDrawImage(c, CGRectMake(0, 0, S, S), cg);
	CGContextRelease(c);
	int seen = 0;
	for (int i = 0; i < S * S; i++) {
		seen += px[i * 4 + 3] >= 16;
	}
	return [NSString stringWithFormat:@"%zux%zu %d%%", CGImageGetWidth(cg), CGImageGetHeight(cg), seen * 100 / (S * S)];
}

static NSString *
short_desc(id object)
{
	NSString *d = [object description] ?: @"nil";
	d = [[d componentsSeparatedByCharactersInSet:[NSCharacterSet newlineCharacterSet]] componentsJoinedByString:@" "];
	return d.length > 150 ? [d substringToIndex:150] : d;
}

static id
call_id(id object, const char *name)
{
	SEL sel = sel_registerName(name);
	return object != nil && [object respondsToSelector:sel] ? ((id (*)(id, SEL))objc_msgSend)(object, sel) : nil;
}

/* ---- -[X imageForSize:scale:] for the stages of a graphic icon, one trampoline each ---- */
#define STAGES 6
static const char *stage_class[STAGES] = { "ISGraphicSymbolResource", "IFSymbol", "ISContinuousRoundedRect",
	"ISShapeCompositorResource", "ISCompositor", "ISCircle" };
static IMP stage_orig[STAGES];

/* the current name of an SF Symbol that NAME is an old alias of (CoreGlyphs' name_aliases.strings), or nil */
static NSString *
current_name(NSString *name)
{
	static NSDictionary *aliases;
	static dispatch_once_t once;
	dispatch_once(&once, ^{
		aliases = [NSDictionary dictionaryWithContentsOfFile:
		    @"/System/Library/PrivateFrameworks/SFSymbols.framework/CoreGlyphs.bundle/name_aliases.strings"];
	});
	id to = name != nil ? aliases[name] : nil;
	return [to isKindOfClass:[NSString class]] ? to : nil;
}

/* the first colour of the array ANSWER of DESC (IFColor objects, -cgColor), or nil */
static CGColorRef
first_color(id desc, const char *answer, int index)
{
	id colors = call_id(desc, answer);
	if (![colors isKindOfClass:[NSArray class]] || (NSInteger)[colors count] <= index) {
		return NULL;
	}
	id color = colors[index];
	SEL sel = sel_registerName("cgColor");
	return [color respondsToSelector:sel] ? ((CGColorRef (*)(id, SEL))objc_msgSend)(color, sel) : NULL;
}

/*
 * A symbol's container recipe (CoreGlyphsPrivate.bundle/container_recipes.plist, what CoreUI sizes a symbol in its tile
 * by): symbols.NAME.shapes.rounded_rect.SIDE = { pointsize_to_shape_mul, symbol_weight, symbol_size, y_offset } for the
 * sides in its enclosure_sizes (14, 20, 26, 29): the point size is the tile's side / the multiplier. The side nearest the
 * tile's is taken; a symbol without a recipe gets 1.6, Regular, Medium.
 */
struct recipe {
	CGFloat mul, y_offset;
	NSInteger weight, scale;
};

static struct recipe
recipe_for(NSString *name, CGFloat side)
{
	static NSDictionary *symbols;
	static dispatch_once_t once;
	dispatch_once(&once, ^{
		NSDictionary *all = [NSDictionary dictionaryWithContentsOfFile:
		    @"/System/Library/PrivateFrameworks/SFSymbols.framework/CoreGlyphsPrivate.bundle/container_recipes.plist"];
		symbols = [all[@"symbols"] isKindOfClass:[NSDictionary class]] ? all[@"symbols"] : nil;
	});
	struct recipe r = { 1.6, 0, 4 /* regular */, 2 /* medium */ };
	NSDictionary *sym = name != nil ? symbols[name] : nil;
	if (sym == nil && current_name(name) != nil) {
		sym = symbols[current_name(name)];
	}
	NSDictionary *rect = [sym isKindOfClass:[NSDictionary class]] ? sym[@"shapes"][@"rounded_rect"] : nil;
	if (![rect isKindOfClass:[NSDictionary class]]) {
		return r;
	}
	NSDictionary *best = nil;
	CGFloat gap = 1e9;
	for (NSString *key in rect) {
		CGFloat k = key.doubleValue;
		if (k <= 0 || ![rect[key] isKindOfClass:[NSDictionary class]]) continue;
		if (fabs(k - side) < gap) {
			gap = fabs(k - side);
			best = rect[key];
		}
	}
	if (best == nil) {
		return r;
	}
	CGFloat mul = [best[@"pointsize_to_shape_mul"] doubleValue];
	if (mul > 0.5 && mul < 4) r.mul = mul;
	r.y_offset = [best[@"y_offset"] doubleValue];
	NSDictionary *weights = @{ @"Ultralight": @1, @"Thin": @2, @"Light": @3, @"Regular": @4, @"Medium": @5, @"Semibold": @6,
	    @"Bold": @7, @"Heavy": @8, @"Black": @9 };
	NSDictionary *scales = @{ @"Small": @1, @"Medium": @2, @"Large": @3 };
	if (weights[best[@"symbol_weight"]] != nil) r.weight = [weights[best[@"symbol_weight"]] integerValue];
	if (scales[best[@"symbol_size"]] != nil) r.scale = [scales[best[@"symbol_size"]] integerValue];
	return r;
}

/* ---- the fix, for -[ISGraphicSymbolResource imageForSize:scale:] answering nil ----
 * Its symbol made into a tile by CoreUI (-[CUINamedVectorGlyph graphicVariantWithOptions:], reached from -[IFSymbol
 * imageForGraphicSymbolDescriptor:] by the icon stack and the plain glyph alike) comes back nil here for some symbols at
 * Settings' size, 28x28@2 -- wifi, camera.fill, speaker.wave.3.fill, hand.raised.fill, moon.fill ... -- and always for
 * battery.100 (an old name, now battery.100percent); asked again at 40 points or under the current name from inside
 * the same request, nil the same (11-24: the request's own descriptor holds the size). So such an icon is drawn here:
 * the tile in its enclosure colour (two: a gradient from top to bottom), corners of 22.5 % of its side, and the symbol
 * in its symbol colour (white when none), drawn by UIKit (+[UIImage systemImageNamed:withConfiguration:], which
 * follows old names) at the size the container recipes give (side / ~1.6). Icons CoreUI draws are left as they are. */
static id
draw_tile(id self, CGSize size, CGFloat scale)
{
	static Class uiimage, uiconfig, uicolor;
	static dispatch_once_t once;
	dispatch_once(&once, ^{
		dlopen("/System/Library/Frameworks/UIKit.framework/UIKit", RTLD_NOW);
		uiimage = objc_getClass("UIImage");
		uiconfig = objc_getClass("UIImageSymbolConfiguration");
		uicolor = objc_getClass("UIColor");
	});
	NSString *name = call_id(self, "symbolName");
	id desc = call_id(self, "descriptor");
	size_t w = (size_t)(size.width * scale + 0.5), h = (size_t)(size.height * scale + 0.5);
	if (name == nil || w == 0 || h == 0 || uiimage == Nil || uiconfig == Nil || uicolor == Nil) {
		return nil;
	}
	CGColorSpaceRef rgb = CGColorSpaceCreateDeviceRGB();
	CGContextRef c = CGBitmapContextCreate(NULL, w, h, 8, 0, rgb, kCGImageAlphaPremultipliedLast);
	if (c == NULL) {
		CGColorSpaceRelease(rgb);
		return nil;
	}
	/* the tile */
	CGFloat side = MIN(w, h), r = side * 0.225;
	CGRect box = CGRectMake((w - side) / 2, (h - side) / 2, side, side);
	CGPathRef tile = CGPathCreateWithRoundedRect(box, r, r, NULL);
	CGColorRef top = first_color(desc, "resolvedEnclosureColors", 0);
	CGColorRef bottom = first_color(desc, "resolvedEnclosureColors", 1);
	CGContextSaveGState(c);
	CGContextAddPath(c, tile);
	CGContextClip(c);
	if (top != NULL && bottom != NULL) {
		CGColorRef pair[2] = { bottom, top };
		CFArrayRef colors = CFArrayCreate(NULL, (const void **)pair, 2, &kCFTypeArrayCallBacks);
		CGGradientRef g = CGGradientCreateWithColors(rgb, colors, NULL);
		CGContextDrawLinearGradient(c, g, CGPointMake(0, box.origin.y), CGPointMake(0, CGRectGetMaxY(box)), 0);
		CGGradientRelease(g);
		CFRelease(colors);
	} else if (top != NULL) {
		CGContextSetFillColorWithColor(c, top);
		CGContextFillRect(c, box);
	} else {
		CGContextSetRGBFillColor(c, 0.56, 0.56, 0.58, 1);
		CGContextFillRect(c, box);
	}
	CGContextRestoreGState(c);
	CGPathRelease(tile);
	/* the symbol, by UIKit, in points with the origin top left, at the size, weight and offset of its container recipe
	 * (11-24: one size for all, side / 1.6 medium, made some symbols too big and others too small -- the user) */
	struct recipe rc = recipe_for(name, size.width);
	CGFloat points = size.width / rc.mul;
	id config = ((id (*)(id, SEL, CGFloat, NSInteger, NSInteger))objc_msgSend)(uiconfig,
	    sel_registerName("configurationWithPointSize:weight:scale:"), points, rc.weight, rc.scale);
	id symbol = nil;
	/* public symbols, then Apple's private ones (_systemImageNamed:: bluetooth's is one of those), each also under its
	 * current name where NAME is an old one */
	const char *lookups[] = { "systemImageNamed:withConfiguration:", "_systemImageNamed:withConfiguration:" };
	for (int i = 0; i < 2 && symbol == nil; i++) {
		SEL sel = sel_registerName(lookups[i]);
		if (![uiimage respondsToSelector:sel]) continue;
		symbol = ((id (*)(id, SEL, id, id))objc_msgSend)(uiimage, sel, name, config);
		if (symbol == nil && current_name(name) != nil) {
			symbol = ((id (*)(id, SEL, id, id))objc_msgSend)(uiimage, sel, current_name(name), config);
		}
	}
	CGColorRef ink = first_color(desc, "resolvedSymbolColors", 0);
	id tint = ink != NULL ? ((id (*)(id, SEL, CGColorRef))objc_msgSend)(uicolor, sel_registerName("colorWithCGColor:"), ink)
	                      : ((id (*)(id, SEL))objc_msgSend)(uicolor, sel_registerName("whiteColor"));
	if (symbol != nil) {
		symbol = ((id (*)(id, SEL, id, NSInteger))objc_msgSend)(symbol, sel_registerName("imageWithTintColor:renderingMode:"),
		    tint, 1 /* always original */);
		CGSize s = ((CGSize (*)(id, SEL))objc_msgSend)(symbol, sel_registerName("size"));
		CGContextSaveGState(c);
		CGContextTranslateCTM(c, 0, h);
		CGContextScaleCTM(c, scale, -scale);
		void (*push)(CGContextRef) = (void (*)(CGContextRef))dlsym(RTLD_DEFAULT, "UIGraphicsPushContext");
		void (*pop)(void) = (void (*)(void))dlsym(RTLD_DEFAULT, "UIGraphicsPopContext");
		if (push != NULL && pop != NULL) {
			push(c);
			CGRect at = CGRectMake((size.width - s.width) / 2, (size.height - s.height) / 2 - rc.y_offset * size.height,
			    s.width, s.height);
			((void (*)(id, SEL, CGRect))objc_msgSend)(symbol, sel_registerName("drawInRect:"), at);
			pop();
		}
		CGContextRestoreGState(c);
	}
	CGImageRef cg = CGBitmapContextCreateImage(c);
	CGContextRelease(c);
	CGColorSpaceRelease(rgb);
	if (cg == NULL) {
		return nil;
	}
	/* (declared, so ARC sees an init: through a cast objc_msgSend it released the new object at once -- 11-24, the agent
	 * crashed on the freed IFImage right after each icon drawn here) */
	id out = [(id<HKIFImageInit>)[objc_getClass("IFImage") alloc] initWithCGImage:cg scale:scale];
	CGImageRelease(cg);
	say("graphic symbol %s: CoreUI drew nothing at %.0f; drawn here (%s): %s", name.UTF8String, size.width,
	    symbol != nil ? "tile and symbol" : "TILE ONLY, no symbol", looks(out).UTF8String);
	return out;
}

static id
stage(int k, id self, SEL sel, CGSize size, CGFloat scale)
{
	CFAbsoluteTime t0 = CFAbsoluteTimeGetCurrent();
	id image = ((id (*)(id, SEL, CGSize, CGFloat))stage_orig[k])(self, sel, size, scale);
	if (k == 0 && image == nil && size.width > 0) {
		image = draw_tile(self, size, scale);
	}
	double ms = (CFAbsoluteTimeGetCurrent() - t0) * 1000;
	if (size.width <= 64) {
		NSString *extra = @"";
		if (k == 0) {
			extra = [NSString stringWithFormat:@" symbol %@", call_id(self, "symbolName")];
		} else if (k == 1) {
			extra = [NSString stringWithFormat:@" %@", short_desc(self)];
		}
		say("%s %.0fx%.0f@%.0f -> %s in %.0f ms%s", stage_class[k], size.width, size.height, scale, looks(image).UTF8String,
		    ms, extra.UTF8String);
	}
	return image;
}

#define TRAMP(k) static id stage##k(id s, SEL c, CGSize z, CGFloat f) { return stage(k, s, c, z, f); }
TRAMP(0) TRAMP(1) TRAMP(2) TRAMP(3) TRAMP(4) TRAMP(5)
static IMP stage_mine[STAGES] = { (IMP)stage0, (IMP)stage1, (IMP)stage2, (IMP)stage3, (IMP)stage4, (IMP)stage5 };

/* ---- the agent's generation of a request ---- */
static IMP orig_generate;

static id
my_generate(id request, SEL sel, void *identifiers)
{
	id icon = call_id(request, "icon"), desc = call_id(request, "imageDescriptor");
	CGSize size = CGSizeZero;
	if ([desc respondsToSelector:sel_registerName("size")]) {
		size = ((CGSize (*)(id, SEL))objc_msgSend)(desc, sel_registerName("size"));
	}
	BOOL small = size.width <= 64;
	if (small) {
		say("generate %s: %s", object_getClassName(icon), short_desc(icon).UTF8String);
		say("   for %s", short_desc(desc).UTF8String);
	}
	CFAbsoluteTime t0 = CFAbsoluteTimeGetCurrent();
	id image = ((id (*)(id, SEL, void *))orig_generate)(request, sel, identifiers);
	if (small) {
		say("generated %s -> %s in %.0f ms", object_getClassName(icon), looks(image).UTF8String,
		    (CFAbsoluteTimeGetCurrent() - t0) * 1000);
	}
	return image;
}

/* ---- -[ISImageCache imageForDescriptor:] ---- */
static IMP orig_cache;

static id
my_cache(id self, SEL sel, id desc)
{
	id image = ((id (*)(id, SEL, id))orig_cache)(self, sel, desc);
	if (image != nil) {
		say("cache hit %s for %s", looks(image).UTF8String, short_desc(desc).UTF8String);
	}
	return image;
}

/* ---- the placeholders: +[IFImage _placeholderImageWithImageDescriptor:markAsPlaceholder:fallbackTypeID:referenceIcon:(variant:)] ---- */
static IMP orig_ph4, orig_ph5;

static id
my_ph4(id self, SEL sel, id desc, BOOL mark, id fallback, id reference)
{
	say("PLACEHOLDER (fallback %s) for %s, icon %s", short_desc(fallback).UTF8String, short_desc(desc).UTF8String,
	    short_desc(reference).UTF8String);
	return ((id (*)(id, SEL, id, BOOL, id, id))orig_ph4)(self, sel, desc, mark, fallback, reference);
}

static id
my_ph5(id self, SEL sel, id desc, BOOL mark, id fallback, id reference, long variant)
{
	say("PLACEHOLDER (fallback %s, variant %ld) for %s, icon %s", short_desc(fallback).UTF8String, variant,
	    short_desc(desc).UTF8String, short_desc(reference).UTF8String);
	return ((id (*)(id, SEL, id, BOOL, id, id, long))orig_ph5)(self, sel, desc, mark, fallback, reference, variant);
}

/* (tried 11-24 and dropped: drawing an empty icon stack again as the plain glyph, -[IFSymbol _useIconStack] answered NO --
 * the plain glyph came back nil the same: both go through CoreUI's graphicVariantWithOptions:) */

/*
 * The icons drawn before the fix are kept: iconservicesagent's store is on the storage (var_flash=ufs keeps /private/var
 * from boot to boot), and a request it has answered once is answered from there -- with the empty picture of an
 * earlier boot, the fix never asked. So once per version of the fix (ICON_FIX), before the agent opens its store, the
 * store is emptied; every icon is then drawn again, the graphic ones through the fix. (11-24: this boot's Settings got
 * its empty Wi-Fi, Battery ... icons in 0 ms, from the store.)
 */
#define ICON_FIX 4      /* (3: the symbols drawn here at their container recipe's size, 11-24; 4: Music's 27.2 icon, 12-07) */
#define ICON_STORE "/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.lsd.iconscache/Library/Caches/com.apple.IconsCache"
/* (beside the store, where the agent writes: in its own Caches directory the stamp was never written, 11-24, and the
 * store was emptied at every start of the agent) */
#define ICON_STAMP "/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.lsd.iconscache/Library/Caches/hakios-icon-fix"

static void
empty_icon_store_once(void)
{
	char want[16], have[16] = "";
	snprintf(want, sizeof(want), "%d\n", ICON_FIX);
	int fd = open(ICON_STAMP, O_RDONLY);
	if (fd >= 0) {
		ssize_t n = read(fd, have, sizeof(have) - 1);
		have[n > 0 ? n : 0] = 0;
		close(fd);
	}
	if (strcmp(have, want) == 0) {
		return;
	}
	NSFileManager *fm = [NSFileManager defaultManager];
	NSArray *items = [fm contentsOfDirectoryAtPath:@ICON_STORE error:NULL];
	int removed = 0, failed = 0;
	for (NSString *item in items) {
		if ([fm removeItemAtPath:[@ICON_STORE stringByAppendingPathComponent:item] error:NULL]) {
			removed++;
		} else {
			failed++;
		}
	}
	[fm createDirectoryAtPath:[@ICON_STAMP stringByDeletingLastPathComponent] withIntermediateDirectories:YES
	    attributes:nil error:NULL];
	fd = open(ICON_STAMP, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd >= 0) {
		write(fd, want, strlen(want));
		close(fd);
	}
	say("icon store emptied for fix %d: %d items removed, %d not (%s)", ICON_FIX, removed, failed,
	    items != nil ? "store found" : "no store yet");
}

/*
 * (2026-12-07, owner: "i would like the music app icon to be replaced with the new one that was implemented in 27.2") The
 * phone runs 27.0 (24A437), whose Music.app (system image) has the old icon. iconservicesagent draws every app's icon from
 * the app's asset catalog through CoreUI; here, when it opens Music's (.../Music.app/Assets.car), it gets 27.2's instead
 * (24B119's staged Music.app, 4026.210.3, copied into the root image as /hakios/share/music-27.2/Assets.car), only if that
 * catalog opens -- otherwise Music's own, as before. The icon store is emptied once for it (ICON_FIX 4).
 */
#define MUSIC_CAR_NEW "/hakios/share/music-27.2/Assets.car"

static IMP orig_cat_url, orig_cat_name_bundle, orig_cat_name_bundle_err;
static int cat_said;
static BOOL music_car_ok;       /* (checked once: there, and a BOM store -- the catalogs' container) */

static BOOL
is_music_car(NSString *path)
{
	return [path hasSuffix:@"/Music.app/Assets.car"] && ![path hasPrefix:@"/hakios/"];
}

/* (ONE init is called on the object, with the URL swapped: an init that failed has released it, ARC or not) */
static id
my_cat_url(id self, SEL sel, NSURL *url, NSError **error)
{
	if (music_car_ok && url.isFileURL && is_music_car(url.path)) {
		if (cat_said++ < 6) {
			say("Music's icon: 27.2's asset catalog for %s", url.path.UTF8String);
		}
		url = [NSURL fileURLWithPath:@MUSIC_CAR_NEW];
	}
	return ((id (*)(id, SEL, NSURL *, NSError **))orig_cat_url)(self, sel, url, error);
}

static id
my_cat_name_bundle(id self, SEL sel, NSString *name, NSBundle *bundle)
{
	if (music_car_ok && [bundle.bundlePath hasSuffix:@"/Music.app"] && [name isEqualToString:@"Assets"]) {
		if (cat_said++ < 6) {
			say("Music's icon: 27.2's asset catalog for bundle %s", bundle.bundlePath.UTF8String);
		}
		return ((id (*)(id, SEL, NSURL *, NSError **))orig_cat_url)(self, sel_registerName("initWithURL:error:"),
		    [NSURL fileURLWithPath:@MUSIC_CAR_NEW], NULL);
	}
	return ((id (*)(id, SEL, NSString *, NSBundle *))orig_cat_name_bundle)(self, sel, name, bundle);
}

static id
my_cat_name_bundle_err(id self, SEL sel, NSString *name, NSBundle *bundle, NSError **error)
{
	if (music_car_ok && [bundle.bundlePath hasSuffix:@"/Music.app"] && [name isEqualToString:@"Assets"]) {
		if (cat_said++ < 6) {
			say("Music's icon: 27.2's asset catalog for bundle %s", bundle.bundlePath.UTF8String);
		}
		return ((id (*)(id, SEL, NSURL *, NSError **))orig_cat_url)(self, sel_registerName("initWithURL:error:"),
		    [NSURL fileURLWithPath:@MUSIC_CAR_NEW], error);
	}
	return ((id (*)(id, SEL, NSString *, NSBundle *, NSError **))orig_cat_name_bundle_err)(self, sel, name, bundle, error);
}

static void
music_icon_hooks(void)
{
	Class cat = objc_getClass("CUICatalog");
	char magic[8] = "";
	int fd = open(MUSIC_CAR_NEW, O_RDONLY);

	if (fd >= 0) {
		music_car_ok = read(fd, magic, sizeof(magic)) == (ssize_t)sizeof(magic) && memcmp(magic, "BOMStore", 8) == 0;
		close(fd);
	}
	if (!music_car_ok) {
		say("Music's icon: %s missing or not a BOM store: Music's own icon", MUSIC_CAR_NEW);
		return;
	}
	BOOL a = replace(cat, sel_registerName("initWithURL:error:"), (IMP)my_cat_url, &orig_cat_url, NO);
	BOOL b = a && replace(cat, sel_registerName("initWithName:fromBundle:"), (IMP)my_cat_name_bundle, &orig_cat_name_bundle, NO);
	BOOL c = a && replace(cat, sel_registerName("initWithName:fromBundle:error:"), (IMP)my_cat_name_bundle_err,
	    &orig_cat_name_bundle_err, NO);

	say("Music's icon: CUICatalog hooks url %d name %d name+error %d (%s)", a, b, c,
	    access(MUSIC_CAR_NEW, R_OK) == 0 ? "27.2 catalog present" : "NO 27.2 catalog");
}

__attribute__((constructor)) static void
hakios_iconagent_init(void)
{
	const char *me = getprogname();
	if (strcmp(me, "iconservicesagent") != 0 && strcmp(me, "Preferences") != 0) {
		return;
	}
	if (strcmp(me, "iconservicesagent") == 0) {
		empty_icon_store_once();
		music_icon_hooks();
	}
	char got[200] = "";
	for (int k = 0; k < STAGES; k++) {
		if (replace(objc_getClass(stage_class[k]), sel_registerName("imageForSize:scale:"), stage_mine[k], &stage_orig[k], NO)) {
			strlcat(got, stage_class[k], sizeof(got));
			strlcat(got, " ", sizeof(got));
		}
	}
	BOOL gen = replace(objc_getClass("ISGenerationRequest"), sel_registerName("generateImageReturningRecordIdentifiers:"),
	    (IMP)my_generate, &orig_generate, NO);
	BOOL cache = replace(objc_getClass("ISImageCache"), sel_registerName("imageForDescriptor:"), (IMP)my_cache, &orig_cache, NO);
	Class ifimage = objc_getClass("IFImage");
	BOOL ph4 = replace(ifimage, sel_registerName("_placeholderImageWithImageDescriptor:markAsPlaceholder:fallbackTypeID:referenceIcon:"),
	    (IMP)my_ph4, &orig_ph4, YES);
	BOOL ph5 = replace(ifimage, sel_registerName("_placeholderImageWithImageDescriptor:markAsPlaceholder:fallbackTypeID:referenceIcon:variant:"),
	    (IMP)my_ph5, &orig_ph5, YES);
	say("watching: %sgeneration %d cache %d placeholders %d %d; empty graphic symbols drawn again: %s", got, gen, cache,
	    ph4, ph5, stage_orig[0] != NULL ? "yes" : "NOT FOUND");
}
