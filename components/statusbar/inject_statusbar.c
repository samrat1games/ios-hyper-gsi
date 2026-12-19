/*
 * Move the status bar's leading region past a hole-punch camera at the top left, by the points the
 * board's file gives (screen { } statusbar_leading_shift; nothing is done on a board that gives none).
 * Darwin 27's live status bar uses STUIStatusBarVisualProvider, not UIKit's
 * retained _UIStatusBarVisualProvider classes. Both use leadingCenteringOffset.
 * Keep native layout and apply the offset once across superclass calls.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <mach-o/dyld.h>
#include <fcntl.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "user_boards.h"      /* generated from arch/arm64/boot/dts/NAME/board.dts by tools/boards.py gen */

static const char *const providers[] = {
	"_UIStatusBarVisualProvider_Split", "_UIStatusBarVisualProvider_Split828", "_UIStatusBarVisualProvider_Split1080",
	"_UIStatusBarVisualProvider_Split1080_Wide", "_UIStatusBarVisualProvider_Split1125",
	"_UIStatusBarVisualProvider_Split1170", "_UIStatusBarVisualProvider_Split1170_Wide",
	"_UIStatusBarVisualProvider_Split1242", "_UIStatusBarVisualProvider_Split1284",
	"_UIStatusBarVisualProvider_Split1284_Wide", "_UIStatusBarVisualProvider_FixedSplit",
	"_UIStatusBarVisualProvider_CustomSplit",
	"STUIStatusBarVisualProvider_FixedSplit", "STUIStatusBarVisualProvider_Split1125",
	"STUIStatusBarVisualProvider_Split1080", "STUIStatusBarVisualProvider_Split1080_Wide",
	"STUIStatusBarVisualProvider_Split1170_Wide", "STUIStatusBarVisualProvider_Split828",
	"STUIStatusBarVisualProvider_Split1284_Wide",
};

static __thread int depth;      /* > 0 inside a hooked metric: a call to the superclass's is not shifted again */

/* The points this board's status bar is shifted by: its row of the generated table, by the name the
 * loader put in /chosen/darwin-board. 0 for a board that is not there or asks for none. */
static double
leading_shift(void)
{
	double points = 0;
	io_registry_entry_t chosen = IORegistryEntryFromPath(MACH_PORT_NULL, "IODeviceTree:/chosen");

	if (chosen) {
		CFTypeRef board = IORegistryEntryCreateCFProperty(chosen, CFSTR("darwin-board"), kCFAllocatorDefault, 0);
		if (board && CFGetTypeID(board) == CFDataGetTypeID()) {
			CFIndex n = CFDataGetLength((CFDataRef)board);
			const UInt8 *p = CFDataGetBytePtr((CFDataRef)board);

			if (n > 0 && p[n - 1] == 0) n--;        /* (the property is a string with its end) */
			for (size_t i = 0; i < sizeof(hakios_user_boards) / sizeof(hakios_user_boards[0]); i++) {
				const char *name = hakios_user_boards[i].name;

				if (strlen(name) == (size_t)n && memcmp(p, name, (size_t)n) == 0) {
					points = hakios_user_boards[i].statusbar_leading_shift;
				}
			}
		}
		if (board) CFRelease(board);
		IOObjectRelease(chosen);
	}
	return points;
}

/* Ignore inherited methods: changing one must not hook its superclass twice. */
static Method
own_class_method(Class cls, SEL sel)
{
	Method method = class_getClassMethod(cls, sel);
	Class parent = class_getSuperclass(cls);
	return method && (!parent || method != class_getClassMethod(parent, sel)) ? method : NULL;
}

/*
 * (popsicle, 2026-11-23) The layout chosen for the status bar: +visualProviderSubclassForScreen:visualProviderInfo: down the
 * chain (iOS -> Phone -> Split / DynamicSplit ...; StatusKitUI's STUI* in SpringBoard, UIKit's _UI* in applications) ends
 * at ..._Fallback when no layout fits the screen -- which shows nothing but a static battery: the empty status bar of
 * every iOS 27 boot on popsicle (an island phone's artwork, subtype 2796, on the 828 x 1792 screen of its iPhone12,1
 * identity; found with the Status Bar Probe: data there, provider Fallback). A Fallback answer becomes the family's
 * DynamicSplit (the island phones' layout, its regions sized around the island as it is); asked of DynamicSplit
 * itself, "no subclass" (it stays). Only a Fallback answer is changed: a phone that gets a layout keeps it.
 * HAKIOS_STATUSBAR_LAYOUT_OFF in a process's environment leaves it alone.
 */
