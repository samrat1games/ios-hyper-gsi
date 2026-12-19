/*
 * Tweaks' settings in Settings, built into the system (2026-11-24): libhakios-tweakprefs.dylib, put into Settings
 * (Preferences) by the kernel (etc/inject.conf).
 *
 * iOS 27's Settings root is a SwiftUI list (module SettingsApp: SettingsSidebarList / StaticSettingsSidebarListItemProvider);
 * PSUIPrefsListController / PrefsListController -- the only classes PreferenceLoader 2.2.6 hooks -- are gone, so its hook
 * never installs and no tweak's pane shows. Here a "Tweaks" row is added under the root list; it opens PreferenceLoader's
 * entries (/var/jb/Library/PreferenceLoader/Preferences/*.plist) in a real PSListController, made with libprefs' own
 * -specifiersFromEntry:sourcePreferenceLoaderBundlePath:title:, so tweak bundles load exactly as they did before.
 * Lines on /dev/console: "hakios-tweakprefs: ...".
 *
 * 11-25: the root list is found by its SwiftUI host's class name (…CollectionViewListDataSource<SettingsApp.
 * SettingsSidebarListItemIdentifier>…): SwiftUI keeps .accessibilityIdentifier("…sidebar.collectionView") on its own
 * accessibility node, the UIKit view's accessibilityIdentifier stays nil (every boot of 11-24/25 logged id '(null)' and
 * never "sidebar collection view found", so the row was never added).
 *
 * 11-25 evening:
 * - The crash on "Done" (boot-r4-freeze.log: Preferences[386] "-[_UISystemGestureGateGestureRecognizer unload]:
 *   unrecognized selector", Preferences[390]/[391] SIGSEGV in objc_msgSend; frames -[PSListController
 *   _unloadBundleControllers] <- -[PSListController dealloc] <- -[PSRootController dealloc]) was NOT the dismissal: it is
 *   every release of a list filled by libprefs. iOS 27's _SpecifiersFromPlistWithCapabilities (ARC) stores an AUTORELEASED
 *   NSMutableArray into its bundleControllers out-parameter when that is nil; libprefs (MRC) hands it &_bundleControllers,
 *   so the list's ivar keeps an unretained array that is freed at the next pool drain and messaged again in -dealloc.
 *   Fix: the list's _bundleControllers is given a retained array BEFORE libprefs runs (then SpecifiersFromPlist only adds to
 *   it), for this list, for every list a tweak fills through libprefs (wrapper on the libprefs category method) and for
 *   every list of a tweak's own class (-[PSListController init]; Shuffle calls SpecifiersFromPlist itself).
 * - The list is PUSHED onto Settings' own navigation controller (system back arrow, like every pane), not presented in a
 *   PSRootController with "Done". It and every list pushed from it use Preferences' default coordinators
 *   (PSListControllerDefaultNavigationCoordinator: plain UIKit show/push), not SettingsHostUI's, which would hand a push to
 *   SwiftUI's navigation path ("managed navigation stack") and could drop the UIKit-pushed panes from the stack.
 *   11-25 night: that push was no UIKit push. Settings' stack (SwiftUI.UIKitNavigationController) hands every foreign
 *   -pushViewController:animated: to Settings' UINavigationPresentationAdaptor (SettingsNavigationSplitViewState,
 *   Preferences 0x1000c73xx), which appends a PreferencesControllerRecipe to the navigation path of the DETAIL stack. With no
 *   sidebar row selected that stack's root is empty: SwiftUI showed [list, blank detail root, Tweaks] = the blank page on the
 *   way back. SwiftUI's own pushes go through -_swiftui_pushViewController:animated: (the same method with the adaptor
 *   switched off); the Tweaks list and everything pushed above it now use that one: [list, Tweaks, ...], no path, no
 *   selection. SwiftUI touches the stack again only when its own content changes (NavigationStackCoordinator compares
 *   structural seeds; will/didShow only act when the stack is SHORTER than its content); if it then pushes a pane of its
 *   own above Tweaks (a settings link opened meanwhile), ours are taken out first so that its count stays right.
 * - The row uses Shuffle's own "Tweaks" icon (shuffle.bundle/tweak.png) and the section look of Apple's rows: corner radius,
 *   inset and height read from the list's own section backgrounds/cells (UIKit's _UITableInsetGroupedStyleDefaultCornerRadius
 *   gives 26 pt with Solarium on a phone: the fallback), plus a chevron.
 */
#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#import <objc/runtime.h>
#import <objc/message.h>
#import <dlfcn.h>
#include <fcntl.h>
#include <unistd.h>

