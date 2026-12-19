/*
 * (2026-12-03) Files' "Recently Deleted", our own screen: the On My iPhone storage's .Trash folder, read and changed directly.
 *
 * Why: on iOS 27 Recently Deleted is a search of the file provider's index for trashed items, and that index does not
 * work on this port (Files' own search finds nothing either). trash_view.m's way (the folder's collection from
 * fileproviderd) gave "Content Unavailable" too: fileproviderd has no items for the .Trash folder. But Files itself CAN
 * read it (12-03 probe: 8 entries, readable at launch and when Recently Deleted is shown; owner's wish: "just show .Trash").
 *
 * Where it goes (all132-all134): Apple's Recently Deleted screen (DocumentManagerExecutables.DOCItemCollectionViewController,
 * title "Recently Deleted") puts its "Content Unavailable" (DOCErrorViewController) up as its own layer, and hides the
 * screen's content meanwhile: our list goes INTO that layer, whose own views are hidden.
 *
 * The look, as the owner's iPhone on iOS 27 (reference\1.png - 4.png, 12-03): a plain white list under the note "Recently
 * deleted items may be permanently deleted by your storage provider."; each row the file's own document icon (the
 * system's, UIDocumentInteractionController), its name, "11/30/26 - 836 KB"; sorted by name; "N items" in bold at the
 * bottom. Swipe left: Recover (grey) and Delete (red, a trash icon). A long press: Copy (large, on top), Get Info, Recover
 * (trash.slash), Delete Now (red). Apple's "..." > Select (its setEditing:animated:) turns ours to selecting too, with a
 * bar of Recover / Delete for the selection (Recover All / Delete All with none). Delete asks first: "You can't undo
 * this action". Recover moves the item back to On My iPhone (a name already there gets " 2", " 3"...); fileproviderd
 * sees the moves on disk by itself. The date shown: when it was moved in (APFS's date added; ctime only without one).
 *
 * Lines "hakios: files-trash(Files): screen: ..." on /dev/console. (MRR: libhakios-files is built without ARC.)
 */
#import <UIKit/UIKit.h>
#import <QuickLookThumbnailing/QuickLookThumbnailing.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <sys/stat.h>

void hakios_files_tsay(const char *format, ...) __attribute__((format(printf, 1, 2)));
NSURL *hakios_files_trash_url(void);

@interface HakiosTrashItem : NSObject
@property (nonatomic, copy) NSString *name;
@property (nonatomic, retain) NSURL *url;
@property (nonatomic) long long size;
@property (nonatomic, retain) NSDate *deleted;
@property (nonatomic) BOOL folder;
@end

@implementation HakiosTrashItem
- (void)dealloc
{
	[_name release];
	[_url release];
	[_deleted release];
	[super dealloc];
}
@end

@interface HakiosTrashController : UIViewController <UITableViewDataSource, UITableViewDelegate>
@property (nonatomic, retain) NSArray *items;
@property (nonatomic, retain) UITableView *table;
@property (nonatomic, retain) UILabel *count;
@property (nonatomic, retain) UIToolbar *bar;
@property (nonatomic, retain) NSLayoutConstraint *countLow, *countHigh;
/* (selecting: the bar Apple shows on screen, and our Select All / Deselect All in it -- reference\5.png, 6.png) */
@property (nonatomic, assign) UINavigationItem *nav;
@property (nonatomic, retain) UIBarButtonItem *allButton;
- (void)reload;
- (void)setSelecting:(BOOL)on;
- (void)updateBar;
@end

/* ---- the pieces ------------------------------------------------------------------------------------------------- */

static NSURL *
storage_url(void)
{
	return [hakios_files_trash_url() URLByDeletingLastPathComponent];
}

/* a name not yet in `folder': the name, else "name 2", "name 3"... (before the extension, as Files names copies) */
static NSURL *
free_url(NSURL *folder, NSString *name)
{
	NSFileManager *fm = [NSFileManager defaultManager];
	NSURL *u = [folder URLByAppendingPathComponent:name];
	NSString *base = name.stringByDeletingPathExtension, *x = name.pathExtension;

	for (int n = 2; [fm fileExistsAtPath:u.path] && n < 1000; n++) {
		NSString *candidate = [NSString stringWithFormat:@"%@ %d", base, n];
		if (x.length > 0) {
			candidate = [candidate stringByAppendingPathExtension:x];
		}
		u = [folder URLByAppendingPathComponent:candidate];
	}
	return u;
}

/*
 * (12-03 owner) Document icons as on an iPhone: a page (and a zip page with the zipper), 118 x 155 px with 2 px white
 * around (doc_pages.h: drawn by gen-doc-pages.py at build time, or DOC_PAGES_H=FILE), and under it the kind's label, small and grey -- nothing in the middle for a kind iOS does not know (no
 * "?": 7.jpg's .ipa / .apk have none), no label for a name without a plain extension ("....apk 2"). Measured on 7.jpg:
 * label centred at 84.8 % of the page's height, its capitals 7.1 % of it, grey 191.
 * (On this port iOS's own document icons come out with a transparent page: only the label -- and a "?" -- show. That
 * goes for Apple's lists too: hakios_files_icons_start below fixes those.)
 */
#include "doc_pages.h"

static BOOL
is_archive(NSString *ext)
{
	return [@[@"zip", @"gz", @"tgz", @"tar", @"rar", @"7z", @"bz2", @"xz", @"zst", @"cpio"] containsObject:ext.lowercaseString];
}

static UIImage *
apple_page(BOOL zip)
{
	static UIImage *page, *zipped;
	static dispatch_once_t once;

	dispatch_once(&once, ^{
		page = [[UIImage alloc] initWithData:[NSData dataWithBytes:doc_page_png length:doc_page_png_len]];
		zipped = [[UIImage alloc] initWithData:[NSData dataWithBytes:doc_zip_png length:doc_zip_png_len]];
	});
	return zip ? zipped : page;
}

/* the label shown: the extension, capitals, if it is a plain one (letters and digits, 1 to 5) */
static NSString *
label_of(NSString *ext)
{
	if (ext.length == 0 || ext.length > 5) {
		return nil;
	}
	for (NSUInteger i = 0; i < ext.length; i++) {
		unichar c = [ext characterAtIndex:i];
		if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))) {
			return nil;
		}
	}
	return ext.uppercaseString;
}

/* Apple's page fitted into `box' (centred), as drawn; returns where */
static CGRect
page_rect(CGRect box)
{
	CGSize p = apple_page(NO).size;
	CGFloat k = MIN(box.size.width / MAX(p.width, 1), box.size.height / MAX(p.height, 1));
	CGSize s = CGSizeMake(p.width * k, p.height * k);
	return CGRectMake(box.origin.x + (box.size.width - s.width) / 2, box.origin.y + (box.size.height - s.height) / 2, s.width,
	    s.height);
}

/* the whole icon of a file of kind `ext' in `box': page (zip page for archives) + label */
static void
draw_doc_icon(CGRect box, NSString *ext)
{
	CGRect at = page_rect(box);
	NSString *label = label_of(ext);

	[apple_page(is_archive(ext)) drawInRect:at];
	if (label != nil) {
		UIFont *font = [UIFont systemFontOfSize:MAX(at.size.height * 0.071 / 0.71, 2) weight:UIFontWeightMedium];
		NSDictionary *a = @{ NSFontAttributeName: font, NSForegroundColorAttributeName: [UIColor colorWithWhite:191.0 / 255 alpha:1] };
		CGSize s = [label sizeWithAttributes:a];
		CGFloat mid = at.origin.y + at.size.height * 0.848;
		[label drawAtPoint:CGPointMake(CGRectGetMidX(at) - s.width / 2, mid - font.capHeight / 2 - (font.ascender - font.capHeight))
		    withAttributes:a];
	}
}

/* (1.png: the list's icon is 32 x 42 points, in a 44 x 56 box) */
static const CGRect list_page = { { 6, 7 }, { 32, 42 } };

static UIImage *
file_icon(NSString *ext)
{
	UIGraphicsImageRenderer *r = [[[UIGraphicsImageRenderer alloc] initWithSize:CGSizeMake(44, 56)] autorelease];

	return [r imageWithActions:^(UIGraphicsImageRendererContext *ctx) {
		draw_doc_icon(list_page, ext);
	}];
}

