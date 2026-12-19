/*
 * (2026-12-01) Files' "Recently Deleted" = the On My iPhone storage's .Trash folder, as it is.
 *
 * Deleted files DO go to <group.com.apple.FileProvider.LocalStorage>/File Provider Storage/.Trash (libhakios-trashprobe,
 * 11-28), but on iOS 27 Recently Deleted is a Spotlight SEARCH for trashed items (FPSearchTrashCollection), and the search
 * index does not work here (Files' own search finds nothing either) -- so the view stays empty. The owner's wish: show the
 * .Trash folder when Recently Deleted is tapped. So the collections Files asks for that view are made as the collection
 * of that folder instead (-[FPItemManager newCollectionWithItemAtURL:skipValidation:error:], what a folder is browsed
 * with); the view, its title and its sidebar row stay Apple's. Anything refused: Apple's own collection, as without this.
 * Lines: "hakios: files-trash: ..." on /dev/console (the first calls, and each collection's item count 3 s later).
 * (MRR file: libhakios-files is built without ARC.)
 */
#import <Foundation/Foundation.h>
#include <fcntl.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <mach-o/dyld.h>
#include <dlfcn.h>
#include <errno.h>
#include <stdarg.h>
#include <unistd.h>

static void
tsay(const char *format, ...)
{
	static int fd = -2;
	static unsigned said;
	char line[600];
	va_list ap;
	int n;

	if (said++ >= 80) {
		return;
	}
	if (fd == -2) {
		fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_CLOEXEC);
	}
	n = snprintf(line, sizeof(line), "hakios: files-trash(%s): ", getprogname());
	va_start(ap, format);
	vsnprintf(line + n, sizeof(line) - (size_t)n, format, ap);
	va_end(ap);
	strlcat(line, "\n", sizeof(line));
	(void)write(fd >= 0 ? fd : 2, line, strlen(line));
}

#define FALLBACK_TRASH "/var/mobile/Containers/Shared/AppGroup/EAE98FEA-A6DD-467C-B443-7C0FB2D03B42/File Provider Storage/.Trash"

static NSURL *
trash_url(void)
{
	static NSURL *url;
	static dispatch_once_t once;

	dispatch_once(&once, ^{
		NSURL *group = [[NSFileManager defaultManager]
		    containerURLForSecurityApplicationGroupIdentifier:@"group.com.apple.FileProvider.LocalStorage"];
		NSURL *u = group != nil ? [[group URLByAppendingPathComponent:@"File Provider Storage" isDirectory:YES]
		    URLByAppendingPathComponent:@".Trash" isDirectory:YES] : nil;

		if (u == nil) {
			u = [NSURL fileURLWithPath:@FALLBACK_TRASH isDirectory:YES];
		}
		url = [u retain];
		tsay("the trash folder: %s (%s)", url.path.UTF8String ?: "?", group != nil ? "the local storage's group" : "the known path");
	});
	return url;
}

static void
count_later(id collection, const char *what)
{
	[collection retain];
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
		@try {
			NSArray *items = [collection respondsToSelector:@selector(items)] ? [collection performSelector:@selector(items)] : nil;
			tsay("%s: %lu items after 3 s (%s)", what, (unsigned long)items.count, class_getName([collection class]));
		} @catch (NSException *e) {
			tsay("%s: items? %s", what, e.reason.UTF8String ?: "?");
		}
		[collection release];
	});
}

/*
 * (all67: the folder's collection by URL listed 0 items and the view said "Content Unavailable") The File Provider way to
 * list a domain's trash: its trash container, NSFileProviderTrashContainerItemIdentifier, in the On My iPhone domain (the
 * domain taken from the .Trash folder's own item, else from its parent's). +1, or nil.
 */
static id
container_collection(id manager, const char *what)
{
	NSError *error = nil;
	id item = nil, domain = nil;
	SEL item_for_url = @selector(itemForURL:error:);

	@try {
		NSURL *urls[2] = { trash_url(), [trash_url() URLByDeletingLastPathComponent] };
		for (int i = 0; i < 2 && domain == nil; i++) {
			error = nil;
			item = ((id (*)(id, SEL, NSURL *, NSError **))objc_msgSend)(manager, item_for_url, urls[i], &error);
			id iid = [item respondsToSelector:@selector(itemID)] ? [item performSelector:@selector(itemID)] : nil;
			domain = [item respondsToSelector:@selector(providerDomainID)] ? [item performSelector:@selector(providerDomainID)] : nil;
			tsay("%s: item of %s: %s, id %s, domain %s%s%s", what, i == 0 ? ".Trash" : "its parent",
			    item ? class_getName([item class]) : "none", iid ? [[iid description] UTF8String] : "-",
			    domain ? [[domain description] UTF8String] : "-", error ? ", error " : "",
			    error ? [[NSString stringWithFormat:@"%@ %ld", error.domain, (long)error.code] UTF8String] : "");
		}
	} @catch (NSException *e) {
		tsay("%s: itemForURL threw %s", what, e.reason.UTF8String ?: "?");
		return nil;
	}
	if (domain == nil) {
		return nil;
	}
	NSString **trash_id = dlsym(RTLD_DEFAULT, "NSFileProviderTrashContainerItemIdentifier");
	NSString *ident = trash_id != NULL && *trash_id != nil ? *trash_id : @"NSFileProviderTrashContainerItemIdentifier";
	Class idc = objc_getClass("FPItemID");
	id iid = idc ? ((id (*)(id, SEL, id, id))objc_msgSend)([idc alloc], @selector(initWithProviderDomainID:itemIdentifier:), domain, ident) : nil;
	id c = nil;

	if (iid != nil && [manager respondsToSelector:@selector(newCollectionWithItemID:)]) {
		@try {
			c = ((id (*)(id, SEL, id))objc_msgSend)(manager, @selector(newCollectionWithItemID:), iid);
		} @catch (NSException *e) {
			tsay("%s: the trash container's collection threw %s", what, e.reason.UTF8String ?: "?");
		}
	}
	[iid release];
	tsay("%s: the trash container (%s) collection: %s", what, ident.UTF8String, c ? class_getName([c class]) : "none");
	if (c != nil) {
		count_later(c, "the trash container");
	}
	return c;
}