#define PL_DIR   @"/var/jb/Library/PreferenceLoader/Preferences"
#define LIBPREFS "/var/jb/usr/lib/libprefs.dylib"
#define SHUFFLE_BUNDLE @"/var/jb/Library/PreferenceBundles/shuffle.bundle"   // its "tweak" image = Shuffle's Tweaks icon
#define ICON_FILE @"/hakios/share/tweaks-icon/tweak@3x.png"   // the same picture built in (root26-darwin.sh, 11-26): without Shuffle too
#define SIDEBAR  @"com.apple.settings.sidebar.collectionView"   // string in Preferences.app (SettingsApp)
#define SIDEBAR_HOST "SettingsSidebarListItemIdentifier"           // in the class name of the list's SwiftUI host view
#define ROW_TAG  0x7EA5
#define CHEVRON_TAG 0x7EA6
#define INSET_TRIES 6                                            // contentInset given up after this many SwiftUI resets
#define LOOK_TRIES 40                                            // layouts spent looking for Apple's section look
#define ICON_PT 28                                               // Settings asks IconServices for 28x28 pt icons (log)
#define SUI_NAV  "_TtC7SwiftUI25UIKitNavigationController"        // Settings' stack; its push hands over to Settings' adaptor
#define FALLBACK_RADIUS 26                                       // _UITableInsetGroupedStyleDefaultCornerRadius, Solarium

static void say(NSString *fmt, ...) NS_FORMAT_FUNCTION(1, 2);
static void
say(NSString *fmt, ...)
{
	static int said;
	if (said++ > 160) {
		return;
	}
	va_list ap;
	va_start(ap, fmt);
	NSString *s = [[NSString alloc] initWithFormat:fmt arguments:ap];
	va_end(ap);
	NSString *line = [NSString stringWithFormat:@"hakios-tweakprefs: %@\n", s];
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK);
	if (fd >= 0) {
		const char *c = line.UTF8String;
		write(fd, c, strlen(c));
		close(fd);
	}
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

static void
set_ivar(id obj, Class owner, const char *name, id value)       // a strong ivar of PSListController / PSViewController (ARC)
{
	Ivar iv = owner != Nil ? class_getInstanceVariable(owner, name) : NULL;
	if (iv != NULL && obj != nil) {
		object_setIvarWithStrongDefault(obj, iv, value);
	}
}

// ---------- libprefs on iOS 27: the list keeps its bundle controllers ----------

// a retained (empty) array in _bundleControllers before SpecifiersFromPlist sees &_bundleControllers: it then only adds to it
static void
keep_bundle_controllers(id list)
{
	Ivar iv = class_getInstanceVariable(objc_getClass("PSListController"), "_bundleControllers");
	if (iv == NULL || list == nil) {
		return;
	}
	__unsafe_unretained id have = object_getIvar(list, iv);
	if (have == nil) {
		object_setIvarWithStrongDefault(list, iv, [NSMutableArray array]);
	}
}

static IMP orig_from_entry;
static id
my_from_entry(id self, SEL _cmd, id entry, id path, id title)
{
	keep_bundle_controllers(self);
	return ((id (*)(id, SEL, id, id, id))orig_from_entry)(self, _cmd, entry, path, title);
}

// tweaks that call SpecifiersFromPlist themselves with &_bundleControllers (Shuffle's shuffle.dylib dlsyms
// "SpecifiersFromPlist" and names "_bundleControllers") get the same: every list whose class is not Apple's (not in
// /System, /usr/lib or /Applications, or made at run time like ours) starts with a retained array. -[PSListController init] is the
// designated one on 27 (-initForContentSize: only calls it).
typedef id __attribute__((ns_returns_retained)) (*init_imp_t)(id __attribute__((ns_consumed)), SEL);
static init_imp_t orig_list_init;
static id __attribute__((ns_returns_retained))
my_list_init(id __attribute__((ns_consumed)) self, SEL _cmd)
{
	id me = orig_list_init(self, _cmd);
	const char *img = me != nil ? class_getImageName(object_getClass(me)) : NULL;
	if (me != nil && (img == NULL || (strncmp(img, "/System/", 8) != 0 && strncmp(img, "/usr/lib/", 9) != 0 &&
	    strncmp(img, "/Applications/", 14) != 0))) {
		keep_bundle_controllers(me);
	}
	return me;
}

// once libprefs is loaded (PreferenceLoader loads it; tweak_specifiers dlopens it): every list a tweak fills through it is safe
static void
wrap_libprefs(void)
{
	static BOOL done;
	SEL sel = sel_registerName("specifiersFromEntry:sourcePreferenceLoaderBundlePath:title:");
	Class ps = objc_getClass("PSListController");
	if (done || ps == Nil || class_getInstanceMethod(ps, sel) == NULL) {
		return;
	}
	done = replace(ps, sel, (IMP)my_from_entry, &orig_from_entry);
	say(@"libprefs: %s (its lists keep a retained bundle-controller array; iOS 27 hands back an autoreleased one)",
	    done ? "wrapped" : "NOT wrapped");
}