/*
 * What a system icon shows: is its page there (opaque where the page's upper left is), and has it a coloured mark (an
 * app's, like Safari's on a .download -- the "?" and labels are grey)?
 */
static void
look_at(UIImage *img, BOOL *page_there, BOOL *colour)
{
	const int w = 32, h = 32;
	uint8_t *px = calloc((size_t)(w * h * 4), 1);
	CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
	CGContextRef c = CGBitmapContextCreate(px, w, h, 8, w * 4, cs, kCGImageAlphaPremultipliedLast);
	int opaque = 0, area = 0, coloured = 0;

	CGColorSpaceRelease(cs);
	if (c != NULL && img.CGImage != NULL) {
		CGContextDrawImage(c, CGRectMake(0, 0, w, h), img.CGImage);
		for (int y = 0; y < h; y++) {
			for (int x = 0; x < w; x++) {
				uint8_t *p = px + (y * w + x) * 4;    /* (row 0 = the top) */
				int a = p[3];
				if (x >= 8 && x < 14 && y >= 6 && y < 11) {
					area++;
					opaque += a > 200;
				}
				if (a > 100) {
					int r = p[0] * 255 / a, g = p[1] * 255 / a, b = p[2] * 255 / a;
					coloured += MAX(r, MAX(g, b)) - MIN(r, MIN(g, b)) > 45;
				}
			}
		}
	}
	if (c != NULL) {
		CGContextRelease(c);
	}
	free(px);
	*page_there = area > 0 && opaque * 2 > area;
	*colour = coloured > 4;
}

/* a system icon with no page: Apple's page under its coloured mark, or (no mark) the whole icon ours */
static UIImage *
fixed_icon(UIImage *img, NSString *ext, BOOL colour)
{
	UIGraphicsImageRendererFormat *f = [UIGraphicsImageRendererFormat preferredFormat];
	f.scale = img.scale > 0 ? img.scale : [UIScreen mainScreen].scale;
	f.opaque = NO;
	UIGraphicsImageRenderer *r = [[[UIGraphicsImageRenderer alloc] initWithSize:img.size format:f] autorelease];

	return [r imageWithActions:^(UIGraphicsImageRendererContext *ctx) {
		CGRect box = CGRectMake(0, 0, img.size.width, img.size.height);
		if (colour) {
			[apple_page(NO) drawInRect:page_rect(CGRectInset(box, img.size.width * 0.04, img.size.height * 0.04))];
			[img drawInRect:box];
		} else {
			draw_doc_icon(CGRectInset(box, img.size.width * 0.04, img.size.height * 0.04), ext);
		}
	}];
}

/* (our list) QuickLook's icon with an app's mark: Apple's page under it, in the list's 44 x 56 box */
static UIImage *
paper_icon(UIImage *mark)
{
	UIGraphicsImageRenderer *r = [[[UIGraphicsImageRenderer alloc] initWithSize:CGSizeMake(44, 56)] autorelease];

	return [r imageWithActions:^(UIGraphicsImageRendererContext *ctx) {
		CGRect at = page_rect(list_page);
		[apple_page(NO) drawInRect:at];
		CGFloat k = MIN(at.size.width / MAX(mark.size.width, 1), at.size.height / MAX(mark.size.height, 1)) * 1.1;
		CGSize s = CGSizeMake(mark.size.width * k, mark.size.height * k);
		[mark drawInRect:CGRectMake(CGRectGetMidX(at) - s.width / 2, CGRectGetMidY(at) - s.height / 2, s.width, s.height)];
	}];
}

/*
 * (12-03 owner: "in On My iPhone / Downloads the files have no icons either") Apple's lists: every icon Files makes for a
 * file comes to -[DOCNodeThumbnail thumbnailOperationDidLoadThumbnail:representativeIcon:] (DocumentManagerUICore); one
 * with no page is made whole there before Files keeps it. Folders, photos, PDF previews (page there) are left alone.
 */
static void (*orig_did_load)(id, SEL, id, uintptr_t);

static NSString *
ext_of_thumbnail(id thumb)
{
	id ident = [thumb respondsToSelector:@selector(nodeThumbnailIdentifier)] ? [thumb performSelector:@selector(nodeThumbnailIdentifier)] : nil;
	NSString *ext = [ident respondsToSelector:@selector(fileExtension)] ? [ident performSelector:@selector(fileExtension)] : nil;

	if (ext.length == 0) {
		id node = [thumb respondsToSelector:@selector(node)] ? [thumb performSelector:@selector(node)] : nil;
		for (NSString *s in @[@"filename", @"displayName"]) {
			SEL sel = NSSelectorFromString(s);
			if (ext.length == 0 && [node respondsToSelector:sel]) {
				id name = [node performSelector:sel];
				if ([name isKindOfClass:[NSString class]]) {
					ext = [name pathExtension];
				}
			}
		}
	}
	return [ext isKindOfClass:[NSString class]] ? ext : nil;
}

static BOOL
thumbnail_is_folder(id thumb)
{
	id node = [thumb respondsToSelector:@selector(node)] ? [thumb performSelector:@selector(node)] : nil;
	return [node respondsToSelector:@selector(isFolder)] && ((BOOL (*)(id, SEL))objc_msgSend)(node, @selector(isFolder));
}

static void
my_did_load(id self, SEL sel, id image, uintptr_t representative)
{
	static int said;
	id use = image;

	@try {
		if ([image isKindOfClass:[UIImage class]] && !thumbnail_is_folder(self)) {
			BOOL page = YES, colour = NO;
			NSString *ext = ext_of_thumbnail(self);
			look_at(image, &page, &colour);
			if (!page) {
				use = fixed_icon(image, ext, colour);
			}
			if (said++ < 16) {
				hakios_files_tsay("icons: Files' icon of a .%s (%.0fx%.0f): page %s%s", ext.UTF8String ?: "?",
				    ((UIImage *)image).size.width, ((UIImage *)image).size.height, page ? "there: kept" : "missing: made whole",
				    colour ? ", app's mark kept" : "");
			}
		}
	} @catch (NSException *e) {
		hakios_files_tsay("icons: threw %s", e.reason.UTF8String ?: "?");
	}
	orig_did_load(self, sel, use, representative);
}

void hakios_files_icons_start(void);
void
hakios_files_icons_start(void)
{
	static BOOL done;
	Class c;
	Method m;
	SEL sel = NSSelectorFromString(@"thumbnailOperationDidLoadThumbnail:representativeIcon:");

	if (done || (c = objc_getClass("DOCNodeThumbnail")) == Nil || (m = class_getInstanceMethod(c, sel)) == NULL) {
		if (!done) {
			hakios_files_tsay("icons: DOCNodeThumbnail %s", objc_getClass("DOCNodeThumbnail") ? "has no such method" : "not loaded yet");
		}
		return;
	}
	done = YES;
	orig_did_load = (void (*)(id, SEL, id, uintptr_t))method_getImplementation(m);
	if (!class_addMethod(c, sel, (IMP)my_did_load, method_getTypeEncoding(m))) {
		method_setImplementation(m, (IMP)my_did_load);
	}
	hakios_files_tsay("icons: Files' icons are made whole (%s)", method_getTypeEncoding(m));
}

/* the system's own document icon of a file (the largest), drawn 44 x 56 points as Files' list does; cached by kind */
static UIImage *
document_icon(HakiosTrashItem *item)
{
	static NSMutableDictionary *cache;
	NSString *key = item.folder ? @"/folder" : item.name.pathExtension.lowercaseString;

	if (cache == nil) {
		cache = [[NSMutableDictionary alloc] init];
	}
	UIImage *done = cache[key];
	if (done != nil) {
		return done;
	}
	if (!item.folder) {
		UIImage *mine = file_icon(key);
		cache[key] = mine;
		return mine;
	}
	UIImage *icon = [UIImage systemImageNamed:@"folder.fill"];
	CGSize box = CGSizeMake(44, 56);
	CGFloat scale = MIN(box.width / MAX(icon.size.width, 1), box.height / MAX(icon.size.height, 1));
	CGSize s = CGSizeMake(icon.size.width * scale, icon.size.height * scale);
	UIGraphicsImageRenderer *r = [[[UIGraphicsImageRenderer alloc] initWithSize:box] autorelease];
	UIImage *drawn = [r imageWithActions:^(UIGraphicsImageRendererContext *ctx) {
		CGRect at = CGRectMake((box.width - s.width) / 2, (box.height - s.height) / 2, s.width, s.height);

		if (item.folder) {
			[[icon imageWithTintColor:[UIColor systemBlueColor] renderingMode:UIImageRenderingModeAlwaysOriginal] drawInRect:at];
			return;
		}
		[icon drawInRect:at];
	}];
	cache[key] = drawn;
	return drawn;
}