/*
 * (2026-11-23 20:50) the answer is Split828 -- the iPhone 11's own layout, made for exactly this identity's 828 x 1792
 * screen -- not DynamicSplit: with DynamicSplit everywhere, Control Center's own expanded status bar (322 points wide)
 * hung SpringBoard as it opened (two boots: the home screen frozen, touches dead, the power button unable to wake it).
 */
static const char *const chain[][2] = {
	{ "STUIStatusBarVisualProvider_iOS", "STUIStatusBarVisualProvider_Split828" },
	{ "STUIStatusBarVisualProvider_Phone", "STUIStatusBarVisualProvider_Split828" },
	{ "STUIStatusBarVisualProvider_Split", "STUIStatusBarVisualProvider_Split828" },
	{ "STUIStatusBarVisualProvider_FixedSplit", "STUIStatusBarVisualProvider_Split828" },
	{ "STUIStatusBarVisualProvider_DynamicSplit", "STUIStatusBarVisualProvider_Split828" },
	{ "_UIStatusBarVisualProvider_iOS", "_UIStatusBarVisualProvider_Split828" },
	{ "_UIStatusBarVisualProvider_Phone", "_UIStatusBarVisualProvider_Split828" },
	{ "_UIStatusBarVisualProvider_Split", "_UIStatusBarVisualProvider_Split828" },
	{ "_UIStatusBarVisualProvider_DynamicSplit", "_UIStatusBarVisualProvider_Split828" },
};
static bool chain_done[sizeof(chain) / sizeof(chain[0])];
static unsigned fallback_said;

static void
layout_hooks(void)
{
	SEL sel = sel_registerName("visualProviderSubclassForScreen:visualProviderInfo:");
	unsigned hooked = 0;

	for (size_t i = 0; i < sizeof(chain) / sizeof(chain[0]); i++) {
		Class cls, instead;
		Method method;
		const char *types;

		if (chain_done[i] || (cls = objc_getClass(chain[i][0])) == Nil || (instead = objc_getClass(chain[i][1])) == Nil) {
			continue;
		}
		chain_done[i] = true;
		method = own_class_method(cls, sel);
		types = method ? method_getTypeEncoding(method) : NULL;
		if (types == NULL || types[0] != '#') {
			continue;
		}
		Class (*original)(id, SEL, id, id) = (Class (*)(id, SEL, id, id))method_getImplementation(method);
		const bool is_target = cls == instead;
		/*
		 * (2nd run) the chain answers nil, not Fallback: Phone finds no layout for this screen, the native chooser then
		 * has none and STUIStatusBarGetVisualProviderClassForScreen takes Fallback itself. A real iPhone's Phone always
		 * names a layout, so nil from Phone is this case: answered with DynamicSplit too.
		 */
		const bool is_phone = strstr(chain[i][0], "_Phone") != NULL;
		Class (^chosen)(id, id, id) = ^Class (id self, id screen, id info) {
			Class answer = original(self, sel, screen, info);

			if ((answer != Nil && strstr(class_getName(answer), "Fallback") != NULL) || (answer == Nil && is_phone)) {
				Class better = is_target ? Nil : instead;
				int fd;

				if (fallback_said++ < 4 && (fd = open("/dev/console", O_WRONLY | O_NOCTTY)) >= 0) {
					dprintf(fd, "hakios: statusbar %s[%d]: %s chose %s: %s instead\n", getprogname(), getpid(),
					    class_getName((Class)self), answer ? class_getName(answer) : "no layout",
					    better ? class_getName(better) : "staying");
					close(fd);
				}
				return better;
			}
			return answer;
		};
		method_setImplementation(method, imp_implementationWithBlock((id)(void *)chosen));
		hooked++;
	}
	if (hooked != 0) {
		int fd = open("/dev/console", O_WRONLY | O_NOCTTY);

		if (fd >= 0) {
			dprintf(fd, "hakios: statusbar %s[%d]: a Fallback layout is answered with Split828 (%u providers hooked)\n",
			    getprogname(), getpid(), hooked);
			close(fd);
		}
	}
}