// ---------- the list: HKTweaksListController : PSListController (made at run time, no Preferences headers) ----------

static NSArray *
tweak_specifiers(id list)
{
	if (dlopen(LIBPREFS, RTLD_NOW) == NULL) {               // normally already loaded by PreferenceLoader.dylib
		say(@"libprefs: %s", dlerror());
	}
	wrap_libprefs();
	SEL fromEntry = sel_registerName("specifiersFromEntry:sourcePreferenceLoaderBundlePath:title:");
	SEL passes = sel_registerName("environmentPassesPreferenceLoaderFilter:");
	Class spec = objc_getClass("PSSpecifier");
	NSMutableArray *out = [NSMutableArray array];
	NSArray *items = [[[NSFileManager defaultManager] contentsOfDirectoryAtPath:PL_DIR error:NULL]
	    sortedArrayUsingSelector:@selector(localizedCaseInsensitiveCompare:)];

	keep_bundle_controllers(list);                           // also if the wrapper could not be put in
	for (NSString *item in items) {
		if (![item.pathExtension isEqualToString:@"plist"]) {
			continue;
		}
		NSString *full = [PL_DIR stringByAppendingPathComponent:item];
		NSDictionary *pl = [NSDictionary dictionaryWithContentsOfFile:full];
		NSDictionary *entry = pl[@"entry"];
		if (![entry isKindOfClass:[NSDictionary class]]) {
			continue;
		}
		id filter = pl[@"filter"] ?: pl[@"pl_filter"];
		if (filter != nil && [spec respondsToSelector:passes] &&
		    !((BOOL (*)(id, SEL, id))objc_msgSend)(spec, passes, filter)) {
			continue;
		}
		if (![list respondsToSelector:fromEntry]) {
			say(@"libprefs category missing -- %@ skipped", item);
			continue;
		}
		NSArray *s = ((id (*)(id, SEL, id, id, id))objc_msgSend)(list, fromEntry, entry,
		    [full stringByDeletingLastPathComponent], [item stringByDeletingPathExtension]);
		say(@"%@: %lu specifier(s)", item, (unsigned long)s.count);
		if (s.count > 0) {
			[out addObjectsFromArray:s];
		}
	}
	return out;
}

static id
hk_specifiers(id self, SEL _cmd)
{
	Ivar iv = class_getInstanceVariable(objc_getClass("PSListController"), "_specifiers");
	id have = iv != NULL ? object_getIvar(self, iv) : nil;
	if (have == nil) {
		NSMutableArray *all = [tweak_specifiers(self) mutableCopy];
		if (all.count == 0) {
			id empty = ((id (*)(id, SEL, id))objc_msgSend)(objc_getClass("PSSpecifier"),
			    sel_registerName("groupSpecifierWithName:"), @"No tweak settings installed");
			[all addObject:empty];
		}
		have = all;
		if (iv != NULL) {
			object_setIvarWithStrongDefault(self, iv, have);   // retains, also if the layout is unknown
		}
	}
	return have;
}

// -dealloc: the line after super's -dealloc (which runs -_unloadBundleControllers) = it went through
static void
hk_dealloc(__unsafe_unretained id self, SEL _cmd)
{
	Ivar iv = class_getInstanceVariable(objc_getClass("PSListController"), "_bundleControllers");
	__unsafe_unretained NSArray *bc = iv != NULL ? object_getIvar(self, iv) : nil;
	unsigned long n = (unsigned long)bc.count;
	((void (*)(id, SEL))class_getMethodImplementation(objc_getClass("PSListController"), _cmd))(self, _cmd);
	say(@"Tweaks list released (%lu bundle controller(s) unloaded): no crash", n);
}

// ---------- pushes from the list and below it: Preferences' default (UIKit) coordinators ----------

static Class hk_coordinator_class(void);

// a list pushed from the Tweaks list (a tweak's pane) gets the same coordinators, so its own pushes stay plain UIKit too
static void
use_default_coordinators(id list)
{
	Class ps = objc_getClass("PSListController");
	Class pv = objc_getClass("PSViewController");
	Class nc = hk_coordinator_class();
	Class vc = objc_getClass("PSViewControllerDefaultNavigationCoordinator");
	Class ac = objc_getClass("PSListControllerDefaultSpecifierActionCoordinator");
	// PSViewController keeps a coordinator of its own (same ivar name; a pane that is no list pushes through it):
	// SettingsHostUI's asks the navigation controller for Settings' proxy and appends to the path
	if (pv != Nil && vc != Nil && [list isKindOfClass:pv]) {
		set_ivar(list, pv, "_navigationCoordinator", [[vc alloc] init]);
	}
	if (ps == Nil || ![list isKindOfClass:ps]) {
		return;
	}
	if (nc != Nil) {
		set_ivar(list, ps, "_navigationCoordinator", [[nc alloc] init]);
	}
	if (ac != Nil) {
		set_ivar(list, ps, "_specifierActionCoordinator", [[ac alloc] init]);
	}
}