/*
 * (all135 owner: "they don't have the icons they should have") Files' own icons come from QuickLook's thumbnailer in icon
 * mode: asked once a file (by its path), the row redrawn when it answers; until then (or if it never does) the system's
 * document icon above.
 */
static NSMutableDictionary *ql_icons;          /* path -> UIImage */
static NSMutableSet *ql_asked;

static UIImage *
quicklook_icon(HakiosTrashItem *item)
{
	return ql_icons[item.url.path];
}

static void
ask_quicklook_icon(HakiosTrashItem *item, UITableView *table)
{
	static int said;
	NSString *path = item.url.path;
	Class gen = objc_getClass("QLThumbnailGenerator");

	if (ql_icons == nil) {
		ql_icons = [[NSMutableDictionary alloc] init];
		ql_asked = [[NSMutableSet alloc] init];
	}
	if (gen == Nil || [ql_asked containsObject:path]) {
		return;
	}
	[ql_asked addObject:path];
	QLThumbnailGenerationRequest *req = [[[QLThumbnailGenerationRequest alloc] initWithFileAtURL:item.url
	    size:CGSizeMake(44, 56) scale:[UIScreen mainScreen].scale
	    representationTypes:QLThumbnailGenerationRequestRepresentationTypeIcon] autorelease];
	req.iconMode = YES;
	[table retain];
	[[QLThumbnailGenerator sharedGenerator] generateBestRepresentationForRequest:req
	    completionHandler:^(QLThumbnailRepresentation *rep, NSError *error) {
		UIImage *img = rep.UIImage;
		dispatch_async(dispatch_get_main_queue(), ^{
			BOOL page = YES, mark = NO;
			if (img != nil) {
				look_at(img, &page, &mark);    /* (only an app's coloured mark is worth keeping) */
			}
			if (said++ < 12) {
				hakios_files_tsay("screen: QuickLook icon of %s: %s, mark %s", path.lastPathComponent.UTF8String,
				    img ? [NSString stringWithFormat:@"%.0fx%.0f", img.size.width, img.size.height].UTF8String :
				    [NSString stringWithFormat:@"none (%@ %ld)", error.domain, (long)error.code].UTF8String,
				    mark ? "yes" : "no (ours stays)");
			}
			if (mark) {
				/* (all138: the icon's page is transparent on this port) the page drawn under its mark */
				ql_icons[path] = paper_icon(img);
				[table reloadData];
			}
			[table release];
		});
	}];
}

static NSString *
kind_of(HakiosTrashItem *item)
{
	if (item.folder) {
		return @"Folder";
	}
	NSString *x = item.name.pathExtension.uppercaseString;
	return x.length > 0 ? [NSString stringWithFormat:@"%@ file", x] : @"Document";
}

/* the tab bar controller (Recents / Shared / Browse) under `vc', or nil */
static UITabBarController *
find_tabs(UIViewController *vc)
{
	if (vc == nil) {
		return nil;
	}
	if ([vc isKindOfClass:[UITabBarController class]]) {
		return (UITabBarController *)vc;
	}
	for (UIViewController *c in vc.childViewControllers) {
		UITabBarController *t = find_tabs(c);
		if (t != nil) {
			return t;
		}
	}
	return nil;
}

/* ---- the screen ------------------------------------------------------------------------------------------------- */

@implementation HakiosTrashController

- (void)dealloc
{
	[_items release];
	[_table release];
	[_count release];
	[_bar release];
	[_countLow release];
	[_countHigh release];
	[_allButton release];
	[super dealloc];
}

- (void)viewDidLoad
{
	[super viewDidLoad];
	self.view.backgroundColor = [UIColor systemBackgroundColor];

	UITableView *t = [[[UITableView alloc] initWithFrame:self.view.bounds style:UITableViewStylePlain] autorelease];
	t.dataSource = self;
	t.delegate = self;
	/*
	 * (12-11 owner pics\iphone.png / iphone1.png: Apple's rows are ~64 points, ours were 72; the swipe buttons are the
	 * row's height less ~4 each side, so ours stood 62 points tall against Apple's 55)
	 */
	t.rowHeight = 64;
	t.backgroundColor = [UIColor systemBackgroundColor];
	/* (1.png: the line starts under the name and stops 16 points short of the right edge) */
	t.separatorInset = UIEdgeInsetsMake(0, 76, 0, 16);
	t.allowsMultipleSelectionDuringEditing = YES;
	t.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
	t.tableFooterView = [[[UIView alloc] init] autorelease];
	/* (all135: "9 items" over the last row) room below the list for the count and the floating tab bar */
	t.contentInset = UIEdgeInsetsMake(0, 0, 150, 0);
	t.verticalScrollIndicatorInsets = UIEdgeInsetsMake(0, 0, 150, 0);
	[self.view addSubview:t];
	self.table = t;

	/* the note above the list, as Apple's */
	UILabel *note = [[[UILabel alloc] init] autorelease];
	/* (12-11 owner pics\iphone1.png: the line breaks after the second "deleted"; ours broke after "permanently") */
	note.text = @"Recently deleted items may be permanently deleted\nby your storage provider.";
	note.numberOfLines = 0;
	note.textAlignment = NSTextAlignmentCenter;
	note.textColor = [UIColor secondaryLabelColor];
	note.font = [UIFont systemFontOfSize:17];
	UIView *header = [[[UIView alloc] initWithFrame:CGRectMake(0, 0, self.view.bounds.size.width, 96)] autorelease];
	/* (12-11: 12 points each side, so "... permanently deleted" fits on its line: ~376 points at 17 on Apple's) */
	note.frame = CGRectMake(12, 14, header.bounds.size.width - 24, header.bounds.size.height - 28);
	note.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
	[header addSubview:note];
	t.tableHeaderView = header;

	/* "N items", bold, at the bottom */
	UILabel *count = [[[UILabel alloc] init] autorelease];
	count.font = [UIFont systemFontOfSize:17 weight:UIFontWeightSemibold];
	count.textAlignment = NSTextAlignmentCenter;
	count.translatesAutoresizingMaskIntoConstraints = NO;
	[self.view addSubview:count];
	self.count = count;

	/* the selection's bar (Select in Apple's "..." menu) */
	UIToolbar *bar = [[[UIToolbar alloc] init] autorelease];
	bar.translatesAutoresizingMaskIntoConstraints = NO;
	bar.hidden = YES;
	[self.view addSubview:bar];
	self.bar = bar;

	/* (5.png: selecting, "N items" stays, just above the Recover All / Delete All buttons) */
	self.countLow = [count.bottomAnchor constraintEqualToAnchor:self.view.safeAreaLayoutGuide.bottomAnchor constant:-8];
	self.countHigh = [count.bottomAnchor constraintEqualToAnchor:bar.topAnchor constant:-14];
	[NSLayoutConstraint activateConstraints:@[
		[count.centerXAnchor constraintEqualToAnchor:self.view.centerXAnchor],
		self.countLow,
		[bar.leadingAnchor constraintEqualToAnchor:self.view.leadingAnchor],
		[bar.trailingAnchor constraintEqualToAnchor:self.view.trailingAnchor],
		[bar.bottomAnchor constraintEqualToAnchor:self.view.safeAreaLayoutGuide.bottomAnchor],
	]];
	[self reload];
}

- (void)viewWillAppear:(BOOL)animated
{
	[super viewWillAppear:animated];
	[self reload];
}