/*
 * (popsicle, 2026-11-25) The symbols' size: -[..._Split normalIconSize] / expandedIconSize turn the provider's icon scale
 * (DynamicSplitSmallIsland 1.32, its expanded bar 1.2992) into an icon size -- the enum the signal bars, the battery and
 * the other glyphs take their points from -- by one table for a screen of scale > 2.5 and another for 2x. The 2x table
 * only knows the 2x phones' scales (1.07, 1.16, 1.2412: Split828 ...) and gives every other scale size 1, the smallest
 * (battery body 22 x 11.5, bars 3 pt wide). fbscale=2 makes this 440-point screen 2x (880 x 1912) while its layout,
 * fonts (17 pt clock / LTE) and icon scale are the 3x island phone's: so the time and the "LTE" were the iPhone's and the
 * bars and the battery the size-1 ones (probe: signal 16.5 x 10.5 = 4 x 3 + 3 x 1.5; battery 25 x 12.5).
 * A size-1 answer for a scale that only the 3x table knows is answered from the 3x table instead (SystemStatusUI and
 * UIKit number their sizes differently: one table each, read from 24A437's code). Any other answer stays.
 * HAKIOS_STATUSBAR_ICONS_OFF in a process's environment leaves it alone.
 */
struct icon_row {
	double scale;
	long long size;
};
/* SystemStatusUI 24A437 (STUI*, SpringBoard): -[STUIStatusBarVisualProvider_Split normalIconSize], scale > 2.5 */
static const struct icon_row icon_3x_stui[] = {
	{ 1.08, 6 }, { 1.06, 4 }, { 1.12, 7 }, { 1.18, 8 }, { 1.26, 9 }, { 1.32, 10 }, { 1.16, 12 }, { 1.2412, 14 }, { 1.2992, 15 },
};
/* UIKitCore 24A437 (_UI*, applications): -[_UIStatusBarVisualProvider_Split normalIconSize], scale > 2.5 */
static const struct icon_row icon_3x_uikit[] = {
	{ 1.08, 6 }, { 1.06, 4 }, { 1.12, 7 }, { 1.26, 8 }, { 1.16, 10 }, { 1.2412, 12 }, { 1.2992, 13 },
};
static const struct {
	const char *cls, *size_sel, *scale_sel;
	const struct icon_row *rows;
	size_t n;
} icon_hook[] = {
	{ "STUIStatusBarVisualProvider_Split", "normalIconSize", "normalIconScale", icon_3x_stui,
	    sizeof(icon_3x_stui) / sizeof(icon_3x_stui[0]) },
	{ "STUIStatusBarVisualProvider_Split", "expandedIconSize", "expandedIconScale", icon_3x_stui,
	    sizeof(icon_3x_stui) / sizeof(icon_3x_stui[0]) },
	{ "_UIStatusBarVisualProvider_Split", "normalIconSize", "normalIconScale", icon_3x_uikit,
	    sizeof(icon_3x_uikit) / sizeof(icon_3x_uikit[0]) },
	{ "_UIStatusBarVisualProvider_Split", "expandedIconSize", "expandedIconScale", icon_3x_uikit,
	    sizeof(icon_3x_uikit) / sizeof(icon_3x_uikit[0]) },
};
static bool icon_done[sizeof(icon_hook) / sizeof(icon_hook[0])];
static unsigned icon_said;