/* the .Trash folder's collection, +1 (a new... method's), or nil */
static id
folder_collection(id manager, const char *what)
{
	SEL sel = @selector(newCollectionWithItemAtURL:skipValidation:error:);
	NSError *error = nil;
	id c = container_collection(manager, what);

	if (c != nil) {
		return c;
	}

	if (![manager respondsToSelector:sel]) {
		tsay("%s: no newCollectionWithItemAtURL:skipValidation:error: -- Apple's own", what);
		return nil;
	}
	@try {
		c = ((id (*)(id, SEL, NSURL *, BOOL, NSError **))objc_msgSend)(manager, sel, trash_url(), YES, &error);
	} @catch (NSException *e) {
		tsay("%s: the folder's collection threw %s -- Apple's own", what, e.reason.UTF8String ?: "?");
		return nil;
	}
	if (c == nil) {
		tsay("%s: the folder's collection refused (%s %ld) -- Apple's own", what, error.domain.UTF8String ?: "?", (long)error.code);
		return nil;
	}
	tsay("%s: the .Trash folder's collection instead (%s)", what, class_getName([c class]));
	count_later(c, what);
	return c;
}

static id (*orig_new_trash)(id, SEL);
static id (*orig_new_search_trash)(id, SEL);
static id (*orig_trash_for_domain)(id, SEL, id);

static id
my_new_trash(id self, SEL _cmd)
{
	id c = folder_collection(self, "newTrashCollection");
	return c != nil ? c : orig_new_trash(self, _cmd);
}

/* (searching in Recently Deleted: Apple's, logged) */
static id
my_new_search_trash(id self, SEL _cmd)
{
	id c = orig_new_search_trash(self, _cmd);
	tsay("newSearchTrashCollection -> %s (Apple's)", c != nil ? class_getName([c class]) : "nil");
	return c;
}

static id
my_trash_for_domain(id self, SEL _cmd, id domain)
{
	id c = folder_collection(self, "trashCollectionForProviderDomain:");
	return c != nil ? [c autorelease] : orig_trash_for_domain(self, _cmd, domain);
}

/* (all67: "Content Unavailable") a collection's error, said (the first ones) */
static void (*orig_did_error)(id, SEL, id, id);
static void
my_did_error(id self, SEL _cmd, id error, id observation)
{
	static int told;
	if (told++ < 10) {
		tsay("%s error: %s", class_getName([self class]), [[error description] UTF8String] ?: "?");
	}
	orig_did_error(self, _cmd, error, observation);
}

static int hooked;

static void
hook_one(Class cls, SEL sel, IMP mine, IMP *orig)
{
	Method m = class_getInstanceMethod(cls, sel);

	if (m == NULL) {
		tsay("no -[FPItemManager %s]", sel_getName(sel));
		return;
	}
	*orig = method_setImplementation(m, mine);
}

static void
try_hook(void)
{
	Class cls = objc_getClass("FPItemManager");

	if (cls == Nil || __sync_lock_test_and_set(&hooked, 1)) {
		return;
	}
	hook_one(cls, @selector(newTrashCollection), (IMP)my_new_trash, (IMP *)&orig_new_trash);
	hook_one(cls, @selector(newSearchTrashCollection), (IMP)my_new_search_trash, (IMP *)&orig_new_search_trash);
	hook_one(cls, @selector(trashCollectionForProviderDomain:), (IMP)my_trash_for_domain, (IMP *)&orig_trash_for_domain);
	Class coll = objc_getClass("FPItemCollection");
	Method m = coll ? class_getInstanceMethod(coll, @selector(_didEncounterError:forObservationID:)) : NULL;
	if (m != NULL) {
		orig_did_error = (void (*)(id, SEL, id, id))method_setImplementation(m, (IMP)my_did_error);
	}
	tsay("Recently Deleted = the .Trash folder (FPItemManager hooked; collection errors %s)", m ? "said" : "not seen");
}