- (void)reload
{
	NSFileManager *fm = [NSFileManager defaultManager];
	NSError *error = nil;
	NSArray *urls = [fm contentsOfDirectoryAtURL:hakios_files_trash_url() includingPropertiesForKeys:nil
	    options:NSDirectoryEnumerationSkipsHiddenFiles error:&error];
	NSMutableArray *items = [NSMutableArray array];

	for (NSURL *u in urls) {
		struct stat st = { 0 };
		HakiosTrashItem *item = [[[HakiosTrashItem alloc] init] autorelease];

		item.name = u.lastPathComponent;
		item.url = u;
		if (lstat(u.fileSystemRepresentation, &st) == 0) {
			item.folder = S_ISDIR(st.st_mode);
			item.size = st.st_size;
		}
		/* (all134: every item said the boot's time -- ctime is no good) APFS's "date added" to the trash folder */
		/* (all135: "01/01/2001" -- no date added recorded, the reference date came back) else the file's own date */
		NSDate *added = nil, *modified = nil;
		if ([u getResourceValue:&added forKey:NSURLAddedToDirectoryDateKey error:NULL] && added != nil &&
		    added.timeIntervalSinceReferenceDate > 86400 * 365) {
			item.deleted = added;
		} else if ([u getResourceValue:&modified forKey:NSURLContentModificationDateKey error:NULL] && modified != nil) {
			item.deleted = modified;
		} else if (st.st_mtimespec.tv_sec != 0) {
			item.deleted = [NSDate dateWithTimeIntervalSince1970:st.st_mtimespec.tv_sec];
		}
		[items addObject:item];
	}
	/* (Apple's default: Name, ascending) */
	[items sortUsingComparator:^NSComparisonResult(HakiosTrashItem *a, HakiosTrashItem *b) {
		return [a.name localizedStandardCompare:b.name];
	}];
	self.items = items;
	[self.table reloadData];
	self.count.text = items.count == 1 ? @"1 item" : [NSString stringWithFormat:@"%lu items", (unsigned long)items.count];
	[self updateBar];
	if (urls == nil) {
		hakios_files_tsay("screen: the trash cannot be read: %s %ld", error.domain.UTF8String ?: "?", (long)error.code);
	}
}

/* ---- the list --------------------------------------------------------------------------------------------------- */

- (NSInteger)tableView:(UITableView *)tableView numberOfRowsInSection:(NSInteger)section
{
	return (NSInteger)self.items.count;
}

- (UITableViewCell *)tableView:(UITableView *)tableView cellForRowAtIndexPath:(NSIndexPath *)indexPath
{
	UITableViewCell *cell = [tableView dequeueReusableCellWithIdentifier:@"t"];
	HakiosTrashItem *item = self.items[(NSUInteger)indexPath.row];

	if (cell == nil) {
		cell = [[[UITableViewCell alloc] initWithStyle:UITableViewCellStyleSubtitle reuseIdentifier:@"t"] autorelease];
		cell.textLabel.font = [UIFont systemFontOfSize:17];
		cell.detailTextLabel.font = [UIFont systemFontOfSize:15];
		cell.detailTextLabel.textColor = [UIColor secondaryLabelColor];
		cell.textLabel.lineBreakMode = NSLineBreakByTruncatingMiddle;
		cell.backgroundColor = [UIColor systemBackgroundColor];
	}
	cell.textLabel.text = item.name;
	cell.imageView.image = quicklook_icon(item) ?: document_icon(item);
	if (quicklook_icon(item) == nil) {
		ask_quicklook_icon(item, tableView);
	}
	NSString *when = item.deleted ? [NSDateFormatter localizedStringFromDate:item.deleted dateStyle:NSDateFormatterShortStyle
	    timeStyle:NSDateFormatterNoStyle] : @"";
	NSString *size = item.folder ? @"Folder" : [NSByteCountFormatter stringFromByteCount:item.size
	    countStyle:NSByteCountFormatterCountStyleFile];
	cell.detailTextLabel.text = [NSString stringWithFormat:@"%@ - %@", when, size];
	return cell;
}

- (void)tableView:(UITableView *)tableView didSelectRowAtIndexPath:(NSIndexPath *)indexPath
{
	if (!tableView.editing) {
		[tableView deselectRowAtIndexPath:indexPath animated:YES];
	}
	[self updateBar];
}

- (void)tableView:(UITableView *)tableView didDeselectRowAtIndexPath:(NSIndexPath *)indexPath
{
	[self updateBar];
}

/* ---- what can be done ------------------------------------------------------------------------------------------- */

- (BOOL)recover:(HakiosTrashItem *)item
{
	NSError *error = nil;
	NSURL *to = free_url(storage_url(), item.name);
	BOOL ok = [[NSFileManager defaultManager] moveItemAtURL:item.url toURL:to error:&error];

	hakios_files_tsay("screen: recover %s -> %s: %s", item.name.UTF8String, to.lastPathComponent.UTF8String,
	    ok ? "done" : [NSString stringWithFormat:@"%@ %ld", error.domain, (long)error.code].UTF8String);
	return ok;
}

- (BOOL)remove:(HakiosTrashItem *)item
{
	NSError *error = nil;
	BOOL ok = [[NSFileManager defaultManager] removeItemAtURL:item.url error:&error];

	hakios_files_tsay("screen: delete %s: %s", item.name.UTF8String,
	    ok ? "done" : [NSString stringWithFormat:@"%@ %ld", error.domain, (long)error.code].UTF8String);
	return ok;
}

- (void)recoverItems:(NSArray *)items
{
	for (HakiosTrashItem *item in items) {
		[self recover:item];
	}
	[self reload];
}

- (void)confirmDeleteOf:(NSArray *)items from:(id)source
{
	NSString *message = items.count == 1 ? @"This item will be deleted immediately. You can't undo this action." :
	    [NSString stringWithFormat:@"These %lu items will be deleted immediately. You can't undo this action.", (unsigned long)items.count];
	UIAlertController *a = [UIAlertController alertControllerWithTitle:nil message:message
	    preferredStyle:UIAlertControllerStyleActionSheet];
	NSString *button = items.count == 1 ? @"Delete" : [NSString stringWithFormat:@"Delete %lu Items", (unsigned long)items.count];

	[a addAction:[UIAlertAction actionWithTitle:button style:UIAlertActionStyleDestructive handler:^(UIAlertAction *x) {
		for (HakiosTrashItem *item in items) {
			[self remove:item];
		}
		[self reload];
	}]];
	[a addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel handler:nil]];
	if ([source isKindOfClass:[UIBarButtonItem class]]) {
		a.popoverPresentationController.barButtonItem = source;
	} else {
		UIView *v = [source isKindOfClass:[UIView class]] ? source : self.view;
		a.popoverPresentationController.sourceView = v;
		a.popoverPresentationController.sourceRect = v.bounds;
	}
	[self presentViewController:a animated:YES completion:nil];
}

- (void)copyItem:(HakiosTrashItem *)item
{
	NSItemProvider *p = [[[NSItemProvider alloc] initWithContentsOfURL:item.url] autorelease];

	if (p != nil) {
		[UIPasteboard generalPasteboard].itemProviders = @[p];
	}
	hakios_files_tsay("screen: copy %s: %s", item.name.UTF8String, p ? "on the pasteboard" : "no provider");
}

- (void)infoFor:(HakiosTrashItem *)item
{
	NSString *size = item.folder ? @"--" : [NSByteCountFormatter stringFromByteCount:item.size
	    countStyle:NSByteCountFormatterCountStyleFile];
	NSString *when = item.deleted ? [NSDateFormatter localizedStringFromDate:item.deleted dateStyle:NSDateFormatterLongStyle
	    timeStyle:NSDateFormatterShortStyle] : @"--";
	NSString *text = [NSString stringWithFormat:@"Kind: %@\nSize: %@\nDeleted: %@\nWhere: On My iPhone", kind_of(item), size, when];
	UIAlertController *a = [UIAlertController alertControllerWithTitle:item.name message:text
	    preferredStyle:UIAlertControllerStyleAlert];

	[a addAction:[UIAlertAction actionWithTitle:@"Done" style:UIAlertActionStyleCancel handler:nil]];
	[self presentViewController:a animated:YES completion:nil];
}

/* swipe left: Recover (grey) and Delete (red, with a trash icon) -- Delete rightmost, as Apple's */
- (UISwipeActionsConfiguration *)tableView:(UITableView *)tableView trailingSwipeActionsConfigurationForRowAtIndexPath:(NSIndexPath *)indexPath
{
	HakiosTrashItem *item = self.items[(NSUInteger)indexPath.row];
	UIContextualAction *del = [UIContextualAction contextualActionWithStyle:UIContextualActionStyleNormal title:@"Delete"
	    handler:^(UIContextualAction *action, UIView *view, void (^done)(BOOL)) {
		done(YES);
		[self confirmDeleteOf:@[item] from:[tableView cellForRowAtIndexPath:indexPath]];
	}];
	/* (12-11 owner pics\iphone.png: Apple's is the FILLED bin) */
	del.image = [UIImage systemImageNamed:@"trash.fill"];
	del.backgroundColor = [UIColor systemRedColor];
	UIContextualAction *rec = [UIContextualAction contextualActionWithStyle:UIContextualActionStyleNormal title:@"Recover"
	    handler:^(UIContextualAction *action, UIView *view, void (^done)(BOOL)) {
		done(YES);
		[self recoverItems:@[item]];
	}];
	rec.backgroundColor = [UIColor systemGray3Color];
	UISwipeActionsConfiguration *c = [UISwipeActionsConfiguration configurationWithActions:@[del, rec]];
	c.performsFirstActionWithFullSwipe = NO;
	return c;
}