static void
icon_size_hooks(void)
{
	unsigned hooked = 0;

	for (size_t i = 0; i < sizeof(icon_hook) / sizeof(icon_hook[0]); i++) {
		Class cls;
		Method method;
		const char *types;

		if (icon_done[i] || (cls = objc_getClass(icon_hook[i].cls)) == Nil) {
			continue;
		}
		icon_done[i] = true;
		SEL sel = sel_registerName(icon_hook[i].size_sel), scale_sel = sel_registerName(icon_hook[i].scale_sel);
		method = class_getInstanceMethod(cls, sel);
		types = method ? method_getTypeEncoding(method) : NULL;
		/* (its own method, a long long and no argument; the icon scale a double) */
		if (types == NULL || strcmp(types, "q16@0:8") != 0 ||
		    (class_getSuperclass(cls) && method == class_getInstanceMethod(class_getSuperclass(cls), sel)) ||
		    !class_respondsToSelector(cls, scale_sel)) {
			continue;
		}
		long long (*original)(id, SEL) = (long long (*)(id, SEL))method_getImplementation(method);
		const struct icon_row *rows = icon_hook[i].rows;
		const size_t n = icon_hook[i].n;
		long long (^sized)(id) = ^long long (id self) {
			long long size = original(self, sel);

			if (size != 1) {
				return size;
			}
			double scale = ((double (*)(id, SEL))objc_msgSend)(self, scale_sel);
			for (size_t r = 0; r < n; r++) {
				double d = scale - rows[r].scale;

				if (d < 0.0001 && d > -0.0001) {
					int fd;

					if (icon_said++ < 4 && (fd = open("/dev/console", O_WRONLY | O_NOCTTY)) >= 0) {
						dprintf(fd, "hakios: statusbar %s[%d]: %s %s 1 -> %lld (icon scale %.4g, the 3x table)\n",
						    getprogname(), getpid(), class_getName(object_getClass(self)), sel_getName(sel),
						    rows[r].size, scale);
						close(fd);
					}
					return rows[r].size;
				}
			}
			return size;
		};
		method_setImplementation(method, imp_implementationWithBlock((id)(void *)sized));
		hooked++;
	}
	if (hooked != 0) {
		int fd = open("/dev/console", O_WRONLY | O_NOCTTY);

		if (fd >= 0) {
			dprintf(fd, "hakios: statusbar %s[%d]: icon sizes on a 2x screen from the 3x table (%u methods hooked)\n",
			    getprogname(), getpid(), hooked);
			close(fd);
		}
	}
}

/* (the StatusKitUI providers may come with a framework loaded after this library: looked for again as images arrive) */
static bool layout_on, icons_on;

static void
image_added(__unused const struct mach_header *mh, __unused intptr_t slide)
{
	if (layout_on) {
		layout_hooks();
	}
	if (icons_on) {
		icon_size_hooks();
	}
}

__attribute__((constructor))
static void
statusbar26_init(void)
{
	SEL sel = sel_registerName("leadingCenteringOffset");
	const double shift = leading_shift();
	unsigned hooked = 0;

	layout_on = getenv("HAKIOS_STATUSBAR_LAYOUT_OFF") == NULL;
	icons_on = getenv("HAKIOS_STATUSBAR_ICONS_OFF") == NULL;
	if (layout_on) {
		layout_hooks();
	}
	if (icons_on) {
		icon_size_hooks();
	}
	if (layout_on || icons_on) {
		_dyld_register_func_for_add_image(image_added);
	}
	if (shift <= 0) return;
	for (size_t i = 0; i < sizeof(providers) / sizeof(providers[0]); i++) {
		Class cls = objc_getClass(providers[i]);
		Method method = cls ? own_class_method(cls, sel) : NULL;
		const char *types = method ? method_getTypeEncoding(method) : NULL;

		if (types == NULL || strcmp(types, "d16@0:8") != 0) continue;
		double (*original)(id, SEL) = (double (*)(id, SEL))method_getImplementation(method);
		double (^shifted)(id) = ^double (id self) {
			depth++;
			double offset = original(self, sel);
			depth--;
			return depth == 0 ? offset + shift : offset;
		};
		method_setImplementation(method, imp_implementationWithBlock((id)(void *)shifted));
		hooked++;
	}
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY);
	if (fd >= 0) {
		dprintf(fd, "hakios: statusbar %s[%d]: leading metric +%.0f pt in %u UIKit/StatusKitUI providers\n",
		    getprogname(), getpid(), shift, hooked);
		close(fd);
	}
}