static IMP default_push;
static void
hk_push(id self, SEL _cmd, id list, id vc, id root, id applicator, BOOL animated)
{
	use_default_coordinators(vc);
	say(@"push from %@: %@", NSStringFromClass([list class]), NSStringFromClass([vc class]));
	((void (*)(id, SEL, id, id, id, id, BOOL))default_push)(self, _cmd, list, vc, root, applicator, animated);
}

// HKTweaksNavigationCoordinator : PSListControllerDefaultNavigationCoordinator (Preferences.framework, iOS 27): its push =
// the default one (showViewController:sender: on the list, i.e. a push on the list's navigation controller)
static Class
hk_coordinator_class(void)
{
	static Class cls;
	static dispatch_once_t once;
	dispatch_once(&once, ^{
		Class base = objc_getClass("PSListControllerDefaultNavigationCoordinator");
		SEL sel = sel_registerName("listController:pushViewController:givenRootController:"
		    "withModalStylePopupStateApplicator:animated:");
		Method m = base != Nil ? class_getInstanceMethod(base, sel) : NULL;
		if (m == NULL) {
			say(@"PSListControllerDefaultNavigationCoordinator missing: Settings' own coordinator is kept");
			return;
		}
		default_push = method_getImplementation(m);
		cls = objc_allocateClassPair(base, "HKTweaksNavigationCoordinator", 0);
		class_addMethod(cls, sel, (IMP)hk_push, method_getTypeEncoding(m));
		objc_registerClassPair(cls);
	});
	return cls;
}

static Class
tweaks_class(void)
{
	static Class cls;
	static dispatch_once_t once;
	dispatch_once(&once, ^{
		Class base = objc_getClass("PSListController");
		if (base == Nil) {
			return;
		}
		cls = objc_allocateClassPair(base, "HKTweaksListController", 0);
		Method m = class_getInstanceMethod(base, sel_registerName("specifiers"));
		class_addMethod(cls, sel_registerName("specifiers"), (IMP)hk_specifiers, method_getTypeEncoding(m));
		Method d = class_getInstanceMethod([NSObject class], sel_registerName("dealloc"));
		class_addMethod(cls, sel_registerName("dealloc"), (IMP)hk_dealloc, method_getTypeEncoding(d));
		objc_registerClassPair(cls);
	});
	return cls;
}

// ---------- Settings' stack: pushes of and above the Tweaks list bypass Settings' adaptor ----------

typedef void (*push_imp_t)(id, SEL, id, BOOL);
static IMP orig_push, orig_sui_push;                             // -[UIKitNavigationController push… / _swiftui_push…]
static int direct_push;                                          // > 0: one of ours is on its way (main thread)

static NSString *
stack_text(UINavigationController *nav)
{
	NSMutableArray *a = [NSMutableArray array];
	for (UIViewController *v in nav.viewControllers) {
		NSString *n = NSStringFromClass([v class]);
		[a addObject:n.length > 44 ? [n substringToIndex:44] : n];
	}
	return [NSString stringWithFormat:@"[%@]", [a componentsJoinedByString:@" | "]];
}

// index of the Tweaks list in a stack, or NSNotFound
static NSUInteger
our_index(UINavigationController *nav)
{
	Class lc = tweaks_class();
	NSArray *vcs = nav.viewControllers;
	for (NSUInteger i = 0; lc != Nil && i < vcs.count; i++) {
		if ([vcs[i] isKindOfClass:lc]) {
			return i;
		}
	}
	return NSNotFound;
}

// a real UIKit push: SwiftUI's own way if it is there, else UINavigationController's method without SwiftUI's override
static void
push_direct(UINavigationController *nav, UIViewController *vc, BOOL animated)
{
	SEL sui = sel_registerName("_swiftui_pushViewController:animated:");
	Class sn = objc_getClass(SUI_NAV);
	if (sn == Nil || ![nav isKindOfClass:sn]) {
		[nav pushViewController:vc animated:animated];           // a plain UIKit stack: nothing in between
		return;
	}
	direct_push++;
	if ([nav respondsToSelector:sui]) {
		((push_imp_t)objc_msgSend)(nav, sui, vc, animated);
	} else {
		SEL p = @selector(pushViewController:animated:);
		((push_imp_t)class_getMethodImplementation([UINavigationController class], p))(nav, p, vc, animated);
	}
	direct_push--;
}