- (UISwipeActionsConfiguration *)tableView:(UITableView *)tableView leadingSwipeActionsConfigurationForRowAtIndexPath:(NSIndexPath *)indexPath
{
	return [UISwipeActionsConfiguration configurationWithActions:@[]];
}

/* a long press: Copy (large, on top), Get Info, then Recover and Delete Now -- as Apple's */
- (UIContextMenuConfiguration *)tableView:(UITableView *)tableView contextMenuConfigurationForRowAtIndexPath:(NSIndexPath *)indexPath
    point:(CGPoint)point
{
	HakiosTrashItem *item = self.items[(NSUInteger)indexPath.row];

	return [UIContextMenuConfiguration configurationWithIdentifier:nil previewProvider:nil
	    actionProvider:^UIMenu *(NSArray *suggested) {
		UIAction *copy = [UIAction actionWithTitle:@"Copy" image:[UIImage systemImageNamed:@"doc.on.doc"] identifier:nil
		    handler:^(UIAction *a) { [self copyItem:item]; }];
		UIAction *info = [UIAction actionWithTitle:@"Get Info" image:[UIImage systemImageNamed:@"info.circle"] identifier:nil
		    handler:^(UIAction *a) { [self infoFor:item]; }];
		UIAction *rec = [UIAction actionWithTitle:@"Recover" image:[UIImage systemImageNamed:@"trash.slash"] identifier:nil
		    handler:^(UIAction *a) { [self recoverItems:@[item]]; }];
		UIAction *del = [UIAction actionWithTitle:@"Delete Now" image:[UIImage systemImageNamed:@"trash"] identifier:nil
		    handler:^(UIAction *a) { [self confirmDeleteOf:@[item] from:[tableView cellForRowAtIndexPath:indexPath]]; }];
		del.attributes = UIMenuElementAttributesDestructive;

		UIMenu *top = [UIMenu menuWithTitle:@"" image:nil identifier:nil options:UIMenuOptionsDisplayInline children:@[copy]];
		/* (iOS 16+: the large single element above the rest, as Apple's Copy) */
		if ([top respondsToSelector:@selector(setPreferredElementSize:)]) {
			((void (*)(id, SEL, NSInteger))objc_msgSend)(top, @selector(setPreferredElementSize:), 1);
		}
		UIMenu *mid = [UIMenu menuWithTitle:@"" image:nil identifier:nil options:UIMenuOptionsDisplayInline children:@[info]];
		UIMenu *end = [UIMenu menuWithTitle:@"" image:nil identifier:nil options:UIMenuOptionsDisplayInline children:@[rec, del]];
		return [UIMenu menuWithTitle:@"" children:@[top, mid, end]];
	}];
}

/* ---- selecting (Apple's "..." > Select) ------------------------------------------------------------------------- */

- (NSArray *)selectedItems
{
	NSMutableArray *out = [NSMutableArray array];

	for (NSIndexPath *p in self.table.indexPathsForSelectedRows) {
		if ((NSUInteger)p.row < self.items.count) {
			[out addObject:self.items[(NSUInteger)p.row]];
		}
	}
	return out;
}

- (void)setSelecting:(BOOL)on
{
	[self.table setEditing:on animated:YES];
	self.bar.hidden = !on;
	/* (5.png) the bottom buttons take the tab bar's place; "N items" moves up above them */
	if (on) {
		self.countLow.active = NO;
		self.countHigh.active = YES;
	} else {
		self.countHigh.active = NO;
		self.countLow.active = YES;
	}
	UITabBarController *tabs = self.tabBarController;
	if (tabs == nil) {
		tabs = find_tabs(self.view.window.rootViewController);
	}
	if ([tabs respondsToSelector:@selector(setTabBarHidden:animated:)]) {
		((void (*)(id, SEL, BOOL, BOOL))objc_msgSend)(tabs, @selector(setTabBarHidden:animated:), on, YES);
	} else {
		tabs.tabBar.hidden = on;
	}
	[self updateBar];
	hakios_files_tsay("screen: selecting %s (tab bar %s)", on ? "on" : "off", tabs ? "found" : "NOT found");
}

/* Select All / Deselect All (top left while selecting) */
- (void)toggleAll:(id)sender
{
	BOOL all = self.items.count > 0 && self.table.indexPathsForSelectedRows.count == self.items.count;

	for (NSUInteger i = 0; i < self.items.count; i++) {
		NSIndexPath *p = [NSIndexPath indexPathForRow:(NSInteger)i inSection:0];
		if (all) {
			[self.table deselectRowAtIndexPath:p animated:NO];
		} else {
			[self.table selectRowAtIndexPath:p animated:NO scrollPosition:UITableViewScrollPositionNone];
		}
	}
	[self updateBar];
}

- (void)updateBar
{
	if (self.bar == nil || self.bar.hidden) {
		return;
	}
	NSArray *sel = [self selectedItems];
	BOOL none = sel.count == 0, all = self.items.count > 0 && sel.count == self.items.count;
	/* (5.png / 6.png: two separate capsules, centered, black text -- Delete too) */
	UIBarButtonItem *rec = [[[UIBarButtonItem alloc] initWithTitle:none ? @"Recover All" : @"Recover"
	    style:UIBarButtonItemStylePlain target:self action:@selector(barRecover:)] autorelease];
	UIBarButtonItem *del = [[[UIBarButtonItem alloc] initWithTitle:none ? @"Delete All" : @"Delete"
	    style:UIBarButtonItemStylePlain target:self action:@selector(barDelete:)] autorelease];
	UIBarButtonItem *gap = [[[UIBarButtonItem alloc] initWithBarButtonSystemItem:UIBarButtonSystemItemFlexibleSpace
	    target:nil action:nil] autorelease];
	/*
	 * (12-11 owner pics\iphone1.png: Apple's two capsules are ~11 points apart, ours were 24 -- the bar puts its own
	 * spacing between two glass groups on top of this space: 0 only keeps them two capsules)
	 */
	UIBarButtonItem *apart = [UIBarButtonItem fixedSpaceItemOfWidth:0];

	rec.tintColor = del.tintColor = [UIColor labelColor];
	rec.enabled = del.enabled = self.items.count > 0;
	self.bar.items = @[gap, rec, apart, del, gap];

	/* (12-11) where the two capsules land: "screen: bar capsules x=..w.. x=..w.." (Apple's: ~11 points apart) */
	UIToolbar *bar = self.bar;
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 700 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
		NSMutableString *s = [NSMutableString string];
		NSMutableArray *todo = [NSMutableArray arrayWithObject:bar];
		while (todo.count > 0 && s.length < 600) {
			UIView *v = todo.lastObject;
			[todo removeLastObject];
			[todo addObjectsFromArray:v.subviews];
			if (v != bar && !v.hidden && [NSStringFromClass([v class]) rangeOfString:@"Button"].location != NSNotFound) {
				CGRect r = [v convertRect:v.bounds toView:bar];
				[s appendFormat:@" %s x=%.1f w=%.1f h=%.1f;", class_getName([v class]), r.origin.x, r.size.width,
				    r.size.height];
			}
		}
		hakios_files_tsay("screen: bar capsules:%s", s.UTF8String);
	});

	/* the top: "Select Items" with none, else "N Items"; Select All, or Deselect All once all are */
	UINavigationItem *nav = self.nav;
	if (nav != nil) {
		nav.title = none ? @"Select Items" :
		    (sel.count == 1 ? @"1 Item" : [NSString stringWithFormat:@"%lu Items", (unsigned long)sel.count]);
		self.allButton.title = all ? @"Deselect All" : @"Select All";
	}
}