static void
image_added(const struct mach_header *header, intptr_t slide)
{
	(void)header;
	(void)slide;
	if (!hooked) {
		try_hook();
	}
}

/*
 * (2026-12-03 probe, owner: "just show .Trash in Recently Deleted") Before a screen of our own: can Files read the .Trash
 * folder itself (its sandbox), and which view controller is Recently Deleted. Lines "hakios: files-trash(Files): probe ..."
 */
static void
probe_read(const char *when)
{
	NSURL *t = trash_url();
	NSError *error = nil;
	NSArray *names = [[NSFileManager defaultManager] contentsOfDirectoryAtPath:t.path error:&error];
	int fd = open(t.path.fileSystemRepresentation, O_RDONLY | O_DIRECTORY);
	int e = fd < 0 ? errno : 0;

	if (fd >= 0) {
		close(fd);
	}
	if (names != nil) {
		NSMutableString *some = [NSMutableString string];
		for (NSUInteger i = 0; i < names.count && i < 6; i++) {
			[some appendFormat:@"%@%@", i ? @", " : @"", names[i]];
		}
		tsay("probe (%s): .Trash readable: %lu entries [%s]", when, (unsigned long)names.count, some.UTF8String);
	} else {
		tsay("probe (%s): .Trash NOT readable: %s %ld (open: errno %d)", when, error.domain.UTF8String ?: "?", (long)error.code, e);
	}
	NSArray *up = [[NSFileManager defaultManager] contentsOfDirectoryAtPath:[t URLByDeletingLastPathComponent].path error:NULL];
	tsay("probe (%s): File Provider Storage: %s", when, up ? [NSString stringWithFormat:@"%lu entries", (unsigned long)up.count].UTF8String
	    : "NOT readable");
}

/* (12-03) for trash_screen.m: the log line and the trash folder; and each screen that appears, to it */
void hakios_files_tsay(const char *format, ...) __attribute__((format(printf, 1, 2)));
void
hakios_files_tsay(const char *format, ...)
{
	char line[500];
	va_list ap;

	va_start(ap, format);
	vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	tsay("%s", line);
}

NSURL *hakios_files_trash_url(void);
NSURL *
hakios_files_trash_url(void)
{
	return trash_url();
}

void hakios_files_screen_appeared(id vc);
void hakios_files_sweep(const char *why);
void hakios_files_icons_start(void);

static void (*orig_did_appear)(id, SEL, BOOL);
static void
my_did_appear(id self, SEL _cmd, BOOL animated)
{
	static NSMutableSet *seen;
	const char *name = class_getName([self class]);

	orig_did_appear(self, _cmd, animated);
	@try {
		hakios_files_screen_appeared(self);
	} @catch (NSException *e) {
		tsay("screen: our Recently Deleted threw %s", e.reason.UTF8String ?: "?");
	}
	if (seen == nil) {
		seen = [[NSMutableSet alloc] init];
	}
	NSString *title = [self respondsToSelector:@selector(title)] ? [self performSelector:@selector(title)] : nil;
	NSString *key = [NSString stringWithFormat:@"%s|%@", name, title ?: @""];
	if (![seen containsObject:key] && seen.count < 60) {
		[seen addObject:key];
		tsay("probe: screen %s, title '%s'", name, title.UTF8String ?: "");
		if (title != nil && [title rangeOfString:@"Deleted"].location != NSNotFound) {
			probe_read("Recently Deleted shown");
		}
	}
}

__attribute__((constructor)) static void
trash_view_start(void)
{
	/* (Files only: the document picker's service keeps Apple's) */
	if (strcmp(getprogname(), "Files") != 0) {
		return;
	}
	try_hook();
	if (!hooked) {
		_dyld_register_func_for_add_image(image_added);
	}
	/*
	 * (all140 owner: Files reopened straight into Recently Deleted = "Content Unavailable") The screens were watched only
	 * 3 s after launch: a Recently Deleted restored at launch came before. Watched from the start now (UIKit is loaded:
	 * this library links it), and at 1.5 s and 3 s whatever is already on screen is looked at too.
	 */
	Class vc = objc_getClass("UIViewController");
	Method m = vc ? class_getInstanceMethod(vc, @selector(viewDidAppear:)) : NULL;
	if (m != NULL) {
		orig_did_appear = (void (*)(id, SEL, BOOL))method_setImplementation(m, (IMP)my_did_appear);
		tsay("probe: screens are logged (from launch)");
	}
	/* (12-03) Apple's lists' file icons: made whole (trash_screen.m) -- now, and again if its framework was not in yet */
	hakios_files_icons_start();
	for (int half = 3; half <= 6; half += 3) {
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, half * NSEC_PER_SEC / 2), dispatch_get_main_queue(), ^{
			hakios_files_icons_start();
			if (half == 6) {
				probe_read("3 s after launch");
			}
			@try {
				hakios_files_sweep(half == 3 ? "1.5 s after launch" : "3 s after launch");
			} @catch (NSException *e) {
				tsay("screen: the sweep threw %s", e.reason.UTF8String ?: "?");
			}
		});
	}
}