// any push (a tweak's pane, -showViewController:sender:, a tweak's own code) while the Tweaks list is in the stack
static void
my_push(UINavigationController *self, SEL _cmd, UIViewController *vc, BOOL animated)
{
	if (direct_push > 0 || vc == nil || our_index(self) == NSNotFound) {
		((push_imp_t)orig_push)(self, _cmd, vc, animated);
		return;
	}
	use_default_coordinators(vc);
	push_direct(self, vc, animated);
	say(@"pushed above Tweaks: %@", stack_text(self));
}

// SwiftUI pushes a pane of its own while ours are in the stack: ours go first
static void
my_sui_push(UINavigationController *self, SEL _cmd, UIViewController *vc, BOOL animated)
{
	SEL set = sel_registerName("_swiftui_setViewControllers:animated:");
	NSUInteger at = direct_push > 0 || vc == nil ? NSNotFound : our_index(self);
	if (at == NSNotFound || at == 0 || ![self respondsToSelector:set]) {
		((push_imp_t)orig_sui_push)(self, _cmd, vc, animated);
		return;
	}
	NSArray *all = [[self.viewControllers subarrayWithRange:NSMakeRange(0, at)] arrayByAddingObject:vc];
	say(@"Settings pushes %@: the Tweaks panes are taken out of the stack", NSStringFromClass([vc class]));
	((push_imp_t)objc_msgSend)(self, set, all, animated);
}

static BOOL
hook_stack(void)
{
	static BOOL done;
	Class sn = objc_getClass(SUI_NAV);
	if (!done && sn != Nil) {
		done = replace(sn, @selector(pushViewController:animated:), (IMP)my_push, &orig_push);
		replace(sn, sel_registerName("_swiftui_pushViewController:animated:"), (IMP)my_sui_push, &orig_sui_push);
	}
	return done;
}

// ---------- the entry point: a "Tweaks" row under the SwiftUI root list ----------

static UIViewController *
owner_of(UIView *v)
{
	for (UIResponder *r = v; r != nil; r = r.nextResponder) {
		if ([r isKindOfClass:[UIViewController class]]) {
			return (UIViewController *)r;
		}
	}
	return nil;
}

static __weak UINavigationController *modal_nav;                 // only if no navigation controller was found

@interface HKTweaksTarget : NSObject
+ (void)open:(UIControl *)sender;
+ (void)present:(UIViewController *)list over:(UIViewController *)host sender:(UIView *)sender;
+ (void)close:(id)sender;
@end

@implementation HKTweaksTarget
+ (void)open:(UIControl *)sender
{
	Class lc = tweaks_class();
	if (lc == Nil) {
		say(@"PSListController missing");
		return;
	}
	UIViewController *host = owner_of(sender);
	UINavigationController *nav = host.navigationController;
	for (UIViewController *p = host; nav == nil && p != nil; p = p.parentViewController) {
		if ([p isKindOfClass:[UINavigationController class]]) {
			nav = (UINavigationController *)p;
		}
	}
	if (nav != nil && (nav.transitionCoordinator != nil || [nav.topViewController isKindOfClass:lc])) {
		return;                                          // a second tap while the first push runs
	}

	UIViewController *list = [[lc alloc] init];
	list.title = @"Tweaks";
	list.navigationItem.largeTitleDisplayMode = UINavigationItemLargeTitleDisplayModeNever;
	use_default_coordinators(list);
	keep_bundle_controllers(list);

	if (nav != nil && hook_stack()) {
		say(@"stack before: %@ (%@, split %@)", stack_text(nav), NSStringFromClass([nav class]),
		    nav.splitViewController == nil ? @"none" : nav.splitViewController.collapsed ? @"collapsed" : @"expanded");
		push_direct(nav, list, YES);
		say(@"stack after: %@", stack_text(nav));
		if ([nav.viewControllers containsObject:list]) {
			__weak UINavigationController *wnav = nav;
			dispatch_async(dispatch_get_main_queue(), ^{       // SwiftUI took it out again at once? then the sheet
				if (wnav != nil && list.parentViewController == nil && ![wnav.viewControllers containsObject:list]) {
					say(@"SwiftUI dropped the Tweaks list: %@", stack_text(wnav));
					[HKTweaksTarget present:list over:host sender:sender];
				}
			});
			dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 1500 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
				say(@"stack 1.5 s later: %@", stack_text(wnav));
			});
			return;
		}
		say(@"the push was refused");
	}
	[HKTweaksTarget present:list over:host sender:sender];
}