- (void)barRecover:(id)sender
{
	NSArray *sel = [self selectedItems];
	[self recoverItems:sel.count ? sel : [[self.items copy] autorelease]];
}

- (void)barDelete:(id)sender
{
	NSArray *sel = [self selectedItems];
	NSArray *which = sel.count ? sel : [[self.items copy] autorelease];

	if (which.count > 0) {
		[self confirmDeleteOf:which from:sender];
	}
}

@end

/* ---- attaching it to Apple's Recently Deleted screen ------------------------------------------------------------ */

static const void *overlay_key = &overlay_key;
static __weak UIViewController *current;      /* (the Recently Deleted screen ours was last put on) */
static __weak HakiosTrashController *shown;   /* (ours in the Content Unavailable layer: the one on screen) */

static BOOL
is_recently_deleted(UIViewController *vc)
{
	return strcmp(class_getName([vc class]), "DocumentManagerExecutables.DOCItemCollectionViewController") == 0 &&
	    [vc.title isEqualToString:@"Recently Deleted"];
}

/* the Recently Deleted screen this view controller is in, or nil */
static UIViewController *
recently_deleted_above(UIViewController *vc)
{
	for (UIViewController *p = vc; p != nil; p = p.parentViewController) {
		if (is_recently_deleted(p)) {
			return p;
		}
	}
	return nil;
}

/* Apple's Select / Done on its Recently Deleted screen: ours selects too */
static void (*orig_set_editing)(id, SEL, BOOL, BOOL);
static void
my_set_editing(id self, SEL _cmd, BOOL editing, BOOL animated)
{
	orig_set_editing(self, _cmd, editing, animated);
	if (is_recently_deleted(self)) {
		HakiosTrashController *ours = shown;
		if (ours == nil) {
			ours = objc_getAssociatedObject(self, overlay_key);
		}
		[ours setSelecting:editing];
	}
}

static void
hook_editing(void)
{
	static BOOL done;
	Class c = objc_getClass("DocumentManagerExecutables.DOCItemCollectionViewController");
	SEL sel = @selector(setEditing:animated:);
	Method m = c ? class_getInstanceMethod(c, sel) : NULL;

	if (done || m == NULL) {
		return;
	}
	done = YES;
	orig_set_editing = (void (*)(id, SEL, BOOL, BOOL))method_getImplementation(m);
	/* (its own method if it has one; else one of its own over UIViewController's, which stays as it is) */
	if (!class_addMethod(c, sel, (IMP)my_set_editing, method_getTypeEncoding(m))) {
		method_setImplementation(m, (IMP)my_set_editing);
	}
	hakios_files_tsay("screen: Select in Apple's menu reaches our list");
}

/*
 * (all135 owner: "I can't use Select from the menu") Apple's Select is Swift (setEditMode:...), and its own list is
 * empty anyway: so in the "..." menu of Recently Deleted the Select action is replaced by ours, which sets our list
 * selecting and puts a Done button in the "..." button's place until Done.
 */
static const void *took_key = &took_key;
static const void *saved_key = &saved_key;

static HakiosTrashController *
ours_now(UIViewController *rd)
{
	HakiosTrashController *o = shown;
	return o != nil ? o : objc_getAssociatedObject(rd, overlay_key);
}

static void select_done(UINavigationItem *nav);

/* (5.png: a blue round checkmark in the "..." button's place) */
static UIBarButtonItem *
done_button(UINavigationItem *nav)
{
	UIBarButtonItem *b = [[[UIBarButtonItem alloc] initWithBarButtonSystemItem:UIBarButtonSystemItemDone target:nil action:nil]
	    autorelease];
	b.primaryAction = [UIAction actionWithTitle:@"Done" image:[UIImage systemImageNamed:@"checkmark"] identifier:nil
	    handler:^(UIAction *a) { select_done(nav); }];
	b.style = UIBarButtonItemStyleDone;    /* (= iOS 26's "prominent": the filled, tinted capsule) */
	b.tintColor = [UIColor systemBlueColor];
	return b;
}

/*
 * (all139: Done never showed, the "..." stayed -- the bar on screen shows the container's item, not Recently Deleted's)
 * The item the navigation bar shows: its top item.
 */
static UINavigationItem *
visible_item(UIViewController *rd)
{
	UINavigationItem *top = rd.navigationController.navigationBar.topItem;
	return top != nil ? top : rd.navigationItem;
}

static id
or_null(id x)
{
	return x != nil ? x : [NSNull null];
}

static id
un_null(id x)
{
	return x == [NSNull null] ? nil : x;
}