// the fallback (no stack above the root list, SwiftUI's class unknown, push refused or undone): a sheet with a plain stack
+ (void)present:(UIViewController *)list over:(UIViewController *)host sender:(UIView *)sender
{
	if (list.parentViewController != nil) {
		return;                                          // it is in a stack after all
	}
	UINavigationController *n = [[UINavigationController alloc] initWithRootViewController:list];
	list.navigationItem.rightBarButtonItem = [[UIBarButtonItem alloc]
	    initWithBarButtonSystemItem:UIBarButtonSystemItemClose target:[HKTweaksTarget class] action:@selector(close:)];
	UIViewController *top = host ?: sender.window.rootViewController;
	while (top.presentedViewController != nil) {
		top = top.presentedViewController;
	}
	modal_nav = n;
	[top presentViewController:n animated:YES completion:nil];
	say(@"Tweaks list presented modally over %@", NSStringFromClass([top class]));
}

+ (void)close:(id)sender
{
	UINavigationController *n = modal_nav;
	if (n.presentingViewController != nil && n.presentedViewController == nil && n.transitionCoordinator == nil) {
		[n.presentingViewController dismissViewControllerAnimated:YES completion:nil];
	}
}
@end

static UIImage *
row_icon(void)
{
	static UIImage *icon;
	static dispatch_once_t once;
	dispatch_once(&once, ^{
		UIImage *img = [UIImage imageWithContentsOfFile:ICON_FILE];
		NSString *from = @"built in";
		if (img == nil) {
			NSBundle *b = [NSBundle bundleWithPath:SHUFFLE_BUNDLE];
			img = b != nil ? [UIImage imageNamed:@"tweak" inBundle:b compatibleWithTraitCollection:nil] : nil;
			from = @"shuffle.bundle";
		}
		if (img != nil) {
			CGSize sz = CGSizeMake(ICON_PT, ICON_PT);
			icon = [[[[UIGraphicsImageRenderer alloc] initWithSize:sz] imageWithActions:^(UIGraphicsImageRendererContext *c) {
				[img drawInRect:CGRectMake(0, 0, sz.width, sz.height)];
			}] imageWithRenderingMode:UIImageRenderingModeAlwaysOriginal];
			say(@"row icon: Shuffle's Tweaks icon (%@, %.0fx%.0f, scale %.0f)", from, img.size.width,
			    img.size.height, img.scale);
		} else {
			icon = [UIImage systemImageNamed:@"wrench.and.screwdriver.fill"];
			say(@"row icon: %@ and %@/tweak.png missing -- SF symbol used", ICON_FILE, SHUFFLE_BUNDLE);
		}
	});
	return icon;
}

static void
style_row(UIButton *b, CGFloat radius, UIColor *bg)
{
	UIButtonConfiguration *c = [UIButtonConfiguration grayButtonConfiguration];
	c.title = @"Tweaks";
	c.image = row_icon();
	c.imagePadding = 14;
	c.baseForegroundColor = UIColor.labelColor;
	c.titleTextAttributesTransformer = ^NSDictionary *(NSDictionary *in) {
		NSMutableDictionary *o = [in mutableCopy];
		o[NSFontAttributeName] = [UIFont preferredFontForTextStyle:UIFontTextStyleBody];
		return o;
	};
	c.background.backgroundColor = bg ?: UIColor.secondarySystemGroupedBackgroundColor;
	c.background.cornerRadius = radius;
	c.cornerStyle = UIButtonConfigurationCornerStyleFixed;       // = background.cornerRadius (the section's)
	c.contentInsets = NSDirectionalEdgeInsetsMake(10, 16, 10, 40);
	b.configuration = c;
}

static UIButton *
make_row(void)
{
	UIButton *b = [UIButton buttonWithType:UIButtonTypeSystem];
	style_row(b, FALLBACK_RADIUS, nil);
	b.contentHorizontalAlignment = UIControlContentHorizontalAlignmentLeading;
	b.tag = ROW_TAG;
	UIImageSymbolConfiguration *sc = [UIImageSymbolConfiguration
	    configurationWithFont:[UIFont systemFontOfSize:14 weight:UIFontWeightSemibold] scale:UIImageSymbolScaleSmall];
	UIImageView *chev = [[UIImageView alloc] initWithImage:[UIImage systemImageNamed:@"chevron.forward" withConfiguration:sc]];
	chev.tintColor = UIColor.tertiaryLabelColor;
	chev.userInteractionEnabled = NO;
	chev.tag = CHEVRON_TAG;
	[b addSubview:chev];
	[b addTarget:[HKTweaksTarget class] action:@selector(open:) forControlEvents:UIControlEventTouchUpInside];
	return b;
}

// Settings' root list? Answer kept per view once it has a host (the host is its superview = nextResponder).
static char kSidebarKey, kInsetKey, kLookKey, kLookTriesKey;
static BOOL
is_sidebar(UICollectionView *cv)
{
	NSNumber *known = objc_getAssociatedObject(cv, &kSidebarKey);
	if (known != nil) {
		return known.boolValue;
	}
	if ([cv.accessibilityIdentifier isEqualToString:SIDEBAR]) {
		objc_setAssociatedObject(cv, &kSidebarKey, @YES, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
		return YES;
	}
	UIView *host = cv.superview;
	if (host == nil) {
		return NO;                                       // not decided yet: asked again on the next layout
	}
	UIResponder *next = cv.nextResponder;                // the one the logs showed (same view as the superview here)
	BOOL yes = strstr(class_getName([host class]), SIDEBAR_HOST) != NULL ||
	           (next != nil && strstr(class_getName([next class]), SIDEBAR_HOST) != NULL);
	objc_setAssociatedObject(cv, &kSidebarKey, @(yes), OBJC_ASSOCIATION_RETAIN_NONATOMIC);
	return yes;
}

// Apple's section look in this very list: the widest rounded view near the top of the view tree (a section background
// or a cell's background), its radius / x / width / colour, and a row height from the visible cells
static NSDictionary *
section_look(UICollectionView *cv)
{
	CGFloat width = cv.bounds.size.width, best = 0;
	UIView *found = nil;
	NSMutableArray *todo = [NSMutableArray array];
	for (UIView *v in cv.subviews) {
		if (v.tag != ROW_TAG) {
			[todo addObject:v];
		}
	}
	for (NSUInteger i = 0, level = 0, end = todo.count; i < todo.count; i++) {
		if (i == end) {                                  // views 0, 1 and 2 levels below the collection view
			if (++level > 2) {
				break;
			}
			end = todo.count;
		}
		UIView *v = todo[i];
		CGFloat r = v.layer.cornerRadius;
		if (!v.hidden && r >= 6 && r <= 60 && r > best && v.bounds.size.width >= width * 0.6) {
			best = r;
			found = v;
		}
		if (level < 2) {
			[todo addObjectsFromArray:v.subviews];
		}
	}
	CGFloat h = 0;
	for (UICollectionViewCell *cell in cv.visibleCells) {
		CGFloat ch = cell.bounds.size.height;
		if (ch >= 40 && ch <= 90 && (h == 0 || ch < h)) {
			h = ch;
		}
	}
	if (found == nil || h == 0) {
		return nil;
	}
	CGRect f = [found convertRect:found.bounds toView:cv];
	UIColor *bg = found.backgroundColor;
	if (bg != nil && CGColorGetAlpha([bg resolvedColorWithTraitCollection:cv.traitCollection].CGColor) < 0.5) {
		bg = nil;                                        // a clear cell layer: the row keeps the grouped colour
	}
	return @{ @"r" : @(best), @"x" : @(f.origin.x), @"w" : @(f.size.width), @"h" : @(h),
	          @"class" : NSStringFromClass([found class]), @"bg" : bg ?: [NSNull null] };
}

// the row under the last section; idempotent (runs from UIKit's and from SwiftUI's own layoutSubviews)
static void
place_row(UICollectionView *self)
{
	if (!is_sidebar(self)) {
		return;
	}
	UIButton *row = [self viewWithTag:ROW_TAG];
	if (row == nil) {
		row = make_row();
		[self addSubview:row];
		say(@"sidebar collection view found: %@ in %@; Tweaks row added", NSStringFromClass([self class]),
		    NSStringFromClass([self.superview class]));
	}
	NSDictionary *look = objc_getAssociatedObject(self, &kLookKey);
	if (look == nil) {
		NSUInteger tries = [objc_getAssociatedObject(self, &kLookTriesKey) unsignedIntegerValue];
		if (tries < LOOK_TRIES) {
			objc_setAssociatedObject(self, &kLookTriesKey, @(tries + 1), OBJC_ASSOCIATION_RETAIN_NONATOMIC);
			look = section_look(self);
			if (look != nil) {
				id bg = look[@"bg"];
				style_row(row, [look[@"r"] doubleValue], bg == [NSNull null] ? nil : bg);
				say(@"row look from %@: corner radius %.1f, x %.1f, width %.1f, height %.1f", look[@"class"],
				    [look[@"r"] doubleValue], [look[@"x"] doubleValue], [look[@"w"] doubleValue], [look[@"h"] doubleValue]);
			} else if (tries + 1 == LOOK_TRIES) {
				look = @{};
				say(@"row look: no rounded section view found in %u layouts -- radius %d (UIKit's inset-grouped default)",
				    LOOK_TRIES, FALLBACK_RADIUS);
			}
			if (look != nil) {
				objc_setAssociatedObject(self, &kLookKey, look, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
			}
		}
	}
	CGFloat h = look[@"h"] != nil ? [look[@"h"] doubleValue] : 52, gap = 24, side = 16;
	UIEdgeInsets in = self.contentInset;
	if (in.bottom < h + 2 * gap) {                       // room under the last section (SwiftUI may reset it)
		NSUInteger tries = [objc_getAssociatedObject(self, &kInsetKey) unsignedIntegerValue];
		if (tries < INSET_TRIES) {                       // never fight SwiftUI in a loop (watchdog)
			objc_setAssociatedObject(self, &kInsetKey, @(tries + 1), OBJC_ASSOCIATION_RETAIN_NONATOMIC);
			in.bottom += h + 2 * gap;
			self.contentInset = in;
			if (tries + 1 == INSET_TRIES) {
				say(@"contentInset reset by SwiftUI %u times: left alone now", INSET_TRIES);
			}
		}
	}
	CGRect f;
	if (look[@"x"] != nil) {
		f = CGRectMake([look[@"x"] doubleValue], self.contentSize.height + gap, [look[@"w"] doubleValue], h);
	} else {
		f = CGRectMake(side + self.safeAreaInsets.left, self.contentSize.height + gap,
		    self.bounds.size.width - 2 * side - self.safeAreaInsets.left - self.safeAreaInsets.right, h);
	}
	if (!CGRectEqualToRect(row.frame, f)) {
		row.frame = f;
		UIView *chev = [row viewWithTag:CHEVRON_TAG];
		CGSize cs = chev.intrinsicContentSize;
		chev.frame = CGRectMake(f.size.width - 16 - cs.width, (f.size.height - cs.height) / 2, cs.width, cs.height);
	}
	[self bringSubviewToFront:row];
}

static IMP orig_layout;
static void
my_layout(UICollectionView *self, SEL _cmd)
{
	((void (*)(id, SEL))orig_layout)(self, _cmd);
	place_row(self);
}

// SwiftUI.UpdateCoalescingCollectionView overrides layoutSubviews (class-dump of iOS 27's SwiftUI): hooked too, so the row
// is placed even if that override does not reach -[UICollectionView layoutSubviews]
#define SUI_CV "_TtC7SwiftUI30UpdateCoalescingCollectionView"
static IMP orig_layout_sui;
static void
my_layout_sui(UICollectionView *self, SEL _cmd)
{
	((void (*)(id, SEL))orig_layout_sui)(self, _cmd);
	place_row(self);
}

// first runs: log every collection view's identifier once, in case SwiftUI does not hand the id to UIKit
static IMP orig_move;
static void
my_move(UICollectionView *self, SEL _cmd)
{
	((void (*)(id, SEL))orig_move)(self, _cmd);
	static int logged;
	if (self.window != nil && logged < 4) {                  // a few only: say() stops after 80 lines per process
		logged++;
		say(@"collection view %@ id '%@' in %@", NSStringFromClass([self class]), self.accessibilityIdentifier,
		    NSStringFromClass([self.nextResponder class]));
	}
}

__attribute__((constructor)) static void
hakios_tweakprefs_init(void)
{
	if (strcmp(getprogname(), "Preferences") != 0) {
		return;
	}
	BOOL a = replace([UICollectionView class], @selector(layoutSubviews), (IMP)my_layout, &orig_layout);
	BOOL b = replace([UICollectionView class], @selector(didMoveToWindow), (IMP)my_move, &orig_move);
	Class sui = objc_getClass(SUI_CV);
	BOOL c = sui != Nil && class_getInstanceMethod(sui, @selector(layoutSubviews)) != NULL &&
	         replace(sui, @selector(layoutSubviews), (IMP)my_layout_sui, &orig_layout_sui);
	BOOL d = replace(objc_getClass("PSListController"), @selector(init), (IMP)my_list_init, (IMP *)&orig_list_init);
	NSArray *pl = [[NSFileManager defaultManager] contentsOfDirectoryAtPath:PL_DIR error:NULL];
	say(@"built in: layoutSubviews %s, SwiftUI layoutSubviews %s, didMoveToWindow %s, PSListController init %s; "
	    "PreferenceLoader dir has %lu file(s): %@", a ? "hooked" : "MISSING", c ? "hooked" : "MISSING",
	    b ? "hooked" : "MISSING", d ? "hooked" : "MISSING", (unsigned long)pl.count, [pl componentsJoinedByString:@", "]);
	BOOL e = hook_stack();
	say(@"stack: pushes %s, SwiftUI's own %s", e ? "hooked" : "MISSING", orig_sui_push != NULL ? "hooked" : "MISSING");
	wrap_libprefs();                                         // if PreferenceLoader already loaded libprefs
}