static void
select_start(UIViewController *rd, UINavigationItem *ignored)
{
	HakiosTrashController *o = ours_now(rd);
	UINavigationItem *nav = visible_item(rd);

	if (objc_getAssociatedObject(nav, took_key) != nil) {
		return;
	}
	hakios_files_tsay("screen: Select: the bar shows '%s' (%lu leading groups, %lu trailing, %s)", nav.title.UTF8String ?: "",
	    (unsigned long)nav.leadingItemGroups.count, (unsigned long)nav.trailingItemGroups.count,
	    nav == rd.navigationItem ? "Recently Deleted's own" : "another's");
	/* what goes back at Done */
	objc_setAssociatedObject(nav, saved_key, @{
		@"lead": or_null(nav.leadingItemGroups), @"trail": or_null(nav.trailingItemGroups),
		@"title": or_null(nav.title), @"titleView": or_null(nav.titleView), @"hidesBack": @(nav.hidesBackButton),
		@"overflow": or_null(nav.additionalOverflowItems),
	}, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
	/*
	 * (all140 owner: "the checkmark is meant to replace the ... button, not go beside it") Files' "..." is not a bar
	 * button: it is the bar's own overflow button, there while the item has overflow items -- none while selecting.
	 */
	hakios_files_tsay("screen: Select: overflow items %s", nav.additionalOverflowItems != nil ? "there (hidden)" : "none");
	nav.additionalOverflowItems = nil;
	objc_setAssociatedObject(nav, took_key, o, OBJC_ASSOCIATION_RETAIN_NONATOMIC);

	/* (5.png) Select All in the back / forward capsule's place, the checkmark in the "..."'s, "Select Items" between */
	UIBarButtonItem *all = [[[UIBarButtonItem alloc] initWithTitle:@"Select All" style:UIBarButtonItemStylePlain
	    target:o action:@selector(toggleAll:)] autorelease];
	all.tintColor = [UIColor labelColor];
	nav.hidesBackButton = YES;
	nav.leadingItemGroups = @[];
	nav.trailingItemGroups = @[];
	nav.leftBarButtonItems = @[all];
	nav.rightBarButtonItems = @[done_button(nav)];
	nav.titleView = nil;
	o.nav = nav;
	o.allButton = all;
	[o setSelecting:YES];
}

static void
select_done(UINavigationItem *nav)
{
	HakiosTrashController *o = objc_getAssociatedObject(nav, took_key);
	NSDictionary *saved = objc_getAssociatedObject(nav, saved_key);

	o.nav = nil;
	o.allButton = nil;
	[o setSelecting:NO];
	if (saved != nil) {
		nav.leftBarButtonItems = nil;
		nav.rightBarButtonItems = nil;
		nav.leadingItemGroups = un_null(saved[@"lead"]) ?: @[];
		nav.trailingItemGroups = un_null(saved[@"trail"]) ?: @[];
		nav.title = un_null(saved[@"title"]);
		nav.titleView = un_null(saved[@"titleView"]);
		nav.hidesBackButton = [saved[@"hidesBack"] boolValue];
		nav.additionalOverflowItems = un_null(saved[@"overflow"]);
	}
	objc_setAssociatedObject(nav, took_key, nil, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
	objc_setAssociatedObject(nav, saved_key, nil, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
}

/* the menu with each "Select" action replaced by ours (YES in *found if one was) */
static UIMenu *
menu_with_our_select(UIMenu *menu, UIViewController *rd, UINavigationItem *nav, BOOL *found, int depth)
{
	NSMutableArray *kids = [NSMutableArray array];

	for (UIMenuElement *e in menu.children) {
		if ([e isKindOfClass:[UIMenu class]]) {
			[kids addObject:menu_with_our_select((UIMenu *)e, rd, nav, found, depth + 1)];
		} else if ([e isKindOfClass:[UIAction class]] && [((UIAction *)e).title isEqualToString:@"Select"]) {
			UIAction *mine = [UIAction actionWithTitle:@"Select" image:((UIAction *)e).image identifier:nil
			    handler:^(UIAction *a) { select_start(rd, nav); }];
			[kids addObject:mine];
			*found = YES;
		} else {
			[kids addObject:e];
		}
	}
	return [menu menuByReplacingChildren:kids];
}

static void
take_over_select(UIViewController *rd)
{
	static int said;

	for (UIViewController *vc = rd; vc != nil; vc = vc.parentViewController) {
		UINavigationItem *nav = vc.navigationItem;
		NSMutableArray *items = [NSMutableArray array];

		if (nav.rightBarButtonItems.count > 0) {
			[items addObjectsFromArray:nav.rightBarButtonItems];
		}
		if ([nav respondsToSelector:@selector(trailingItemGroups)]) {
			for (UIBarButtonItemGroup *g in [nav performSelector:@selector(trailingItemGroups)]) {
				[items addObjectsFromArray:g.barButtonItems];
			}
		}
		for (UIBarButtonItem *b in items) {
			if (b.menu == nil || objc_getAssociatedObject(b, took_key) != nil) {
				continue;
			}
			BOOL found = NO;
			UIMenu *m = menu_with_our_select(b.menu, rd, nav, &found, 0);
			if (said++ < 6) {
				hakios_files_tsay("screen: a menu on %s's bar (%lu entries): Select %s", class_getName([vc class]),
				    (unsigned long)b.menu.children.count, found ? "taken over" : "not in it");
			}
			if (found) {
				b.menu = m;
				objc_setAssociatedObject(b, took_key, @YES, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
			}
		}
	}
}

/*
 * (all136: Select still greyed, and no "..." menu found on any navigation item -- Apple builds it elsewhere, disabled for
 * its own empty list) Wherever Files builds a "Select" action or a menu holding one, while our Recently Deleted is on
 * screen it gets ours instead: enabled, setting our list selecting.
 */
static BOOL
ours_on_screen(void)
{
	UIViewController *c = current;
	return c != nil && c.view.window != nil;
}

static UIAction *
our_select(UIImage *image)
{
	UIAction *a = [UIAction actionWithTitle:@"Select" image:image ?: [UIImage systemImageNamed:@"checkmark.circle"] identifier:nil
	    handler:^(UIAction *x) {
		UIViewController *c = current;
		if (c != nil) {
			select_start(c, c.navigationItem);
		}
	}];
	objc_setAssociatedObject(a, took_key, @YES, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
	return a;
}

static id (*orig_action_full)(id, SEL, NSString *, UIImage *, NSString *, NSString *, NSUInteger, NSInteger, id);
static id
my_action_full(id cls, SEL sel, NSString *title, UIImage *image, NSString *ident, NSString *disc, NSUInteger attrs, NSInteger state,
    id handler)
{
	if ([title isEqualToString:@"Select"] && ours_on_screen()) {
		hakios_files_tsay("screen: Apple's Select made: ours instead (it was %s)", (attrs & UIMenuElementAttributesDisabled) ? "disabled" : "enabled");
		return our_select(image);
	}
	return orig_action_full(cls, sel, title, image, ident, disc, attrs, state, handler);
}

static id (*orig_action_short)(id, SEL, NSString *, UIImage *, NSString *, id);
static id
my_action_short(id cls, SEL sel, NSString *title, UIImage *image, NSString *ident, id handler)
{
	if ([title isEqualToString:@"Select"] && ours_on_screen()) {
		hakios_files_tsay("screen: Apple's Select made (short): ours instead");
		return our_select(image);
	}
	return orig_action_short(cls, sel, title, image, ident, handler);
}

/* (it may be made disabled afterwards: ours stays enabled) */
static void (*orig_set_attributes)(id, SEL, NSUInteger);
static void
my_set_attributes(id self, SEL sel, NSUInteger attrs)
{
	if (objc_getAssociatedObject(self, took_key) != nil) {
		attrs &= ~(NSUInteger)UIMenuElementAttributesDisabled;
	}
	orig_set_attributes(self, sel, attrs);
}

/* a menu made with a "Select" among its children, on our screen: ours in its place */
static id (*orig_menu_full)(id, SEL, NSString *, UIImage *, NSString *, NSUInteger, NSArray *);
static id
my_menu_full(id cls, SEL sel, NSString *title, UIImage *image, NSString *ident, NSUInteger options, NSArray *children)
{
	if (ours_on_screen()) {
		NSMutableArray *kids = nil;
		for (NSUInteger i = 0; i < children.count; i++) {
			id e = children[i];
			if ([e isKindOfClass:[UIAction class]] && [((UIAction *)e).title isEqualToString:@"Select"] &&
			    objc_getAssociatedObject(e, took_key) == nil) {
				if (kids == nil) {
					kids = [[children mutableCopy] autorelease];
				}
				kids[i] = our_select(((UIAction *)e).image);
				hakios_files_tsay("screen: a menu with Apple's Select: ours instead");
			}
		}
		if (kids != nil) {
			children = kids;
		}
	}
	return orig_menu_full(cls, sel, title, image, ident, options, children);
}

/*
 * (all137: none of the makers saw it -- Files builds its "..." menu once, early, and only marks Select disabled later)
 * At the other end: asked for its attributes while ours is on screen, Apple's Select says enabled; performed, it is ours.
 */
static BOOL
is_apple_select(id action)
{
	return ours_on_screen() && objc_getAssociatedObject(action, took_key) == nil &&
	    [((UIAction *)action).title isEqualToString:@"Select"];
}

static NSUInteger (*orig_attributes)(id, SEL);
static NSUInteger
my_attributes(id self, SEL sel)
{
	NSUInteger a = orig_attributes(self, sel);
	return is_apple_select(self) ? (a & ~(NSUInteger)UIMenuElementAttributesDisabled) : a;
}

static void (*orig_perform)(id, SEL, id, id);
static void
my_perform(id self, SEL sel, id sender, id target)
{
	if (is_apple_select(self)) {
		UIViewController *c = current;
		hakios_files_tsay("screen: Apple's Select tapped: ours");
		if (c != nil) {
			select_start(c, c.navigationItem);
		}
		return;
	}
	orig_perform(self, sel, sender, target);
}

static void
hook_select_makers(void)
{
	static BOOL done;
	Class meta_action = object_getClass([UIAction class]), meta_menu = object_getClass([UIMenu class]);
	Method m;

	if (done) {
		return;
	}
	done = YES;
	if ((m = class_getInstanceMethod([UIAction class], @selector(attributes))) != NULL) {
		orig_attributes = (void *)method_getImplementation(m);
		if (!class_addMethod([UIAction class], @selector(attributes), (IMP)my_attributes, method_getTypeEncoding(m))) {
			method_setImplementation(m, (IMP)my_attributes);
		}
	}
	if ((m = class_getInstanceMethod([UIAction class], @selector(performWithSender:target:))) != NULL) {
		orig_perform = (void *)method_getImplementation(m);
		if (!class_addMethod([UIAction class], @selector(performWithSender:target:), (IMP)my_perform, method_getTypeEncoding(m))) {
			method_setImplementation(m, (IMP)my_perform);
		}
	}
	hakios_files_tsay("screen: Select's attributes %s, its perform %s", orig_attributes ? "hooked" : "NOT found",
	    orig_perform ? "hooked" : "NOT found");
	if ((m = class_getInstanceMethod(meta_action,
	    @selector(actionWithTitle:image:identifier:discoverabilityTitle:attributes:state:handler:))) != NULL) {
		orig_action_full = (void *)method_setImplementation(m, (IMP)my_action_full);
	}
	if ((m = class_getInstanceMethod(meta_action, @selector(actionWithTitle:image:identifier:handler:))) != NULL) {
		orig_action_short = (void *)method_setImplementation(m, (IMP)my_action_short);
	}
	if ((m = class_getInstanceMethod([UIAction class], @selector(setAttributes:))) != NULL) {
		orig_set_attributes = (void *)method_setImplementation(m, (IMP)my_set_attributes);
	}
	if ((m = class_getInstanceMethod(meta_menu, @selector(menuWithTitle:image:identifier:options:children:))) != NULL) {
		orig_menu_full = (void *)method_setImplementation(m, (IMP)my_menu_full);
	}
	hakios_files_tsay("screen: Select makers hooked (action %s/%s, menu %s)", orig_action_full ? "yes" : "no",
	    orig_action_short ? "yes" : "no", orig_menu_full ? "yes" : "no");
}

/*
 * (all136 owner: "Recently Deleted kept open, the app reopened: Content Unavailable until I go back") Back in front, Apple
 * puts a new message layer up without a viewDidAppear: each time Files becomes active, every "Content Unavailable" in the
 * window with our Recently Deleted on screen gets ours in it.
 */
static void embed_for_a_while(UIViewController *error_vc, int left);

static void
find_errors(UIViewController *vc, NSMutableArray *out)
{
	if (vc == nil) {
		return;
	}
	if (strcmp(class_getName([vc class]), "DocumentManagerExecutables.DOCErrorViewController") == 0) {
		[out addObject:vc];
	}
	for (UIViewController *c in vc.childViewControllers) {
		find_errors(c, out);
	}
	find_errors(vc.presentedViewController, out);
}

static void
rescan(const char *why)
{
	UIViewController *c = current;
	NSMutableArray *errors = [NSMutableArray array];

	if (c == nil || c.view.window == nil) {
		hakios_files_tsay("screen: %s: Recently Deleted not on screen", why);
		return;
	}
	find_errors(c.view.window.rootViewController, errors);
	hakios_files_tsay("screen: %s: Recently Deleted on screen, %lu Content Unavailable layer(s)", why, (unsigned long)errors.count);
	for (UIViewController *e in errors) {
		if (e.view.window != nil) {
			embed_for_a_while(e, 6);
		}
	}
}

static void
watch_foreground(void)
{
	static BOOL done;

	if (done) {
		return;
	}
	done = YES;
	for (NSNotificationName n in @[UIApplicationDidBecomeActiveNotification, UISceneDidActivateNotification,
	    UIApplicationWillEnterForegroundNotification]) {
		[[NSNotificationCenter defaultCenter] addObserverForName:n object:nil queue:[NSOperationQueue mainQueue]
		    usingBlock:^(NSNotification *note) {
			rescan("back in front");
			dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC / 2), dispatch_get_main_queue(), ^{
				rescan("back in front, 0.5 s");
			});
		}];
	}
}

static void
attach(UIViewController *apple)
{
	HakiosTrashController *ours = objc_getAssociatedObject(apple, overlay_key);

	current = apple;
	hook_editing();
	hook_select_makers();
	watch_foreground();
	if (ours == nil) {
		ours = [[[HakiosTrashController alloc] init] autorelease];
		objc_setAssociatedObject(apple, overlay_key, ours, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
		[apple addChildViewController:ours];
		ours.view.frame = apple.view.bounds;
		ours.view.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
		[apple.view addSubview:ours.view];
		[ours didMoveToParentViewController:apple];
		hakios_files_tsay("screen: Recently Deleted = our list (%lu items)", (unsigned long)ours.items.count);
	} else {
		[ours reload];
	}
	[apple.view bringSubviewToFront:ours.view];
	take_over_select(apple);
	/*
	 * (all137 owner: reopened, "Content Unavailable" -- Files restarted, and its message layer came up BEFORE this screen,
	 * so it was taken for another screen's) any message layer already up: ours in it, now and a moment later
	 */
	rescan("attached");
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC * 3 / 10), dispatch_get_main_queue(), ^{
		rescan("attached, 0.3 s");
	});
}

/* ours inside Apple's "Content Unavailable" layer: its own views hidden, ours filling it */
static void
embed(UIViewController *error_vc)
{
	HakiosTrashController *ours = objc_getAssociatedObject(error_vc, overlay_key);

	if (ours == nil) {
		ours = [[[HakiosTrashController alloc] init] autorelease];
		objc_setAssociatedObject(error_vc, overlay_key, ours, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
		[error_vc addChildViewController:ours];
		ours.view.frame = error_vc.view.bounds;
		ours.view.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
		[error_vc.view addSubview:ours.view];
		[ours didMoveToParentViewController:error_vc];
		hakios_files_tsay("screen: our list put in the Content Unavailable layer (%lu items, layer %.0fx%.0f)",
		    (unsigned long)ours.items.count, error_vc.view.bounds.size.width, error_vc.view.bounds.size.height);
	}
	shown = ours;
	error_vc.view.hidden = NO;
	error_vc.view.userInteractionEnabled = YES;
	/*
	 * (all134: "Content Unavailable" still drawn OVER our list -- iOS 17+'s content-unavailable overlay, which UIKit adds
	 * above the view's subviews after they are set) the screen's configuration cleared, then its views hidden
	 */
	if ([error_vc respondsToSelector:@selector(setContentUnavailableConfiguration:)]) {
		[error_vc performSelector:@selector(setContentUnavailableConfiguration:) withObject:nil];
	}
	for (UIView *v in error_vc.view.subviews) {
		v.hidden = v != ours.view;
	}
	ours.view.frame = error_vc.view.bounds;
	[error_vc.view bringSubviewToFront:ours.view];
}

/* the same again every half second for 3 s: what UIKit adds a little later is hidden too */
static void
embed_for_a_while(UIViewController *error_vc, int left)
{
	embed(error_vc);
	/* (Apple may set its "..." menu a little after the screen appears: taken over again each round) */
	UIViewController *cur = current;
	if (cur != nil) {
		take_over_select(cur);
	}
	if (left <= 0) {
		return;
	}
	[error_vc retain];
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC / 2), dispatch_get_main_queue(), ^{
		if (error_vc.view.window != nil) {
			embed_for_a_while(error_vc, left - 1);
		}
		[error_vc release];
	});
}

/* called for every view controller that appears in Files (trash_view.m's viewDidAppear: hook) */
void hakios_files_screen_appeared(UIViewController *vc);
void
hakios_files_screen_appeared(UIViewController *vc)
{
	if (is_recently_deleted(vc)) {
		attach(vc);
		return;
	}
	/* Apple's "Content Unavailable" over our screen: ours goes into it */
	if (strcmp(class_getName([vc class]), "DocumentManagerExecutables.DOCErrorViewController") == 0) {
		UIViewController *rd = recently_deleted_above(vc.parentViewController);
		UIViewController *cur = current;

		/* (its parent chain, or else its views inside the screen ours is on) */
		if (rd == nil && cur != nil && cur.view.window != nil && [vc.view isDescendantOfView:cur.view]) {
			rd = cur;
		}
		/* (all132: the browser container shows it as a SIBLING layer over Recently Deleted: under the same container) */
		if (rd == nil && cur != nil && cur.view.window != nil && vc.view.window == cur.view.window) {
			for (UIViewController *a = cur.parentViewController; a != nil && rd == nil; a = a.parentViewController) {
				for (UIViewController *p = vc.parentViewController; p != nil; p = p.parentViewController) {
					if (p == a) {
						rd = cur;
						break;
					}
				}
			}
		}
		hakios_files_tsay("screen: Content Unavailable shown (%s)", rd ? "over Recently Deleted: ours in it" : "elsewhere: left");
		if (rd != nil) {
			embed_for_a_while(vc, 6);
		}
	}
}

/* every Recently Deleted screen under `vc' (children, presented ones) into `out' */
static void
find_recently_deleted(UIViewController *vc, NSMutableArray *out)
{
	if (vc == nil) {
		return;
	}
	if (is_recently_deleted(vc)) {
		[out addObject:vc];
	}
	for (UIViewController *c in vc.childViewControllers) {
		find_recently_deleted(c, out);
	}
	find_recently_deleted(vc.presentedViewController, out);
}

/*
 * (all140: Files reopened straight into Recently Deleted showed "Content Unavailable" -- it came up before the screens
 * were watched) Shortly after launch: a Recently Deleted already in a window gets ours (attach also puts ours into any
 * Content Unavailable layer up by then).
 */
void hakios_files_sweep(const char *why);
void
hakios_files_sweep(const char *why)
{
	NSMutableArray *found = [NSMutableArray array];

	for (UIScene *scene in [UIApplication sharedApplication].connectedScenes) {
		if (![scene isKindOfClass:[UIWindowScene class]]) {
			continue;
		}
		for (UIWindow *w in ((UIWindowScene *)scene).windows) {
			find_recently_deleted(w.rootViewController, found);
		}
	}
	hakios_files_tsay("screen: %s: %lu Recently Deleted screen(s) already up", why, (unsigned long)found.count);
	for (UIViewController *rd in found) {
		if (rd.view.window != nil) {
			attach(rd);
		}
	}
}
