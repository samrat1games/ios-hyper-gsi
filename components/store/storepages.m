/*
 * libhakios-storepages.dylib (2026-12-01): our pages INSIDE the real App Store app.
 *
 * On this port the App Store's frame loads (tab bar, titles, profile button) but every page stays white: Apple's catalog
 * needs a FairPlay-signed, account-backed session we cannot make. The owner wants an App Store that looks like the App
 * Store, so the frame stays Apple's and the pages are ours: each tab's navigation controller gets one of our view
 * controllers as its root, taking over Apple's root's title, large-title mode, bar buttons (the profile button) and search
 * controller; Apple's root is kept alive beside it. Checked every second (JetEngine may set its roots again later).
 *
 *   Today   cards (screenshot, FEATURED, the app's name, a lockup with GET)
 *   Games   lists of the catalog's games / everything else, App Store rows (icon, name, subtitle, GET capsule)
 *   Apps
 *   Arcade  Sources: the repo lists (AltStore / SideStore format), add and remove
 *   Search  the catalog, through the tab's search field
 *   An app's page is pushed on Apple's navigation: icon, name, GET, screenshots, description, information.
 *
 * GET: download the IPA (progress ring), then /hakios/bin/installerd installs it -- one line "INSTALL /path" on
 * /var/run/com.ioshyper.installerd.sock, answered with "progress N text" / "done BUNDLEID" / "error text" lines
 * (components/installer/installerd.m, which takes requests from SpringBoard and from this app) -- then OPEN.
 * The catalog is what the sources list; nothing is fetched from Apple. Log: "hakios: storepages: ..." on /dev/console.
 */
#import <UIKit/UIKit.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#define INSTALLER_SOCKET "/var/run/com.ioshyper.installerd.sock"
/* (all100) the storefront we browse: the owner's Apple account is Swiss, so the catalog, charts, search, lookups and the
 * In-App-Purchases web pages all use CH -- what you browse is then what your account can actually download. */
static NSString *const kStoreCountry = @"ch";
static NSString *const kSourcesKey = @"HakiosStoreSources";
static NSString *const kJobChanged = @"HakiosStoreJobChanged";
static NSString *const kCatalogChanged = @"HakiosStoreCatalogChanged";

static void
say(NSString *format, ...)
{
	static int fd = -2;

	if (fd == -2) {
		fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
	}
	va_list ap;
	va_start(ap, format);
	NSString *s = [[NSString alloc] initWithFormat:format arguments:ap];
	va_end(ap);
	NSString *line = [NSString stringWithFormat:@"hakios: storepages: %@\n", s];
	const char *c = line.UTF8String;
	if (fd >= 0 && c != NULL) {
		(void)write(fd, c, strlen(c));
	}
}

/* ================================================================== the catalog */

@interface SPApp : NSObject
@property (copy) NSString *name, *bundleID, *developer, *subtitle, *summary, *version, *category, *source;
@property (strong) NSURL *iconURL, *downloadURL;
@property (strong) NSArray<NSURL *> *screenshots;
@property (strong) UIColor *tint;
@property long long size;
@property long long trackId;        /* Apple's numeric app id (iTunes); 0 for a repo app. Apple apps have no downloadURL. */
@property double price;             /* 0 = free; the GET button reads "$X.XX" otherwise */
@property BOOL hasIAP;              /* "In-App Purchases" under the button (the public catalog does not say: unset for now) */
/* (all95) the app page's info strip: iTunes lookup averageUserRating / userRatingCount / trackContentRating /
 * languageCodesISO2A. The charts cache the raw lookup records, so cached charts have them too. */
@property double rating;
@property long long ratingCount;
@property (copy) NSString *ageRating;
@property (strong) NSArray<NSString *> *languages;
/* (12-04) the app page's device row under the screenshots ("iPhone, iPad", reference 9.PNG): the lookup's supportedDevices
 * ("iPhone15Pro-iPhone15Pro", "iPadAir2-iPadAir2", ...). Repo apps and records without the list: iPhone only. */
@property BOOL forIPad;
/* (12-04) the Information section like reference 11.png: Provider = sellerName, Category = a game's own genre ("Action",
 * genres[1] when the primary is Games, 6014), Compatibility from minimumOsVersion, Languages from languageCodesISO2A */
@property (copy) NSString *seller, *minimumOS;
@property (strong) NSArray<NSString *> *genres, *advisories;
@property long long primaryGenreId;
@property BOOL forIPhone;
@end
@implementation SPApp
@end

static NSString *
str(id v)
{
	return [v isKindOfClass:[NSString class]] ? v : ([v isKindOfClass:[NSNumber class]] ? [v description] : nil);
}

static NSURL *
url(id v)
{
	NSString *s = str(v);
	return s.length > 0 ? [NSURL URLWithString:s] : nil;
}

/*
 * (all96) Apple's lookup gives low-res screenshot thumbnails whose URL size token is a BOUNDING BOX, not the picture's
 * real size (Roblox "320x480bb.jpg" is really 221x480, Sudoku "392x696bb.png" really is 392x696). Upscaled they look
 * soft, and the box aspect made our tiles size wrong. mzstatic lets us ask for a bigger box with the SAME filename: the
 * server returns the source scaled to fit it, keeping the true aspect. So rewrite "/<W>x<H><suffix>.<ext>" at the end to
 * a generous box -> a crisp, true-aspect image whose decoded size we size the tile from.
 */
static NSURL *
hires_shot(id v)
{
	NSString *s = str(v);
	if (s.length == 0) {
		return nil;
	}
	static NSRegularExpression *re;
	static dispatch_once_t once;
	dispatch_once(&once, ^{
		re = [NSRegularExpression regularExpressionWithPattern:@"/[0-9]+x[0-9]+[a-z]*\\.(png|jpe?g|webp)$" options:0 error:nil];
	});
	NSRange r = NSMakeRange(0, s.length);
	NSTextCheckingResult *m = [re firstMatchInString:s options:0 range:r];
	if (m != nil) {
		NSString *ext = [s substringWithRange:[m rangeAtIndex:1]];
		/* ~900 px keeps a tall tile (up to ~310 pt wide, 546 tall, at ~2.7x) crisp, well under the full-res source */
		s = [s stringByReplacingCharactersInRange:m.range withString:[NSString stringWithFormat:@"/900x1950bb.%@", ext]];
	}
	return [NSURL URLWithString:s];
}

static UIColor *
hex_color(NSString *h)
{
	if (h.length == 0) {
		return nil;
	}
	h = [h stringByReplacingOccurrencesOfString:@"#" withString:@""];
	if (h.length != 6) {
		return nil;
	}
	unsigned v = 0;
	[[NSScanner scannerWithString:h] scanHexInt:&v];
	return [UIColor colorWithRed:((v >> 16) & 255) / 255.0 green:((v >> 8) & 255) / 255.0 blue:(v & 255) / 255.0 alpha:1];
}

@interface SPCatalog : NSObject
@property (strong) NSArray<SPApp *> *apps;
@property (strong) NSDictionary<NSString *, NSString *> *sourceNames;   /* url -> the repo's own name */
+ (instancetype)shared;
- (NSArray<NSString *> *)sources;
- (void)setSources:(NSArray<NSString *> *)sources;
- (void)refresh;
- (void)fetchApple;
- (NSArray<SPApp *> *)parseAppleResults:(NSArray *)results;   /* Apple iTunes Search/Lookup "results" -> SPApp[] */
/* Apple's real charts: "games-free", "games-paid", "apps-free", "apps-paid" (apps = the overall chart without games) */
- (NSArray<SPApp *> *)chart:(NSString *)key;
- (void)fetchChart:(NSString *)key force:(BOOL)force;
@end

@implementation SPCatalog {
	NSMutableDictionary<NSString *, NSArray<SPApp *> *> *_bySource;
	NSMutableDictionary<NSString *, NSArray<SPApp *> *> *_charts;
	NSMutableSet<NSString *> *_loading;
}

static NSString *
chart_url(NSString *key)
{
	NSString *cc = kStoreCountry;
	NSDictionary *u = @{
		@"games-free": [NSString stringWithFormat:@"https://itunes.apple.com/%@/rss/topfreeapplications/limit=100/genre=6014/json", cc],
		@"games-paid": [NSString stringWithFormat:@"https://itunes.apple.com/%@/rss/toppaidapplications/limit=100/genre=6014/json", cc],
		@"apps-free": [NSString stringWithFormat:@"https://itunes.apple.com/%@/rss/topfreeapplications/limit=200/json", cc],
		@"apps-paid": [NSString stringWithFormat:@"https://itunes.apple.com/%@/rss/toppaidapplications/limit=200/json", cc],
	};
	if ([key hasPrefix:@"genre-"]) {        /* a Browse category: "genre-7012" = Puzzle Games' chart */
		return [NSString stringWithFormat:@"https://itunes.apple.com/%@/rss/topfreeapplications/limit=100/genre=%@/json",
		    cc, [key substringFromIndex:6]];
	}
	return u[key];
}

- (NSArray<SPApp *> *)chart:(NSString *)key
{
	@synchronized (self) {
		return _charts[key] ?: @[];
	}
}

/* the chart's lookup records, ranked (and for apps-* without the games), as cached */
- (NSArray<SPApp *> *)chartFromRecords:(NSArray *)records key:(NSString *)key
{
	NSArray<SPApp *> *apps = [self parseAppleResults:records];
	if ([key hasPrefix:@"apps-"]) {
		NSMutableArray *keep = [NSMutableArray array];
		for (SPApp *a in apps) {
			if ([a.category rangeOfString:@"game" options:NSCaseInsensitiveSearch].location == NSNotFound) {
				[keep addObject:a];
			}
		}
		apps = keep;
	}
	return apps;
}

/*
 * One chart: the ranked ids from iTunes' RSS chart, then one lookup for their records (the order kept). Cached in
 * Caches/HakiosStore (an hour, unless FORCE: pull to refresh), so opening the store does not cost the cellular data.
 */
- (void)fetchChart:(NSString *)key force:(BOOL)force
{
	NSURL *cache = [self cacheFileFor:[@"chart:" stringByAppendingString:key]];
	NSDate *mod = [[[NSFileManager defaultManager] attributesOfItemAtPath:cache.path error:nil] fileModificationDate];
	@synchronized (self) {
		if (_charts[key] == nil && mod != nil) {
			NSArray *records = [NSJSONSerialization JSONObjectWithData:[NSData dataWithContentsOfURL:cache] ?: [NSData data] options:0 error:nil];
			if ([records isKindOfClass:[NSArray class]]) {
				_charts[key] = [self chartFromRecords:records key:key];
			}
		}
		if ((!force && mod != nil && -mod.timeIntervalSinceNow < 3600) || [_loading containsObject:key] || chart_url(key) == nil) {
			return;
		}
		[_loading addObject:key];
	}
	void (^finish)(NSString *) = ^(NSString *why) {
		@synchronized (self) {
			[self->_loading removeObject:key];
		}
		if (why != nil) {
			say(@"chart %@: %@", key, why);
		}
		dispatch_async(dispatch_get_main_queue(), ^{
			[[NSNotificationCenter defaultCenter] postNotificationName:kCatalogChanged object:nil];
		});
	};
	[[[NSURLSession sharedSession] dataTaskWithURL:[NSURL URLWithString:chart_url(key)] completionHandler:^(NSData *data, NSURLResponse *r, NSError *e) {
		id root = data != nil ? [NSJSONSerialization JSONObjectWithData:data options:0 error:nil] : nil;
		id entries = [root isKindOfClass:[NSDictionary class]] && [root[@"feed"] isKindOfClass:[NSDictionary class]] ? root[@"feed"][@"entry"] : nil;
		if ([entries isKindOfClass:[NSDictionary class]]) {
			entries = @[ entries ];
		}
		NSMutableArray<NSString *> *ids = [NSMutableArray array];
		for (NSDictionary *en in [entries isKindOfClass:[NSArray class]] ? entries : @[]) {
			id attrs = [en isKindOfClass:[NSDictionary class]] && [en[@"id"] isKindOfClass:[NSDictionary class]] ? en[@"id"][@"attributes"] : nil;
			NSString *i = [attrs isKindOfClass:[NSDictionary class]] ? str(attrs[@"im:id"]) : nil;
			if (i.length > 0) {
				[ids addObject:i];
			}
		}
		if (ids.count == 0) {
			finish([NSString stringWithFormat:@"no ids%@", e ? [@", " stringByAppendingString:e.localizedDescription] : @""]);
			return;
		}
		NSString *look = [NSString stringWithFormat:@"https://itunes.apple.com/lookup?id=%@&country=%@", [ids componentsJoinedByString:@","], kStoreCountry];
		[[[NSURLSession sharedSession] dataTaskWithURL:[NSURL URLWithString:look] completionHandler:^(NSData *d2, NSURLResponse *r2, NSError *e2) {
			id root2 = d2 != nil ? [NSJSONSerialization JSONObjectWithData:d2 options:0 error:nil] : nil;
			NSArray *results = [root2 isKindOfClass:[NSDictionary class]] ? root2[@"results"] : nil;
			if (![results isKindOfClass:[NSArray class]] || results.count == 0) {
				finish(@"lookup gave nothing");
				return;
			}
			NSMutableDictionary<NSString *, NSDictionary *> *byId = [NSMutableDictionary dictionary];
			for (NSDictionary *rec in results) {
				if ([rec isKindOfClass:[NSDictionary class]] && rec[@"trackId"] != nil) {
					byId[[rec[@"trackId"] description]] = rec;
				}
			}
			NSMutableArray *ordered = [NSMutableArray array];
			for (NSString *i in ids) {
				if (byId[i] != nil) {
					[ordered addObject:byId[i]];
				}
			}
			NSData *keep = [NSJSONSerialization dataWithJSONObject:ordered options:0 error:nil];
			[keep writeToURL:cache atomically:YES];
			NSArray<SPApp *> *apps = [self chartFromRecords:ordered key:key];
			@synchronized (self) {
				self->_charts[key] = apps;
			}
			say(@"chart %@: %lu apps", key, (unsigned long)apps.count);
			finish(nil);
		}] resume];
	}] resume];
}

+ (instancetype)shared
{
	static SPCatalog *c;
	static dispatch_once_t once;
	dispatch_once(&once, ^{
		c = [SPCatalog new];
		c->_bySource = [NSMutableDictionary dictionary];
		c->_charts = [NSMutableDictionary dictionary];
		c->_loading = [NSMutableSet set];
		c.apps = @[];
		c.sourceNames = @{};
		/* one-time: drop the old built-in AltStore/SideStore defaults a previous build saved, so only Apple's catalog shows */
		NSArray *oldDefault = @[ @"https://cdn.altstore.io/file/altstore/apps.json", @"https://community-apps.sidestore.io/sidecommunity.json" ];
		if ([[[NSUserDefaults standardUserDefaults] arrayForKey:kSourcesKey] isEqualToArray:oldDefault]) {
			[[NSUserDefaults standardUserDefaults] setObject:@[] forKey:kSourcesKey];
		}
		[c loadCached];
		for (NSString *k in @[ @"games-free", @"apps-free", @"games-paid", @"apps-paid" ]) {
			[c fetchChart:k force:NO];      /* (the cached one at once; the network only when it is over an hour old) */
		}
		[c refreshSources];
	});
	return c;
}

- (NSArray<NSString *> *)sources
{
	NSArray *s = [[NSUserDefaults standardUserDefaults] arrayForKey:kSourcesKey];
	if (s == nil) {
		s = @[];        /* the catalog is Apple's now; repo sources are opt-in through the Sources tab */
	}
	return s;
}

- (void)setSources:(NSArray<NSString *> *)sources
{
	[[NSUserDefaults standardUserDefaults] setObject:sources forKey:kSourcesKey];
	@synchronized (self) {
		for (NSString *k in _bySource.allKeys) {
			if (![sources containsObject:k]) {
				[_bySource removeObjectForKey:k];
			}
		}
	}
	[self publish];
	[self refresh];
}

- (NSURL *)cacheFileFor:(NSString *)source
{
	NSURL *dir = [[NSFileManager defaultManager] URLsForDirectory:NSCachesDirectory inDomains:NSUserDomainMask].firstObject;
	dir = [dir URLByAppendingPathComponent:@"HakiosStore" isDirectory:YES];
	[[NSFileManager defaultManager] createDirectoryAtURL:dir withIntermediateDirectories:YES attributes:nil error:nil];
	NSString *name = [NSString stringWithFormat:@"%lx.json", (unsigned long)source.hash];
	return [dir URLByAppendingPathComponent:name];
}

- (NSArray<SPApp *> *)parse:(NSData *)data source:(NSString *)source name:(NSString **)name
{
	id root = data != nil ? [NSJSONSerialization JSONObjectWithData:data options:0 error:nil] : nil;
	NSArray *apps = [root isKindOfClass:[NSDictionary class]] ? root[@"apps"] : ([root isKindOfClass:[NSArray class]] ? root : nil);
	NSMutableArray<SPApp *> *out = [NSMutableArray array];

	if (name != NULL && [root isKindOfClass:[NSDictionary class]]) {
		*name = str(root[@"name"]);
	}
	for (NSDictionary *d in apps) {
		if (![d isKindOfClass:[NSDictionary class]]) {
			continue;
		}
		SPApp *a = [SPApp new];
		a.name = str(d[@"name"]);
		a.bundleID = str(d[@"bundleIdentifier"]) ?: str(d[@"bundleID"]);
		a.developer = str(d[@"developerName"]) ?: str(d[@"developer"]) ?: @"";
		a.subtitle = str(d[@"subtitle"]) ?: @"";
		a.summary = str(d[@"localizedDescription"]) ?: str(d[@"description"]) ?: @"";
		a.category = str(d[@"category"]) ?: @"";
		a.iconURL = url(d[@"iconURL"]) ?: url(d[@"icon"]);
		a.tint = hex_color(str(d[@"tintColor"]));
		a.source = source;
		NSDictionary *v = [d[@"versions"] isKindOfClass:[NSArray class]] && [d[@"versions"] count] > 0 ? d[@"versions"][0] : nil;
		if (![v isKindOfClass:[NSDictionary class]]) {
			v = d;
		}
		a.version = str(v[@"version"]) ?: str(d[@"version"]) ?: @"";
		a.downloadURL = url(v[@"downloadURL"]) ?: url(d[@"downloadURL"]);
		a.size = [v[@"size"] respondsToSelector:@selector(longLongValue)] ? [v[@"size"] longLongValue] :
		    ([d[@"size"] respondsToSelector:@selector(longLongValue)] ? [d[@"size"] longLongValue] : 0);
		NSMutableArray<NSURL *> *shots = [NSMutableArray array];
		id ss = d[@"screenshots"];
		if ([ss isKindOfClass:[NSDictionary class]]) {
			ss = ss[@"iphone"] ?: [ss allValues].firstObject;
		}
		if (![ss isKindOfClass:[NSArray class]]) {
			ss = d[@"screenshotURLs"];
		}
		if ([ss isKindOfClass:[NSArray class]]) {
			for (id s in ss) {
				NSURL *u = [s isKindOfClass:[NSDictionary class]] ? url(s[@"imageURL"]) : url(s);
				if (u != nil) {
					[shots addObject:u];
				}
			}
		}
		a.screenshots = shots;
		if (a.name.length > 0 && a.bundleID.length > 0 && a.downloadURL != nil) {
			[out addObject:a];
		}
	}
	return out;
}

/* Apple's public catalog: iTunes Search / Lookup "results" entries (trackName, bundleId, trackId, artworkUrl*,
 * screenshotUrls, description, artistName, primaryGenreName, version, fileSizeBytes). No download URL -- Apple apps
 * are fetched by trackId/bundleID through a computer running ipatool (GET records a request; see SPJobs). */
- (NSArray<SPApp *> *)parseAppleResults:(NSArray *)results
{
	NSMutableArray<SPApp *> *out = [NSMutableArray array];
	if (![results isKindOfClass:[NSArray class]]) {
		return out;
	}
	for (NSDictionary *d in results) {
		if (![d isKindOfClass:[NSDictionary class]]) {
			continue;
		}
		NSString *kind = str(d[@"kind"]) ?: str(d[@"wrapperType"]);
		if (kind != nil && ![kind isEqualToString:@"software"]) {
			continue;       /* skip non-app results (the lookup can return the artist row etc.) */
		}
		SPApp *a = [SPApp new];
		a.name = str(d[@"trackName"]);
		a.bundleID = str(d[@"bundleId"]);
		a.trackId = [d[@"trackId"] respondsToSelector:@selector(longLongValue)] ? [d[@"trackId"] longLongValue] : 0;
		a.developer = str(d[@"artistName"]) ?: @"";
		a.subtitle = str(d[@"primaryGenreName"]) ?: @"";
		a.summary = str(d[@"description"]) ?: @"";
		a.category = str(d[@"primaryGenreName"]) ?: @"";
		a.version = str(d[@"version"]) ?: @"";
		a.iconURL = url(d[@"artworkUrl512"]) ?: url(d[@"artworkUrl100"]) ?: url(d[@"artworkUrl60"]);
		a.size = [d[@"fileSizeBytes"] respondsToSelector:@selector(longLongValue)] ? [d[@"fileSizeBytes"] longLongValue] : 0;
		a.price = [d[@"price"] respondsToSelector:@selector(doubleValue)] ? [d[@"price"] doubleValue] : 0;
		a.rating = [d[@"averageUserRating"] respondsToSelector:@selector(doubleValue)] ? [d[@"averageUserRating"] doubleValue] : 0;
		a.ratingCount = [d[@"userRatingCount"] respondsToSelector:@selector(longLongValue)] ? [d[@"userRatingCount"] longLongValue] : 0;
		a.ageRating = str(d[@"trackContentRating"]) ?: str(d[@"contentAdvisoryRating"]);
		NSMutableArray<NSString *> *langs = [NSMutableArray array];
		if ([d[@"languageCodesISO2A"] isKindOfClass:[NSArray class]]) {
			for (id l in d[@"languageCodesISO2A"]) {
				if (str(l).length > 0) {
					[langs addObject:str(l).uppercaseString];
				}
			}
		}
		a.languages = langs;
		if ([d[@"supportedDevices"] isKindOfClass:[NSArray class]] && [d[@"supportedDevices"] count] > 0) {
			for (id dev in d[@"supportedDevices"]) {
				a.forIPad |= [str(dev) hasPrefix:@"iPad"];
				a.forIPhone |= [str(dev) hasPrefix:@"iPhone"];
			}
		} else {
			a.forIPhone = YES;      /* (no list: as before, iPhone) */
		}
		a.seller = str(d[@"sellerName"]);
		a.minimumOS = str(d[@"minimumOsVersion"]);
		a.primaryGenreId = [d[@"primaryGenreId"] respondsToSelector:@selector(longLongValue)] ? [d[@"primaryGenreId"] longLongValue] : 0;
		NSMutableArray<NSString *> *genres = [NSMutableArray array];
		if ([d[@"genres"] isKindOfClass:[NSArray class]]) {
			for (id g in d[@"genres"]) {
				if (str(g).length > 0) {
					[genres addObject:str(g)];
				}
			}
		}
		a.genres = genres;
		NSMutableArray<NSString *> *adv = [NSMutableArray array];
		if ([d[@"advisories"] isKindOfClass:[NSArray class]]) {
			for (id x in d[@"advisories"]) {
				if (str(x).length > 0) {
					[adv addObject:str(x)];
				}
			}
		}
		a.advisories = adv;
		NSMutableArray<NSURL *> *shots = [NSMutableArray array];
		if ([d[@"screenshotUrls"] isKindOfClass:[NSArray class]]) {
			for (id s in d[@"screenshotUrls"]) {
				NSURL *u = hires_shot(s);      /* full-res, true-aspect (see hires_shot) */
				if (u != nil) {
					[shots addObject:u];
				}
			}
		}
		a.screenshots = shots;
		a.source = @"apple";
		if (a.name.length > 0 && a.bundleID.length > 0 && a.trackId > 0) {
			[out addObject:a];
		}
	}
	return out;
}

/* The Apple catalog for the main tabs: the Top Free chart (ranked ids from the marketing RSS) resolved to full
 * records by one iTunes lookup. Games vs Apps split by genre; Today uses the top ones as featured cards. */
- (void)fetchApple
{
	NSString *rss = [NSString stringWithFormat:@"https://rss.applemarketingtools.com/api/v2/%@/apps/top-free/100/apps.json", kStoreCountry];
	[[[NSURLSession sharedSession] dataTaskWithURL:[NSURL URLWithString:rss] completionHandler:^(NSData *data, NSURLResponse *r, NSError *e) {
		id root = data != nil ? [NSJSONSerialization JSONObjectWithData:data options:0 error:nil] : nil;
		NSArray *feed = [root isKindOfClass:[NSDictionary class]] && [root[@"feed"] isKindOfClass:[NSDictionary class]] ? root[@"feed"][@"results"] : nil;
		NSMutableArray<NSString *> *ids = [NSMutableArray array];
		for (NSDictionary *d in feed) {
			NSString *i = [d isKindOfClass:[NSDictionary class]] ? str(d[@"id"]) : nil;
			if (i.length > 0) {
				[ids addObject:i];
			}
		}
		if (ids.count == 0) {
			say(@"apple top-free: no ids%@", e ? [@", error " stringByAppendingString:e.localizedDescription] : @"");
			return;
		}
		NSString *look = [NSString stringWithFormat:@"https://itunes.apple.com/lookup?id=%@&country=%@", [ids componentsJoinedByString:@","], kStoreCountry];
		[[[NSURLSession sharedSession] dataTaskWithURL:[NSURL URLWithString:look] completionHandler:^(NSData *d2, NSURLResponse *r2, NSError *e2) {
			id root2 = d2 != nil ? [NSJSONSerialization JSONObjectWithData:d2 options:0 error:nil] : nil;
			NSArray<SPApp *> *apps = [self parseAppleResults:[root2 isKindOfClass:[NSDictionary class]] ? root2[@"results"] : nil];
			if (apps.count == 0) {
				say(@"apple catalog: lookup gave 0 apps%@", e2 ? [@", error " stringByAppendingString:e2.localizedDescription] : @"");
				return;
			}
			/* order by the RSS ranking */
			NSMutableDictionary<NSString *, SPApp *> *byId = [NSMutableDictionary dictionary];
			for (SPApp *a in apps) {
				byId[[@(a.trackId) stringValue]] = a;
			}
			NSMutableArray<SPApp *> *ordered = [NSMutableArray array];
			for (NSString *i in ids) {
				SPApp *a = byId[i];
				if (a != nil) {
					[ordered addObject:a];
					[byId removeObjectForKey:i];
				}
			}
			[ordered addObjectsFromArray:byId.allValues];
			say(@"apple catalog: %lu apps (top free)", (unsigned long)ordered.count);
			@synchronized (self) {
				self->_bySource[@"apple"] = ordered;
			}
			[self publish];
		}] resume];
	}] resume];
}

- (void)loadCached
{
	NSMutableDictionary *names = [NSMutableDictionary dictionary];
	for (NSString *s in self.sources) {
		NSString *n = nil;
		NSArray *apps = [self parse:[NSData dataWithContentsOfURL:[self cacheFileFor:s]] source:s name:&n];
		if (apps.count > 0) {
			_bySource[s] = apps;
		}
		if (n != nil) {
			names[s] = n;
		}
	}
	self.sourceNames = names;
	[self publish];
}

- (void)publish
{
	NSMutableArray *all = [NSMutableArray array];
	NSMutableSet *seen = [NSMutableSet set];
	@synchronized (self) {
		for (NSString *s in [@[ @"apple" ] arrayByAddingObjectsFromArray:self.sources]) {
			for (SPApp *a in _bySource[s]) {
				/* (one row per app: the same app in two sources -- AltStore, Clip -- may carry different bundle ids, so
				 * the name counts too; the first source in the list wins) */
				NSString *name = [@"name:" stringByAppendingString:a.name.lowercaseString];
				if (![seen containsObject:a.bundleID] && ![seen containsObject:name]) {
					[seen addObject:a.bundleID];
					[seen addObject:name];
					[all addObject:a];
				}
			}
		}
	}
	self.apps = all;
	dispatch_async(dispatch_get_main_queue(), ^{
		[[NSNotificationCenter defaultCenter] postNotificationName:kCatalogChanged object:nil];
	});
}

- (void)refresh
{
	for (NSString *k in @[ @"games-free", @"apps-free", @"games-paid", @"apps-paid" ]) {
		[self fetchChart:k force:YES];
	}
	[self refreshSources];
}

/* the repo sources the owner added (AltStore / SideStore lists), if any */
- (void)refreshSources
{
	for (NSString *s in self.sources) {
		NSURL *u = [NSURL URLWithString:s];
		if (u == nil) {
			continue;
		}
		[[[NSURLSession sharedSession] dataTaskWithURL:u completionHandler:^(NSData *data, NSURLResponse *r, NSError *e) {
			NSString *n = nil;
			NSArray *apps = [self parse:data source:s name:&n];
			say(@"source %@: %lu apps%@", s, (unsigned long)apps.count, e ? [@", error " stringByAppendingString:e.localizedDescription] : @"");
			if (apps.count == 0) {
				return;
			}
			[data writeToURL:[self cacheFileFor:s] atomically:YES];
			@synchronized (self) {
				self->_bySource[s] = apps;
				if (n != nil) {
					NSMutableDictionary *names = [self.sourceNames mutableCopy];
					names[s] = n;
					self.sourceNames = names;
				}
			}
			[self publish];
		}] resume];
	}
}
@end

/* ================================================================== images */

static NSCache *image_cache;

static void
load_image(NSURL *u, UIImageView *into)
{
	if (u == nil) {
		return;
	}
	if (image_cache == nil) {
		image_cache = [NSCache new];
		image_cache.countLimit = 300;
	}
	objc_setAssociatedObject(into, "sp_url", u, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
	UIImage *hit = [image_cache objectForKey:u];
	if (hit != nil) {
		into.image = hit;
		return;
	}
	into.image = nil;
	[[[NSURLSession sharedSession] dataTaskWithURL:u completionHandler:^(NSData *data, NSURLResponse *r, NSError *e) {
		UIImage *img = data != nil ? [UIImage imageWithData:data] : nil;
		if (img == nil) {
			return;
		}
		[image_cache setObject:img forKey:u];
		dispatch_async(dispatch_get_main_queue(), ^{
			if ([objc_getAssociatedObject(into, "sp_url") isEqual:u]) {
				into.image = img;
			}
		});
	}] resume];
}

static UIImageView *
icon_view(CGFloat side)
{
	UIImageView *v = [UIImageView new];
	v.translatesAutoresizingMaskIntoConstraints = NO;
	v.contentMode = UIViewContentModeScaleAspectFill;
	v.clipsToBounds = YES;
	v.layer.cornerRadius = side * 0.2237;
	v.layer.cornerCurve = kCACornerCurveContinuous;
	v.layer.borderWidth = 0.5;
	v.layer.borderColor = [UIColor.separatorColor colorWithAlphaComponent:0.3].CGColor;
	v.backgroundColor = UIColor.secondarySystemFillColor;
	[v.widthAnchor constraintEqualToConstant:side].active = YES;
	[v.heightAnchor constraintEqualToConstant:side].active = YES;
	return v;
}

/* ================================================================== installed apps */

/*
 * Installed, and which version: +[LSApplicationProxy applicationProxyForIdentifier:] (a class method, +0). all73 used
 * LSApplicationRecord's alloc + init through objc_msgSend: ARC released the alloc'd object once too often and the App
 * Store died (SIGBUS) as soon as a GET button drew -- the Today tab.
 */
static NSString *
installed_version(NSString *bid)
{
	Class c = NSClassFromString(@"LSApplicationProxy");
	SEL make = @selector(applicationProxyForIdentifier:);
	if (c == Nil || bid == nil || ![c respondsToSelector:make]) {
		return nil;
	}
	id p = ((id (*)(id, SEL, NSString *))objc_msgSend)(c, make, bid);
	if (p == nil || ![p respondsToSelector:@selector(isInstalled)] ||
	    !((BOOL (*)(id, SEL))objc_msgSend)(p, @selector(isInstalled))) {
		return nil;
	}
	id v = [p respondsToSelector:@selector(shortVersionString)] ? ((id (*)(id, SEL))objc_msgSend)(p, @selector(shortVersionString)) : nil;
	return [v isKindOfClass:[NSString class]] ? v : @"";
}

static void
open_app(NSString *bid)
{
	Class w = NSClassFromString(@"LSApplicationWorkspace");
	id ws = w ? ((id (*)(id, SEL))objc_msgSend)(w, @selector(defaultWorkspace)) : nil;
	if (ws != nil) {
		((BOOL (*)(id, SEL, NSString *))objc_msgSend)(ws, @selector(openApplicationWithBundleID:), bid);
	}
}

/* ================================================================== "In-App Purchases" (all96) */

/*
 * The public catalog has no In-App Purchases flag, but each app's public web page (apps.apple.com/us/app/idN, ~110 KB
 * gzipped) carries "hasInAppPurchases" in its page data. Checked 12-02: right for apps with purchases (Hinge, Paramount+,
 * Sudoku, Pages) and without (Google / Microsoft Authenticator). The page also holds the flags of its "More by" / "You
 * Might Also Like" apps, so only the one next to the app's own id counts. Kept 14 days per app in
 * Caches/HakiosStore/iap.plist; asked for the apps that come on screen, two pages at a time, newest first. Main thread only.
 */
static NSMutableDictionary<NSString *, NSArray *> *g_iap;      /* trackId -> @[ @(has), date ] */
static NSMutableArray<SPApp *> *g_iapWant;
static NSMutableSet<NSString *> *g_iapAsked;
static int g_iapRunning;
static BOOL g_iapNotifySoon;

static NSString *
iap_path(void)
{
	NSURL *dir = [[NSFileManager defaultManager] URLsForDirectory:NSCachesDirectory inDomains:NSUserDomainMask].firstObject;
	dir = [dir URLByAppendingPathComponent:@"HakiosStore" isDirectory:YES];
	[[NSFileManager defaultManager] createDirectoryAtURL:dir withIntermediateDirectories:YES attributes:nil error:nil];
	return [dir URLByAppendingPathComponent:@"iap.plist"].path;
}

static void
iap_load(void)
{
	if (g_iap != nil) {
		return;
	}
	g_iap = [[NSDictionary dictionaryWithContentsOfFile:iap_path()] mutableCopy] ?: [NSMutableDictionary dictionary];
	g_iapWant = [NSMutableArray array];
	g_iapAsked = [NSMutableSet set];
}

/* @YES / @NO when known and under 14 days old, else nil */
static NSNumber *
iap_known(long long tid)
{
	iap_load();
	NSArray *e = g_iap[[NSString stringWithFormat:@"%lld", tid]];
	if (![e isKindOfClass:[NSArray class]] || e.count < 2 || ![e[0] isKindOfClass:[NSNumber class]] ||
	    ![e[1] isKindOfClass:[NSDate class]] || -[(NSDate *)e[1] timeIntervalSinceNow] > 14 * 86400) {
		return nil;
	}
	return e[0];
}

/*
 * (12-04) the app's Copyright line ("© Mojang AB"), taken from the same public page as the flag (its Information list:
 * {"$kind":"Annotation","title":"Copyright","summary":"© Mojang AB",...}) and kept as the entry's third item. nil when
 * not asked yet; @"" when the page had none. Entries saved before 12-04 have two items: asked again (iap_pump).
 */
static NSString *
iap_copyright(long long tid)
{
	iap_load();
	NSArray *e = g_iap[[NSString stringWithFormat:@"%lld", tid]];
	if (![e isKindOfClass:[NSArray class]] || e.count < 3 || ![e[2] isKindOfClass:[NSString class]]) {
		return nil;
	}
	return e[2];
}

static NSString *
iap_page_copyright(NSString *s)
{
	static NSRegularExpression *re;
	static dispatch_once_t once;
	dispatch_once(&once, ^{
		re = [NSRegularExpression regularExpressionWithPattern:@"\"title\"\\s*:\\s*\"Copyright\"\\s*,\\s*\"summary\"\\s*:\\s*(\"(?:[^\"\\\\]|\\\\.)*\")"
		    options:0 error:nil];
	});
	NSTextCheckingResult *m = [re firstMatchInString:s options:0 range:NSMakeRange(0, s.length)];
	if (m == nil) {
		return @"";
	}
	NSString *quoted = [s substringWithRange:[m rangeAtIndex:1]];
	NSArray *a = [NSJSONSerialization JSONObjectWithData:[[NSString stringWithFormat:@"[%@]", quoted] dataUsingEncoding:NSUTF8StringEncoding]
	    options:0 error:nil];
	return [a isKindOfClass:[NSArray class]] && [a.firstObject isKindOfClass:[NSString class]] ? a.firstObject : @"";
}

/* the page's own flag: the last "hasInAppPurchases" whose nearest id before it is the app's */
static BOOL
iap_page_flag(NSString *s, long long tid, BOOL *has)
{
	static NSRegularExpression *flag, *idre;
	static dispatch_once_t once;
	dispatch_once(&once, ^{
		flag = [NSRegularExpression regularExpressionWithPattern:@"\"hasInAppPurchases\"\\s*:\\s*(true|false)" options:0 error:nil];
		idre = [NSRegularExpression regularExpressionWithPattern:@"\"(?:adamId|id)\"\\s*:\\s*\"?(\\d{6,12})" options:0 error:nil];
	});
	NSString *me = [NSString stringWithFormat:@"%lld", tid];
	BOOL found = NO;
	for (NSTextCheckingResult *m in [flag matchesInString:s options:0 range:NSMakeRange(0, s.length)]) {
		NSUInteger from = m.range.location > 4000 ? m.range.location - 4000 : 0;
		NSTextCheckingResult *last = [idre matchesInString:s options:0 range:NSMakeRange(from, m.range.location - from)].lastObject;
		if (last != nil && [[s substringWithRange:[last rangeAtIndex:1]] isEqualToString:me]) {
			*has = [[s substringWithRange:[m rangeAtIndex:1]] isEqualToString:@"true"];
			found = YES;
		}
	}
	return found;
}

static void
iap_pump(void)
{
	while (g_iapRunning < 2 && g_iapWant.count > 0) {
		SPApp *a = g_iapWant.lastObject;
		[g_iapWant removeLastObject];
		NSString *key = [NSString stringWithFormat:@"%lld", a.trackId];
		if ((iap_known(a.trackId) != nil && iap_copyright(a.trackId) != nil) || [g_iapAsked containsObject:key]) {
			continue;
		}
		[g_iapAsked addObject:key];
		g_iapRunning++;
		long long tid = a.trackId;
		NSURL *u = [NSURL URLWithString:[NSString stringWithFormat:@"https://apps.apple.com/%@/app/id%lld", kStoreCountry, tid]];
		[[[NSURLSession sharedSession] dataTaskWithURL:u completionHandler:^(NSData *d, NSURLResponse *r, NSError *e) {
			NSString *s = d != nil ? [[NSString alloc] initWithData:d encoding:NSUTF8StringEncoding] : nil;
			BOOL has = NO;
			BOOL found = s != nil && iap_page_flag(s, tid, &has);
			NSString *copyright = found ? iap_page_copyright(s) : @"";
			dispatch_async(dispatch_get_main_queue(), ^{
				g_iapRunning--;
				if (found) {
					g_iap[key] = @[ @(has), [NSDate date], copyright ];
					if (!g_iapNotifySoon) {      /* (one save and one redraw for a burst of answers) */
						g_iapNotifySoon = YES;
						dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(0.6 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
							g_iapNotifySoon = NO;
							[g_iap writeToFile:iap_path() atomically:YES];
							[[NSNotificationCenter defaultCenter] postNotificationName:kCatalogChanged object:nil];
						});
					}
				} else {
					say(@"iap %lld: no flag on the page%@", tid, e ? [@", " stringByAppendingString:e.localizedDescription] : @"");
				}
				iap_pump();
			});
		}] resume];
	}
}

static void iap_queue(SPApp *a);

/* sets A.hasIAP when known; else asks for it (the pages redraw when it comes: kCatalogChanged). Repo apps: never. */
static void
iap_want(SPApp *a)
{
	if (a.trackId <= 0) {
		return;
	}
	NSNumber *k = iap_known(a.trackId);
	if (k != nil) {
		a.hasIAP = k.boolValue;
		return;
	}
	iap_queue(a);
}

/* (12-04) the app page: the flag AND the Copyright line; an entry from before 12-04 (no copyright) is asked again once */
static void
iap_want_page(SPApp *a)
{
	if (a.trackId <= 0) {
		return;
	}
	NSNumber *k = iap_known(a.trackId);
	if (k != nil) {
		a.hasIAP = k.boolValue;
		if (iap_copyright(a.trackId) != nil) {
			return;
		}
	}
	iap_queue(a);
}

static void
iap_queue(SPApp *a)
{
	[g_iapWant removeObject:a];
	[g_iapWant addObject:a];
	while (g_iapWant.count > 30) {
		[g_iapWant removeObjectAtIndex:0];      /* (scrolled past: the newest rows first) */
	}
	iap_pump();
}

static void present_sign_in(SPApp *retry);      /* (the Apple ID sheet, below the jobs) */
static void show_message(NSString *title, NSString *text);

/* ================================================================== jobs: download + install */

typedef NS_ENUM(NSInteger, SPPhase) { SPIdle, SPDownloading, SPInstalling, SPFailed, SPRequested };

@interface SPJob : NSObject
@property SPPhase phase;
@property double progress;
@property (copy) NSString *message;
@property (strong) NSURLSessionDownloadTask *task;
@end
@implementation SPJob
@end

@interface SPJobs : NSObject
+ (instancetype)shared;
- (SPJob *)jobFor:(NSString *)bid;
- (void)get:(SPApp *)app;
- (void)cancel:(NSString *)bid;
@end

@implementation SPJobs {
	NSMutableDictionary<NSString *, SPJob *> *_jobs;
	NSTimer *_tick;
}

+ (instancetype)shared
{
	static SPJobs *j;
	static dispatch_once_t once;
	dispatch_once(&once, ^{
		j = [SPJobs new];
		j->_jobs = [NSMutableDictionary dictionary];
	});
	return j;
}

- (SPJob *)jobFor:(NSString *)bid
{
	return bid ? _jobs[bid] : nil;
}

- (void)changed:(NSString *)bid
{
	[[NSNotificationCenter defaultCenter] postNotificationName:kJobChanged object:bid];
}

- (void)finish:(NSString *)bid failed:(NSString *)why
{
	if (why != nil) {
		SPJob *j = _jobs[bid];
		j.phase = SPFailed;
		j.message = why;
		say(@"%@: %@", bid, why);
		[self changed:bid];
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 4 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
			if (self->_jobs[bid].phase == SPFailed) {
				[self->_jobs removeObjectForKey:bid];
				[self changed:bid];
			}
		});
	} else {
		[_jobs removeObjectForKey:bid];
		[self changed:bid];
	}
}

- (void)poll
{
	BOOL any = NO;
	for (NSString *bid in _jobs.allKeys) {
		SPJob *j = _jobs[bid];
		if (j.phase == SPDownloading && j.task != nil) {
			any = YES;
			int64_t want = j.task.countOfBytesExpectedToReceive, got = j.task.countOfBytesReceived;
			double p = want > 0 ? (double)got / (double)want : 0.02;
			if (fabs(p - j.progress) > 0.004) {
				j.progress = p;
				[self changed:bid];
			}
		}
	}
	if (!any) {
		[_tick invalidate];
		_tick = nil;
	}
}

/*
 * An Apple-catalog app has no downloadURL: installerd fetches it ON THE PHONE -- ipatool downloads the IPA with the
 * signed-in Apple ID, unfairplay decrypts it, then it is installed like any IPA ("GET BUNDLEID SIZE", one progress ring
 * for all three). "error needlogin" = no Apple ID yet: the sign-in sheet comes up and the GET is tried again after it.
 */
- (void)getApple:(SPApp *)app
{
	NSString *bid = app.bundleID;
	SPJob *j = [SPJob new];
	j.phase = SPDownloading;
	j.progress = 0.01;
	_jobs[bid] = j;
	[self changed:bid];
	say(@"GET (Apple catalog) %@ trackId=%lld size=%lld", bid, app.trackId, app.size);
	[self request:[NSString stringWithFormat:@"GET %@ %lld", bid, app.size] bid:bid temp:nil retry:app];
}

- (void)get:(SPApp *)app
{
	NSString *bid = app.bundleID;
	if (_jobs[bid] != nil && _jobs[bid].phase != SPFailed) {
		return;
	}
	if (app.downloadURL == nil && app.trackId > 0) {
		[self getApple:app];
		return;
	}
	SPJob *j = [SPJob new];
	j.phase = SPDownloading;
	j.progress = 0.02;
	_jobs[bid] = j;
	[self changed:bid];
	say(@"GET %@ %@ from %@", bid, app.version, app.downloadURL);
	j.task = [[NSURLSession sharedSession] downloadTaskWithURL:app.downloadURL
	    completionHandler:^(NSURL *location, NSURLResponse *response, NSError *error) {
		NSString *dst = [NSTemporaryDirectory() stringByAppendingPathComponent:[bid stringByAppendingString:@".ipa"]];
		[[NSFileManager defaultManager] removeItemAtPath:dst error:nil];
		BOOL moved = location != nil && [[NSFileManager defaultManager] moveItemAtURL:location toURL:[NSURL fileURLWithPath:dst] error:nil];
		dispatch_async(dispatch_get_main_queue(), ^{
			if (j.phase != SPDownloading) {
				return;          /* (cancelled) */
			}
			if (!moved) {
				[self finish:bid failed:error ? error.localizedDescription : @"The download failed"];
				return;
			}
			j.phase = SPInstalling;
			j.progress = 0;
			[self changed:bid];
			[self install:dst bid:bid];
		});
	}];
	[j.task resume];
	if (_tick == nil) {
		_tick = [NSTimer scheduledTimerWithTimeInterval:0.15 target:self selector:@selector(poll) userInfo:nil repeats:YES];
	}
}

- (void)cancel:(NSString *)bid
{
	SPJob *j = _jobs[bid];
	if (j.phase == SPDownloading && j.task != nil) {      /* (an Apple GET runs in installerd: not stopped from here) */
		j.phase = SPIdle;
		[j.task cancel];
		[_jobs removeObjectForKey:bid];
		[self changed:bid];
	}
}

- (void)install:(NSString *)path bid:(NSString *)bid
{
	[self request:[NSString stringWithFormat:@"INSTALL %@", path] bid:bid temp:path retry:nil];
}

/* one request to installerd, its progress lines onto the job; TEMP (a downloaded file) removed at the end */
- (void)request:(NSString *)request bid:(NSString *)bid temp:(NSString *)path retry:(SPApp *)retry
{
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		int s = socket(AF_UNIX, SOCK_STREAM, 0);
		struct sockaddr_un a = { 0 };
		a.sun_family = AF_UNIX;
		strlcpy(a.sun_path, INSTALLER_SOCKET, sizeof(a.sun_path));
		if (s < 0 || connect(s, (struct sockaddr *)&a, sizeof(a)) != 0) {
			int err = errno;
			if (s >= 0) {
				close(s);
			}
			dispatch_async(dispatch_get_main_queue(), ^{
				[self finish:bid failed:[NSString stringWithFormat:@"The installer cannot be reached (%s)", strerror(err)]];
			});
			return;
		}
		NSString *req = [request stringByAppendingString:@"\n"];
		(void)write(s, req.UTF8String, strlen(req.UTF8String));
		NSMutableData *buf = [NSMutableData data];
		__block NSString *failure = @"The installer stopped without an answer";
		char c[512];
		ssize_t n;
		while ((n = read(s, c, sizeof(c))) > 0) {
			[buf appendBytes:c length:(NSUInteger)n];
			for (;;) {
				const char *b = buf.bytes;
				const char *nl = memchr(b, '\n', buf.length);
				if (nl == NULL) {
					break;
				}
				NSString *line = [[NSString alloc] initWithBytes:b length:(NSUInteger)(nl - b) encoding:NSUTF8StringEncoding] ?: @"";
				[buf replaceBytesInRange:NSMakeRange(0, (NSUInteger)(nl - b) + 1) withBytes:NULL length:0];
				if ([line hasPrefix:@"progress "]) {
					double p = [[line substringFromIndex:9] doubleValue] / 100.0;
					dispatch_async(dispatch_get_main_queue(), ^{
						self->_jobs[bid].progress = p;
						[self changed:bid];
					});
				} else if ([line hasPrefix:@"done"]) {
					failure = nil;
				} else if ([line hasPrefix:@"error "]) {
					failure = [line substringFromIndex:6];
				}
			}
		}
		close(s);
		if (path != nil) {
			[[NSFileManager defaultManager] removeItemAtPath:path error:nil];
		}
		dispatch_async(dispatch_get_main_queue(), ^{
			say(@"%@ %@: %@", bid, [request componentsSeparatedByString:@" "].firstObject, failure ?: @"done");
			if ([failure isEqualToString:@"needlogin"]) {
				[self finish:bid failed:@"Sign in with your Apple ID to download"];
				present_sign_in(retry);
				return;
			}
			[self finish:bid failed:failure];
			if (failure != nil) {
				/* (said, not only a RETRY that flashes back to GET) */
				show_message(retry.name.length ? [NSString stringWithFormat:@"Couldn't Get “%@”", retry.name] : @"Couldn't Install", failure);
			}
		});
	});
}
@end

/* ================================================================== the Apple ID (ipatool's, kept by installerd) */

static NSString *const kAccountChanged = @"HakiosStoreAccountChanged";
static NSString *g_account;             /* the signed-in Apple ID, or nil */
static NSString *g_account_name;        /* its name ("Jane Doe"): the avatar's initials */

/* one short request to installerd; all its answer lines to DONE, on the main queue */
static void
installer_ask(NSString *request, void (^done)(NSArray<NSString *> *lines))
{
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		NSMutableArray<NSString *> *lines = [NSMutableArray array];
		int s = socket(AF_UNIX, SOCK_STREAM, 0);
		struct sockaddr_un a = { 0 };
		a.sun_family = AF_UNIX;
		strlcpy(a.sun_path, INSTALLER_SOCKET, sizeof(a.sun_path));
		if (s >= 0 && connect(s, (struct sockaddr *)&a, sizeof(a)) == 0) {
			NSString *req = [request stringByAppendingString:@"\n"];
			(void)write(s, req.UTF8String, strlen(req.UTF8String));
			NSMutableData *buf = [NSMutableData data];
			char c[512];
			ssize_t n;
			while ((n = read(s, c, sizeof(c))) > 0) {
				[buf appendBytes:c length:(NSUInteger)n];
			}
			for (NSString *l in [([[NSString alloc] initWithData:buf encoding:NSUTF8StringEncoding] ?: @"") componentsSeparatedByString:@"\n"]) {
				if (l.length > 0) {
					[lines addObject:l];
				}
			}
		} else {
			[lines addObject:@"error The installer cannot be reached"];
		}
		if (s >= 0) {
			close(s);
		}
		dispatch_async(dispatch_get_main_queue(), ^{
			done(lines);
		});
	});
}

/* the rest of the first answer line starting with PREFIX, or nil */
static NSString *
answer_after(NSArray<NSString *> *lines, NSString *prefix)
{
	for (NSString *l in lines) {
		if ([l hasPrefix:prefix]) {
			return [l substringFromIndex:prefix.length];
		}
	}
	return nil;
}

static void
refresh_account(void)
{
	installer_ask(@"ACCOUNT", ^(NSArray<NSString *> *lines) {
		NSString *email = answer_after(lines, @"done ");
		g_account = email.length > 0 ? email : nil;
		g_account_name = g_account != nil ? answer_after(lines, @"name ") : nil;
		[[NSNotificationCenter defaultCenter] postNotificationName:kAccountChanged object:nil];
	});
}

static UIViewController *
top_vc(void)
{
	UIWindow *key = nil;
	for (UIScene *scene in UIApplication.sharedApplication.connectedScenes) {
		if (![scene isKindOfClass:[UIWindowScene class]]) {
			continue;
		}
		for (UIWindow *w in ((UIWindowScene *)scene).windows) {
			if (w.isKeyWindow) {
				key = w;
			}
		}
	}
	UIViewController *top = key.rootViewController;
	while (top.presentedViewController != nil && !top.presentedViewController.isBeingDismissed) {
		top = top.presentedViewController;
	}
	return top;
}

static void
show_message(NSString *title, NSString *text)
{
	UIAlertController *a = [UIAlertController alertControllerWithTitle:title message:text preferredStyle:UIAlertControllerStyleAlert];
	[a addAction:[UIAlertAction actionWithTitle:@"OK" style:UIAlertActionStyleDefault handler:nil]];
	[top_vc() presentViewController:a animated:YES completion:nil];
}

static void send_login(NSString *email, NSString *password, NSString *code, SPApp *retry);

static void
ask_code(NSString *email, NSString *password, SPApp *retry)
{
	UIAlertController *a = [UIAlertController alertControllerWithTitle:@"Verification Code"
	    message:[NSString stringWithFormat:@"Enter the code Apple sent to your devices for %@.", email]
	    preferredStyle:UIAlertControllerStyleAlert];
	[a addTextFieldWithConfigurationHandler:^(UITextField *f) {
		f.placeholder = @"Code";
		f.keyboardType = UIKeyboardTypeNumberPad;
		f.textContentType = UITextContentTypeOneTimeCode;
	}];
	[a addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel handler:nil]];
	__weak UIAlertController *wa = a;
	[a addAction:[UIAlertAction actionWithTitle:@"Verify" style:UIAlertActionStyleDefault handler:^(UIAlertAction *x) {
		send_login(email, password, wa.textFields.firstObject.text ?: @"", retry);
	}]];
	[top_vc() presentViewController:a animated:YES completion:nil];
}

/* LOGIN to installerd: the Apple ID, password and code go base64'd in the request and on to ipatool; nothing is logged */
static void
send_login(NSString *email, NSString *password, NSString *code, SPApp *retry)
{
	NSString *blob = [NSString stringWithFormat:@"%@\n%@\n%@\n", email, password, code ?: @""];
	NSString *b64 = [[blob dataUsingEncoding:NSUTF8StringEncoding] base64EncodedStringWithOptions:0];
	/* something on screen while it works: the first sign-in fetches ipatool's sign-in components (minutes, on cellular) */
	UIAlertController *wait = [UIAlertController alertControllerWithTitle:@"Signing In…"
	    message:@"The first sign-in can take a few minutes.\n\n\n" preferredStyle:UIAlertControllerStyleAlert];
	UIActivityIndicatorView *spin = [[UIActivityIndicatorView alloc] initWithActivityIndicatorStyle:UIActivityIndicatorViewStyleMedium];
	spin.translatesAutoresizingMaskIntoConstraints = NO;
	[spin startAnimating];
	[wait.view addSubview:spin];
	[NSLayoutConstraint activateConstraints:@[
		[spin.centerXAnchor constraintEqualToAnchor:wait.view.centerXAnchor],
		[spin.bottomAnchor constraintEqualToAnchor:wait.view.bottomAnchor constant:-22],
	]];
	[top_vc() presentViewController:wait animated:YES completion:nil];
	installer_ask([@"LOGIN " stringByAppendingString:b64], ^(NSArray<NSString *> *lines) {
		[wait dismissViewControllerAnimated:YES completion:^{
		NSString *who = answer_after(lines, @"done ");
		if (who != nil) {
			g_account = who;
			[[NSNotificationCenter defaultCenter] postNotificationName:kAccountChanged object:nil];
			refresh_account();      /* (the name, for the avatar's initials) */
			say(@"signed in to the App Store tools");
			if (retry != nil) {
				[[SPJobs shared] get:retry];
			}
			return;
		}
		if ([lines containsObject:@"need2fa"]) {
			ask_code(email, password, retry);
			return;
		}
		show_message(@"Sign-In Failed", answer_after(lines, @"error ") ?: @"No answer from the installer.");
		}];
	});
}

static void
present_sign_in(SPApp *retry)
{
	UIAlertController *a = [UIAlertController alertControllerWithTitle:@"Sign In with Apple ID"
	    message:@"Your Apple ID is used to download App Store apps on this iPhone."
	    preferredStyle:UIAlertControllerStyleAlert];
	[a addTextFieldWithConfigurationHandler:^(UITextField *f) {
		f.placeholder = @"Apple ID";
		f.keyboardType = UIKeyboardTypeEmailAddress;
		f.textContentType = UITextContentTypeUsername;
		f.autocapitalizationType = UITextAutocapitalizationTypeNone;
		f.autocorrectionType = UITextAutocorrectionTypeNo;
	}];
	[a addTextFieldWithConfigurationHandler:^(UITextField *f) {
		f.placeholder = @"Password";
		f.secureTextEntry = YES;
		f.textContentType = UITextContentTypePassword;
	}];
	[a addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel handler:nil]];
	__weak UIAlertController *wa = a;
	[a addAction:[UIAlertAction actionWithTitle:@"Sign In" style:UIAlertActionStyleDefault handler:^(UIAlertAction *x) {
		NSString *e = [wa.textFields[0].text stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceCharacterSet] ?: @"";
		NSString *p = wa.textFields[1].text ?: @"";
		if (e.length > 0 && p.length > 0) {
			send_login(e, p, @"", retry);
		}
	}]];
	[top_vc() presentViewController:a animated:YES completion:nil];
}

/* the account itself (the sheet's top row): sign in, or which Apple ID and a switch to another */
static void
account_options(void)
{
	if (g_account == nil) {
		present_sign_in(nil);
		return;
	}
	UIAlertController *a = [UIAlertController alertControllerWithTitle:@"Apple ID"
	    message:[NSString stringWithFormat:@"Signed in as %@", g_account] preferredStyle:UIAlertControllerStyleAlert];
	[a addAction:[UIAlertAction actionWithTitle:@"Use Another Apple ID" style:UIAlertActionStyleDefault handler:^(UIAlertAction *x) {
		present_sign_in(nil);
	}]];
	[a addAction:[UIAlertAction actionWithTitle:@"OK" style:UIAlertActionStyleCancel handler:nil]];
	[top_vc() presentViewController:a animated:YES completion:nil];
}

static void present_account_sheet(void);      /* (all95: the avatar opens the Apple Account sheet, Profile.png; below) */

static void
account_tapped(void)
{
	present_account_sheet();
}

/* ================================================================== the look (12-01, from the owner's reference screenshots) */

/* one image, cached, handed to a block (the Today cards take their colour from it) */
static void
fetch_image(NSURL *u, void (^done)(UIImage *img))
{
	if (u == nil) {
		return;
	}
	if (image_cache == nil) {
		image_cache = [NSCache new];
		image_cache.countLimit = 300;
	}
	UIImage *hit = [image_cache objectForKey:u];
	if (hit != nil) {
		done(hit);
		return;
	}
	[[[NSURLSession sharedSession] dataTaskWithURL:u completionHandler:^(NSData *data, NSURLResponse *r, NSError *e) {
		UIImage *img = data != nil ? [UIImage imageWithData:data] : nil;
		if (img == nil) {
			return;
		}
		[image_cache setObject:img forKey:u];
		dispatch_async(dispatch_get_main_queue(), ^{
			done(img);
		});
	}] resume];
}

/* the average colour of PART of an image (fractions of its size), taken DARK (0..1) of the way to black */
static UIColor *
average_color(UIImage *img, CGRect part, CGFloat dark)
{
	CGImageRef cg = img.CGImage;
	if (cg == NULL) {
		return UIColor.darkGrayColor;
	}
	size_t w = CGImageGetWidth(cg), h = CGImageGetHeight(cg);
	CGImageRef sub = CGImageCreateWithImageInRect(cg, CGRectIntegral(CGRectMake(part.origin.x * w, part.origin.y * h,
	    part.size.width * w, part.size.height * h)));
	if (sub == NULL) {
		return UIColor.darkGrayColor;
	}
	uint8_t px[4] = { 0 };
	CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
	CGContextRef ctx = CGBitmapContextCreate(px, 1, 1, 8, 4, cs, kCGImageAlphaPremultipliedLast);
	CGContextSetInterpolationQuality(ctx, kCGInterpolationMedium);
	CGContextDrawImage(ctx, CGRectMake(0, 0, 1, 1), sub);
	CGContextRelease(ctx);
	CGColorSpaceRelease(cs);
	CGImageRelease(sub);
	CGFloat k = 1 - dark;
	return [UIColor colorWithRed:px[0] / 255.0 * k green:px[1] / 255.0 * k blue:px[2] / 255.0 * k alpha:1];
}

/* the first sentence of a description, short enough for a card's line */
static NSString *
first_sentence(NSString *s)
{
	s = [[[s componentsSeparatedByCharactersInSet:NSCharacterSet.newlineCharacterSet] firstObject]
	    stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceCharacterSet];
	if (s.length == 0) {
		return nil;
	}
	NSRange r = [s rangeOfString:@". "];
	if (r.location != NSNotFound && r.location < 110) {
		s = [s substringToIndex:r.location + 1];
	}
	return s.length > 110 ? [[s substringToIndex:107] stringByAppendingString:@"…"] : s;
}

/*
 * (all96, owner 12-02) An app's name breaks after 18 characters, as the App Store does: whole words, and a word that
 * would take the line past 18 starts the next one ("AI Photo Video" / "Editor, Enhance" on Get.png). A label of N lines
 * shows N of them, the last cut with "...".
 */
static NSString *
wrap18(NSString *name)
{
	NSMutableArray<NSString *> *lines = [NSMutableArray array];
	NSMutableString *cur = [NSMutableString string];
	for (NSString *w in [name ?: @"" componentsSeparatedByString:@" "]) {
		if (w.length == 0) {
			continue;
		}
		if (cur.length > 0 && cur.length + 1 + w.length > 18) {
			[lines addObject:[cur copy]];
			[cur setString:@""];
		}
		if (cur.length > 0) {
			[cur appendString:@" "];
		}
		[cur appendString:w];
	}
	if (cur.length > 0) {
		[lines addObject:cur];
	}
	return [lines componentsJoinedByString:@"\n"];
}

static UILabel *
make_label(CGFloat size, UIFontWeight weight, UIColor *color, NSInteger lines)
{
	UILabel *l = [UILabel new];
	l.translatesAutoresizingMaskIntoConstraints = NO;
	l.font = [UIFont systemFontOfSize:size weight:weight];
	l.textColor = color;
	l.numberOfLines = lines;
	return l;
}

/* ================================================================== the GET button */

/* "$X.XX" for a paid app, "Get" for a free one (as the App Store writes them) */
static NSString *
price_text(SPApp *a)
{
	return a.price > 0 ? [NSString stringWithFormat:@"$%.2f", a.price] : @"Get";
}

@interface SPGetButton : UIControl
@property (strong) SPApp *app;
@property (nonatomic) BOOL prominent;       /* the product page's blue filled button (76 x 32, Get.png) */
@property (nonatomic) BOOL onDark;          /* on a Today card: white, on a translucent capsule (76 x 32, Today.png) */
- (instancetype)initProminent:(BOOL)prominent;
- (void)update;
@end

@implementation SPGetButton {
	UILabel *_label;
	CAShapeLayer *_ring, *_track, *_pause;
	UIActivityIndicatorView *_spin;
	NSLayoutConstraint *_width, *_height;
}

/* (all95) the app page and the Today cards measure 76 x 32 on the owner's screenshots; the chart rows stay 74 x 31 */
- (void)setOnDark:(BOOL)onDark
{
	_onDark = onDark;
	_height.constant = (onDark || _prominent) ? 32 : 31;
	self.layer.cornerRadius = _height.constant / 2;
}

- (instancetype)initProminent:(BOOL)prominent
{
	if ((self = [super initWithFrame:CGRectZero])) {
		self.prominent = prominent;
		self.translatesAutoresizingMaskIntoConstraints = NO;
		_label = [UILabel new];
		_label.translatesAutoresizingMaskIntoConstraints = NO;
		_label.font = [UIFont systemFontOfSize:17 weight:UIFontWeightBold];
		_label.textAlignment = NSTextAlignmentCenter;
		[self addSubview:_label];
		_height = [self.heightAnchor constraintEqualToConstant:prominent ? 32 : 31];
		[NSLayoutConstraint activateConstraints:@[
			[_label.centerXAnchor constraintEqualToAnchor:self.centerXAnchor],
			[_label.centerYAnchor constraintEqualToAnchor:self.centerYAnchor],
			_height,
		]];
		_width = [self.widthAnchor constraintEqualToConstant:prominent ? 76 : 74];
		_width.active = YES;
		self.layer.cornerRadius = _height.constant / 2;
		self.layer.cornerCurve = kCACornerCurveContinuous;
		/* the download ring (Downloading.png: 29 pt, a light grey track, the blue arc, a blue pause sign in it) */
		_track = [CAShapeLayer layer];
		_ring = [CAShapeLayer layer];
		for (CAShapeLayer *l in @[ _track, _ring ]) {
			l.fillColor = UIColor.clearColor.CGColor;
			l.lineWidth = 2;
			l.hidden = YES;
			[self.layer addSublayer:l];
		}
		_ring.lineCap = kCALineCapRound;
		_pause = [CAShapeLayer layer];
		_pause.hidden = YES;
		[self.layer addSublayer:_pause];
		_spin = [[UIActivityIndicatorView alloc] initWithFrame:CGRectZero];
		_spin.activityIndicatorViewStyle = UIActivityIndicatorViewStyleMedium;
		_spin.translatesAutoresizingMaskIntoConstraints = NO;
		_spin.hidesWhenStopped = YES;
		[self addSubview:_spin];
		[_spin.centerXAnchor constraintEqualToAnchor:self.centerXAnchor].active = YES;
		[_spin.centerYAnchor constraintEqualToAnchor:self.centerYAnchor].active = YES;
		[self addTarget:self action:@selector(tapped) forControlEvents:UIControlEventTouchUpInside];
		[[NSNotificationCenter defaultCenter] addObserver:self selector:@selector(jobChanged:) name:kJobChanged object:nil];
		[[NSNotificationCenter defaultCenter] addObserver:self selector:@selector(update) name:UIApplicationDidBecomeActiveNotification object:nil];
	}
	return self;
}

- (void)dealloc
{
	[[NSNotificationCenter defaultCenter] removeObserver:self];
}

- (void)jobChanged:(NSNotification *)n
{
	if ([n.object isEqual:self.app.bundleID]) {
		[self update];
	}
}

- (void)layoutSubviews
{
	[super layoutSubviews];
	CGFloat side = 29;
	CGRect r = CGRectMake((self.bounds.size.width - side) / 2, (self.bounds.size.height - side) / 2, side, side);
	CGPoint c = CGPointMake(CGRectGetMidX(r), CGRectGetMidY(r));
	UIBezierPath *p = [UIBezierPath bezierPathWithArcCenter:c radius:side / 2 - 1
	    startAngle:-M_PI_2 endAngle:3 * M_PI_2 clockwise:YES];
	[CATransaction begin];
	[CATransaction setDisableActions:YES];
	_track.path = p.CGPath;
	_ring.path = p.CGPath;
	/* the pause sign: two bars 3 x 9.5, 1.5 apart (Downloading.png) */
	UIBezierPath *bars = [UIBezierPath bezierPathWithRoundedRect:CGRectMake(c.x - 3.75, c.y - 4.75, 3, 9.5) cornerRadius:0.8];
	[bars appendPath:[UIBezierPath bezierPathWithRoundedRect:CGRectMake(c.x + 0.75, c.y - 4.75, 3, 9.5) cornerRadius:0.8]];
	_pause.path = bars.CGPath;
	[CATransaction commit];
}

- (void)setTitle:(NSString *)t
{
	_label.text = t;
	_label.hidden = NO;
	_track.hidden = _ring.hidden = YES;
	_pause.hidden = YES;
	[_spin stopAnimating];
	if (self.prominent) {
		self.backgroundColor = UIColor.systemBlueColor;
		_label.textColor = UIColor.whiteColor;
	} else if (self.onDark) {
		self.backgroundColor = [UIColor colorWithWhite:1 alpha:0.22];
		_label.textColor = UIColor.whiteColor;
	} else {
		self.backgroundColor = UIColor.tertiarySystemFillColor;
		_label.textColor = UIColor.systemBlueColor;
	}
	CGFloat w = ceil([t sizeWithAttributes:@{ NSFontAttributeName: _label.font }].width) + 32;
	_width.constant = MAX((self.prominent || self.onDark) ? 76 : 74, w);
}

/* (the app page's button is left-aligned under the name: while busy it shrinks to the ring, so the ring sits at the
 * left like Downloading.png; the others keep their width, the ring in the middle of where the button was) */
- (void)busyWidth
{
	if (self.prominent) {
		_width.constant = 33;
	}
}

- (void)update
{
	SPJob *j = [[SPJobs shared] jobFor:self.app.bundleID];
	UIColor *ink = self.onDark ? UIColor.whiteColor : UIColor.systemBlueColor;
	if (j != nil && j.phase == SPDownloading) {
		_label.hidden = YES;
		self.backgroundColor = UIColor.clearColor;
		[self busyWidth];
		[CATransaction begin];
		[CATransaction setDisableActions:YES];
		_track.strokeColor = (self.onDark ? [UIColor colorWithWhite:1 alpha:0.3] : UIColor.systemGray5Color).CGColor;
		_ring.strokeColor = ink.CGColor;
		_pause.fillColor = ink.CGColor;
		_track.hidden = _ring.hidden = NO;
		_pause.hidden = NO;
		[CATransaction commit];
		_ring.strokeEnd = MAX(0.02, MIN(1, j.progress));
		[_spin stopAnimating];
		return;
	}
	if (j != nil && j.phase == SPInstalling) {
		_label.hidden = YES;
		_track.hidden = _ring.hidden = YES;
		_pause.hidden = YES;
		[self busyWidth];
		self.backgroundColor = UIColor.clearColor;
		_spin.color = ink;
		[_spin startAnimating];
		return;
	}
	if (j != nil && j.phase == SPFailed) {
		[self setTitle:@"Retry"];
		return;
	}
	NSString *have = installed_version(self.app.bundleID);
	if (have == nil) {
		[self setTitle:price_text(self.app)];
	} else if (self.app.version.length > 0 && have.length > 0 &&
	    [self.app.version compare:have options:NSNumericSearch] == NSOrderedDescending) {
		[self setTitle:@"Update"];
	} else {
		[self setTitle:@"Open"];
	}
}

- (void)tapped
{
	SPJob *j = [[SPJobs shared] jobFor:self.app.bundleID];
	if (j.phase == SPDownloading) {
		[[SPJobs shared] cancel:self.app.bundleID];
		return;
	}
	if (j.phase == SPInstalling || j.phase == SPRequested) {
		return;
	}
	if ([_label.text isEqualToString:@"Open"]) {
		open_app(self.app.bundleID);
		return;
	}
	UIImpactFeedbackGenerator *g = [[UIImpactFeedbackGenerator alloc] initWithStyle:UIImpactFeedbackStyleLight];
	[g impactOccurred];
	[[SPJobs shared] get:self.app];
}
@end

/* ================================================================== the avatar and a page's header */

/* "Jane Doe" -> "JD" */
static NSString *
initials_of(NSString *name)
{
	NSMutableString *s = [NSMutableString string];
	for (NSString *w in [name componentsSeparatedByCharactersInSet:NSCharacterSet.whitespaceCharacterSet]) {
		if (w.length > 0 && s.length < 2) {
			[s appendString:[w substringToIndex:1].uppercaseString];
		}
	}
	return s;
}

/* the account's round picture: its initials on the App Store's blue-grey, a person when nobody is signed in */
@interface SPAvatar : UIControl
- (instancetype)initWithSide:(CGFloat)side;
- (void)useGrey;        /* the account sheet's monogram (Profile.png): Apple's grey, and not a button */
@end

@implementation SPAvatar {
	CAGradientLayer *_g;
	UILabel *_l;
	UIImageView *_p;
}

- (instancetype)initWithSide:(CGFloat)side
{
	if ((self = [super initWithFrame:CGRectMake(0, 0, side, side)])) {
		self.translatesAutoresizingMaskIntoConstraints = NO;
		_g = [CAGradientLayer layer];
		_g.colors = @[ (id)[UIColor colorWithRed:0.70 green:0.77 blue:0.86 alpha:1].CGColor,
			(id)[UIColor colorWithRed:0.54 green:0.63 blue:0.75 alpha:1].CGColor ];
		[self.layer addSublayer:_g];
		self.layer.cornerRadius = side / 2;
		self.clipsToBounds = YES;
		_l = make_label(side * 0.46, UIFontWeightMedium, UIColor.whiteColor, 1);
		_l.textAlignment = NSTextAlignmentCenter;
		_p = [[UIImageView alloc] initWithImage:[UIImage systemImageNamed:@"person.fill"]];
		_p.translatesAutoresizingMaskIntoConstraints = NO;
		_p.tintColor = UIColor.whiteColor;
		_p.contentMode = UIViewContentModeScaleAspectFit;
		for (UIView *v in @[ _l, _p ]) {
			v.userInteractionEnabled = NO;
			[self addSubview:v];
		}
		[NSLayoutConstraint activateConstraints:@[
			[self.widthAnchor constraintEqualToConstant:side],
			[self.heightAnchor constraintEqualToConstant:side],
			[_l.centerXAnchor constraintEqualToAnchor:self.centerXAnchor],
			[_l.centerYAnchor constraintEqualToAnchor:self.centerYAnchor],
			[_p.centerXAnchor constraintEqualToAnchor:self.centerXAnchor],
			[_p.centerYAnchor constraintEqualToAnchor:self.centerYAnchor constant:side * 0.06],
			[_p.widthAnchor constraintEqualToConstant:side * 0.55],
			[_p.heightAnchor constraintEqualToConstant:side * 0.55],
		]];
		[self addTarget:self action:@selector(tapped) forControlEvents:UIControlEventTouchUpInside];
		[[NSNotificationCenter defaultCenter] addObserver:self selector:@selector(refresh) name:kAccountChanged object:nil];
		[self refresh];
	}
	return self;
}

- (void)dealloc
{
	[[NSNotificationCenter defaultCenter] removeObserver:self];
}

- (void)layoutSubviews
{
	[super layoutSubviews];
	_g.frame = self.bounds;
}

- (void)refresh
{
	NSString *i = g_account != nil ? initials_of(g_account_name ?: @"") : @"";
	_l.text = i;
	_l.hidden = i.length == 0;
	_p.hidden = i.length > 0;
}

- (void)useGrey
{
	_g.colors = @[ (id)[UIColor colorWithRed:0.60 green:0.62 blue:0.66 alpha:1].CGColor,
		(id)[UIColor colorWithRed:0.46 green:0.48 blue:0.53 alpha:1].CGColor ];
	self.userInteractionEnabled = NO;
}

- (void)tapped
{
	account_tapped();
}
@end

/*
 * A page's top, drawn by us (the pages have no navigation bar): the large title on the left and the avatar on the
 * right on one line, and under them a segmented control for the charts. Measured on the owner's iPhone 15 Pro Max
 * (the same 430-point width): title 34 pt bold, 20 pt in; avatar 44 pt, its centre on the title's; control 62 pt down.
 */
static UIView *
make_header(NSString *title, UISegmentedControl *seg)
{
	UIView *v = [[UIView alloc] initWithFrame:CGRectMake(0, 0, 430, seg != nil ? 112 : 54)];
	UILabel *t = make_label(34, UIFontWeightBold, UIColor.labelColor, 1);
	t.text = title;
	SPAvatar *a = [[SPAvatar alloc] initWithSide:44];
	[v addSubview:t];
	[v addSubview:a];
	NSMutableArray *c = [@[
		[t.leadingAnchor constraintEqualToAnchor:v.leadingAnchor constant:20],
		[t.centerYAnchor constraintEqualToAnchor:v.topAnchor constant:22],
		[a.trailingAnchor constraintEqualToAnchor:v.trailingAnchor constant:-22],
		[a.centerYAnchor constraintEqualToAnchor:v.topAnchor constant:22],
	] mutableCopy];
	if (seg != nil) {
		seg.translatesAutoresizingMaskIntoConstraints = NO;
		[v addSubview:seg];
		[c addObjectsFromArray:@[
			[seg.leadingAnchor constraintEqualToAnchor:v.leadingAnchor constant:20],
			[seg.trailingAnchor constraintEqualToAnchor:v.trailingAnchor constant:-20],
			[seg.topAnchor constraintEqualToAnchor:v.topAnchor constant:62],
			[seg.heightAnchor constraintEqualToConstant:32],
		]];
	}
	[NSLayoutConstraint activateConstraints:c];
	return v;
}

/* ================================================================== the app page (all95: Get.png / Downloading.png) */

/*
 * Measured on the owner's iPhone screenshots (the same 430-pt screen): icon 122 at x 20, name 24 bold (two lines, 27 apart)
 * 17 to its right, the developer 16 grey under it, the blue Get 76 x 32 on the icon's bottom line. A rule 22 under the
 * icon running to the screen's right edge, then the info strip -- columns 109 wide (wider when the text needs it), a hair
 * divider between them, scrolling sideways: RATINGS / AGE RATING / DEVELOPER / LANGUAGE / SIZE, each a 12-pt grey caps
 * label, a big 23-pt middle and a 13-pt line under it. Then the screenshots, 252 wide, 10 apart, also to the edge.
 */

/* 35412 -> "35K", 21400000 -> "21M", 1250 -> "1.2K" (cut, not rounded, as the App Store writes them) */
static NSString *
short_count(long long n)
{
	double v;
	NSString *unit;
	if (n >= 1000000) {
		v = n / 1e6;
		unit = @"M";
	} else if (n >= 1000) {
		v = n / 1e3;
		unit = @"K";
	} else {
		return [NSString stringWithFormat:@"%lld", n];
	}
	NSString *s = v >= 10 ? [NSString stringWithFormat:@"%.0f", floor(v)] : [NSString stringWithFormat:@"%.1f", floor(v * 10) / 10];
	if ([s hasSuffix:@".0"]) {
		s = [s substringToIndex:s.length - 2];
	}
	return [s stringByAppendingString:unit];
}

/* the size as the strip shows it: the number big, the unit under it ("1.2" / "GB"; decimal units, like the App Store) */
static NSArray<NSString *> *
size_parts(long long bytes)
{
	if (bytes <= 0) {
		return @[ @"--", @"MB" ];
	}
	if (bytes >= 1000000000LL) {
		return @[ [NSString stringWithFormat:@"%.1f", bytes / 1e9], @"GB" ];
	}
	return @[ [NSString stringWithFormat:@"%.1f", bytes / 1e6], @"MB" ];
}

/* five stars, 12.4 pt each, 2.6 apart, filled to the nearest half (4.6 -> four and a half) */
static UIView *
stars_view(double rating, UIColor *color)
{
	UIStackView *s = [UIStackView new];
	s.axis = UILayoutConstraintAxisHorizontal;
	s.spacing = 2.6;
	s.translatesAutoresizingMaskIntoConstraints = NO;
	UIImageSymbolConfiguration *cfg = [UIImageSymbolConfiguration configurationWithPointSize:11.5 weight:UIImageSymbolWeightRegular];
	double r = round(rating * 2) / 2;
	for (int i = 1; i <= 5; i++) {
		NSString *name = r >= i ? @"star.fill" : (r >= i - 0.5 ? @"star.leadinghalf.filled" : @"star");
		UIImageView *v = [[UIImageView alloc] initWithImage:[UIImage systemImageNamed:name withConfiguration:cfg]];
		v.tintColor = color;
		v.contentMode = UIViewContentModeScaleAspectFit;
		[v.widthAnchor constraintEqualToConstant:12.4].active = YES;
		[v.heightAnchor constraintEqualToConstant:12].active = YES;
		[s addArrangedSubview:v];
	}
	return s;
}

/* (all96) an SF Symbol for an App Store category, for the info strip's CATEGORY column (replaces Get.png's CHART). The
 * iTunes primaryGenreName is matched loosely so "Photo & Video", "Games", "Health & Fitness" etc. all land somewhere. */
static NSString *
category_symbol(NSString *cat)
{
	NSString *c = cat.lowercaseString ?: @"";
	NSDictionary<NSString *, NSString *> *map = @{
		@"photo": @"camera.fill", @"video": @"camera.fill", @"game": @"gamecontroller.fill",
		@"social": @"person.2.fill", @"entertainment": @"play.tv.fill", @"music": @"music.note",
		@"productivity": @"checkmark.circle.fill", @"utilit": @"wrench.and.screwdriver.fill",
		@"health": @"heart.fill", @"fitness": @"heart.fill", @"medical": @"cross.case.fill",
		@"education": @"graduationcap.fill", @"finance": @"dollarsign.circle.fill", @"travel": @"airplane",
		@"food": @"fork.knife", @"shopping": @"bag.fill", @"news": @"newspaper.fill", @"magazine": @"newspaper.fill",
		@"sport": @"sportscourt.fill", @"lifestyle": @"house.fill", @"weather": @"cloud.sun.fill",
		@"business": @"briefcase.fill", @"navigation": @"map.fill", @"reference": @"character.book.closed.fill",
		@"book": @"book.fill", @"developer": @"hammer.fill", @"graphic": @"paintbrush.fill", @"design": @"paintbrush.fill",
		@"sticker": @"face.smiling.fill",
	};
	for (NSString *k in map) {
		if ([c rangeOfString:k].location != NSNotFound) {
			return map[k];
		}
	}
	return @"square.grid.2x2.fill";
}

/* a category / developer glyph for an info-strip column: an SF Symbol centred, grey (the person-in-a-square, a camera, ...) */
static UIImageView *
strip_glyph(NSString *symbol, CGFloat point, CGFloat box)
{
	UIImageView *v = [[UIImageView alloc] initWithImage:[UIImage systemImageNamed:symbol
	    withConfiguration:[UIImageSymbolConfiguration configurationWithPointSize:point weight:UIImageSymbolWeightRegular]]];
	v.translatesAutoresizingMaskIntoConstraints = NO;
	v.tintColor = UIColor.secondaryLabelColor;
	v.contentMode = UIViewContentModeScaleAspectFit;
	[v.widthAnchor constraintEqualToConstant:box].active = YES;
	[v.heightAnchor constraintEqualToConstant:box].active = YES;
	return v;
}

/* V in a plain box, L / R in from its sides (the page's column runs edge to edge: the rule, the strip and the screenshots
 * reach the screen's right edge; the rest is 20 in) */
static UIView *
padded(UIView *v, CGFloat l, CGFloat r)
{
	UIView *box = [UIView new];
	box.translatesAutoresizingMaskIntoConstraints = NO;
	v.translatesAutoresizingMaskIntoConstraints = NO;
	[box addSubview:v];
	[NSLayoutConstraint activateConstraints:@[
		[v.topAnchor constraintEqualToAnchor:box.topAnchor],
		[v.bottomAnchor constraintEqualToAnchor:box.bottomAnchor],
		[v.leadingAnchor constraintEqualToAnchor:box.leadingAnchor constant:l],
		[v.trailingAnchor constraintEqualToAnchor:box.trailingAnchor constant:-r],
	]];
	return box;
}

@interface SPDetailVC : UIViewController
@property (strong) SPApp *app;
@end

/*
 * (owner 12-04: "the icons are meant to be not filled inside") the device row's iPhone / iPad outlines and the Information
 * rows' chevron, drawn as hairline-free strokes measured in reference 0.png / 11.png (3 px per point there):
 *   iPhone 10.4 x 17.3 outer, stroke 1.33, speaker bar 3.0 wide 2.2 under the top, home bar 4.2 wide 2.2 over the bottom;
 *   iPad   13.7 x 18.4 outer, stroke 1.33, home bar 5.3 wide 2.1 over the bottom, no top bar;
 *   chevron 13.3 x 7.3, stroke 1.33.  All grey (141,141,146 there = secondaryLabel on black).
 * drawRect: resolves the dynamic grey for light / dark.
 */
typedef NS_ENUM(NSInteger, SPGlyphKind) { SPGlyphPhone, SPGlyphPad, SPGlyphChevron };

/* a block as a gesture target (kept alive on its view through kTapHandlerKey) */
static char kTapHandlerKey;
@interface SPTapHandler : NSObject
@property (copy) void (^block)(void);
+ (instancetype)handlerWithBlock:(void (^)(void))block;
- (void)fire;
@end
@implementation SPTapHandler
+ (instancetype)handlerWithBlock:(void (^)(void))block
{
	SPTapHandler *h = [SPTapHandler new];
	h.block = block;
	return h;
}
- (void)fire
{
	if (self.block) {
		self.block();
	}
}
@end

@interface SPGlyph : UIView
@property SPGlyphKind kind;
+ (instancetype)glyph:(SPGlyphKind)kind;
@end

@implementation SPGlyph
+ (instancetype)glyph:(SPGlyphKind)kind
{
	CGSize sz = kind == SPGlyphPhone ? CGSizeMake(10.4, 17.3) : kind == SPGlyphPad ? CGSizeMake(13.7, 18.4) : CGSizeMake(13.3, 7.3);
	SPGlyph *g = [[SPGlyph alloc] initWithFrame:CGRectMake(0, 0, sz.width, sz.height)];
	g.kind = kind;
	g.opaque = NO;
	g.backgroundColor = UIColor.clearColor;
	g.contentMode = UIViewContentModeRedraw;
	g.translatesAutoresizingMaskIntoConstraints = NO;
	[NSLayoutConstraint activateConstraints:@[
		[g.widthAnchor constraintEqualToConstant:sz.width],
		[g.heightAnchor constraintEqualToConstant:sz.height],
	]];
	return g;
}

- (void)traitCollectionDidChange:(UITraitCollection *)previous
{
	[super traitCollectionDidChange:previous];
	[self setNeedsDisplay];
}

static void
glyph_bar(CGFloat cx, CGFloat cy, CGFloat w)
{
	UIBezierPath *p = [UIBezierPath bezierPath];
	p.lineWidth = 0.75;
	p.lineCapStyle = kCGLineCapRound;
	[p moveToPoint:CGPointMake(cx - w / 2 + 0.375, cy)];
	[p addLineToPoint:CGPointMake(cx + w / 2 - 0.375, cy)];
	[p stroke];
}

- (void)drawRect:(CGRect)rect
{
	const CGFloat lw = 1.33;
	CGRect b = self.bounds;
	[UIColor.secondaryLabelColor setStroke];
	if (self.kind == SPGlyphChevron) {
		UIBezierPath *p = [UIBezierPath bezierPath];
		p.lineWidth = lw;
		p.lineCapStyle = kCGLineCapRound;
		p.lineJoinStyle = kCGLineJoinRound;
		[p moveToPoint:CGPointMake(lw / 2, lw / 2)];
		[p addLineToPoint:CGPointMake(b.size.width / 2, b.size.height - lw / 2)];
		[p addLineToPoint:CGPointMake(b.size.width - lw / 2, lw / 2)];
		[p stroke];
		return;
	}
	BOOL pad = self.kind == SPGlyphPad;
	UIBezierPath *body = [UIBezierPath bezierPathWithRoundedRect:CGRectInset(b, lw / 2, lw / 2) cornerRadius:pad ? 1.7 : 1.9];
	body.lineWidth = lw;
	[body stroke];
	if (!pad) {
		glyph_bar(b.size.width / 2, 2.2, 3.0);
	}
	glyph_bar(b.size.width / 2, b.size.height - (pad ? 2.1 : 2.2), pad ? 5.3 : 4.2);
}
@end

@implementation SPDetailVC {
	NSLayoutConstraint *_shotsHeight;
	NSMutableArray<NSLayoutConstraint *> *_shotWidths;
	NSMutableArray<UIImageView *> *_shotViews;
	CGFloat _shotRowH;
	BOOL _shotsSized;
	UILabel *_iapLabel;
	UILabel *_infoIAP, *_infoCopyright;      /* (12-04) Information rows filled when the public page answers */
}

- (void)dealloc
{
	[[NSNotificationCenter defaultCenter] removeObserver:self];
}

/* "In-App Purchases" beside Get: when the app has them (iap_want; may arrive after the page opened) and is not installed */
- (void)iapChanged
{
	iap_want_page(self.app);
	_iapLabel.hidden = !(self.app.hasIAP && installed_version(self.app.bundleID) == nil);
	NSNumber *k = self.app.trackId > 0 ? iap_known(self.app.trackId) : nil;
	_infoIAP.text = k == nil ? @"" : (k.boolValue ? @"Yes" : @"No");
	NSString *c = self.app.trackId > 0 ? iap_copyright(self.app.trackId) : nil;
	_infoCopyright.text = c ?: @"";
}

- (void)viewWillAppear:(BOOL)animated
{
	[super viewWillAppear:animated];
	[self.navigationController setNavigationBarHidden:NO animated:animated];      /* (the pages draw their own top) */
}

- (UILabel *)label:(NSString *)t size:(CGFloat)s weight:(UIFontWeight)w color:(UIColor *)c
{
	UILabel *l = [UILabel new];
	l.translatesAutoresizingMaskIntoConstraints = NO;
	l.text = t;
	l.font = [UIFont systemFontOfSize:s weight:w];
	l.textColor = c;
	l.numberOfLines = 0;
	return l;
}


- (UIView *)separator
{
	UIView *s = [UIView new];
	s.translatesAutoresizingMaskIntoConstraints = NO;
	s.backgroundColor = UIColor.separatorColor;
	[s.heightAnchor constraintEqualToConstant:0.5].active = YES;
	return s;
}

/*
 * (owner 12-04, measured in reference 0.png, points) the row under the screenshots: outline glyphs (SPGlyph, not the
 * filled SF symbols), then "iPhone, iPad" in grey. No chevron / dropdown (owner). Box = the iPad's 18.4 height:
 * iPhone x 23.3 (0.4 down), iPad x 49.3, the text's ink at x 76 (13 after the last glyph), its baseline 15.0 under the
 * box top, ~13 pt regular. The page puts it 10.6 under the screenshots and the rule 23.3 under it (viewDidLoad).
 */
- (UIView *)deviceRow
{
	UIView *box = [UIView new];
	box.translatesAutoresizingMaskIntoConstraints = NO;
	NSMutableArray<NSLayoutConstraint *> *c = [NSMutableArray arrayWithObject:[box.heightAnchor constraintEqualToConstant:18.4]];
	BOOL phone = self.app.forIPhone || !self.app.forIPad;
	UIView *last = nil;
	if (phone) {
		SPGlyph *g = [SPGlyph glyph:SPGlyphPhone];
		[box addSubview:g];
		[c addObject:[g.leadingAnchor constraintEqualToAnchor:box.leadingAnchor constant:23.3]];
		[c addObject:[g.topAnchor constraintEqualToAnchor:box.topAnchor constant:0.4]];
		last = g;
	}
	if (self.app.forIPad) {
		SPGlyph *g = [SPGlyph glyph:SPGlyphPad];
		[box addSubview:g];
		[c addObject:last != nil ? [g.leadingAnchor constraintEqualToAnchor:last.trailingAnchor constant:15.6]
		                         : [g.leadingAnchor constraintEqualToAnchor:box.leadingAnchor constant:23.3]];
		[c addObject:[g.topAnchor constraintEqualToAnchor:box.topAnchor]];
		last = g;
	}
	NSString *text = phone && self.app.forIPad ? @"iPhone, iPad" : (phone ? @"iPhone" : @"iPad");
	UILabel *t = [self label:text size:13 weight:UIFontWeightRegular color:UIColor.secondaryLabelColor];
	t.numberOfLines = 1;
	t.translatesAutoresizingMaskIntoConstraints = NO;
	[box addSubview:t];
	[c addObjectsFromArray:@[
		[t.leadingAnchor constraintEqualToAnchor:last.trailingAnchor constant:12.3],      /* (+0.7 side bearing = 13 to the ink) */
		[t.trailingAnchor constraintLessThanOrEqualToAnchor:box.trailingAnchor constant:-20],
		[t.firstBaselineAnchor constraintEqualToAnchor:box.topAnchor constant:15.0],
	]];
	[NSLayoutConstraint activateConstraints:c];
	return box;
}

/* (12-04, 11.png) the Information section's values */
- (NSString *)compatibilityValue
{
	NSString *os = self.app.minimumOS;
	BOOL fits = os.length == 0 || [os compare:UIDevice.currentDevice.systemVersion options:NSNumericSearch] != NSOrderedDescending;
	if (!self.app.forIPhone && self.app.forIPad) {
		return @"iPad only";
	}
	return fits ? @"Works on this iPhone" : [NSString stringWithFormat:@"Requires iOS %@", os];
}

- (NSAttributedString *)compatibilityDetail
{
	NSMutableAttributedString *s = [NSMutableAttributedString new];
	NSString *os = self.app.minimumOS.length > 0 ? self.app.minimumOS : nil;
	NSArray *devices = self.app.forIPad ? (self.app.forIPhone ? @[ @"iPhone", @"iPad" ] : @[ @"iPad" ]) : @[ @"iPhone" ];
	for (NSString *d in devices) {
		if (s.length > 0) {
			[s appendAttributedString:[[NSAttributedString alloc] initWithString:@"\n"]];
		}
		[s appendAttributedString:[[NSAttributedString alloc] initWithString:[d stringByAppendingString:@"\n"] attributes:@{
			NSFontAttributeName: [UIFont systemFontOfSize:15], NSForegroundColorAttributeName: UIColor.labelColor }]];
		NSString *req = os ? [NSString stringWithFormat:@"Requires %@ %@ or later.", [d isEqualToString:@"iPad"] ? @"iPadOS" : @"iOS", os]
		                   : @"Works on this device.";
		[s appendAttributedString:[[NSAttributedString alloc] initWithString:req attributes:@{
			NSFontAttributeName: [UIFont systemFontOfSize:15], NSForegroundColorAttributeName: UIColor.secondaryLabelColor }]];
	}
	return s;
}

/* "English", "English and 12 more" (English first when the app has it); the full list for the expanded row */
- (NSArray<NSString *> *)languageNames
{
	NSLocale *en = [NSLocale localeWithLocaleIdentifier:@"en_US"];
	NSMutableArray<NSString *> *names = [NSMutableArray array];
	for (NSString *code in self.app.languages) {
		NSString *n = [en localizedStringForLanguageCode:code.lowercaseString] ?: code;
		if (![names containsObject:n]) {
			[names addObject:n];
		}
	}
	if ([names containsObject:@"English"]) {
		[names removeObject:@"English"];
		[names insertObject:@"English" atIndex:0];
	}
	return names;
}

/* a game's own genre ("Action"): Apple's page shows it instead of "Games" (6014); other apps: the primary genre */
- (NSString *)categoryValue
{
	if (self.app.primaryGenreId == 6014) {
		for (NSString *g in self.app.genres) {
			if (![g isEqualToString:self.app.category] && ![g isEqualToString:@"Games"]) {
				return g;
			}
		}
	}
	return self.app.category.length > 0 ? self.app.category.capitalizedString : @"--";
}

/*
 * one Information row, 11.png: 49.7 tall with its line (the line is the row's bottom pixel), the grey key on the left,
 * the value on the right; with a DETAIL, a grey chevron 13.3 x 7.3 at the right edge (value 9.3 before it) and a tap
 * shows the detail under the row (the chevron goes, like Apple's). Returns the row's own view; VALUE_OUT = its value label.
 */
- (UIView *)infoRow:(NSString *)k value:(NSString *)v detail:(NSAttributedString *)detail valueLabel:(UILabel **)valueOut
{
	CGFloat hair = 1.0 / (UIScreen.mainScreen.scale > 0 ? UIScreen.mainScreen.scale : 3);
	UIStackView *stack = [UIStackView new];
	stack.axis = UILayoutConstraintAxisVertical;
	stack.translatesAutoresizingMaskIntoConstraints = NO;
	UIView *head = [UIView new];
	head.translatesAutoresizingMaskIntoConstraints = NO;
	UILabel *kl = [self label:k size:15 weight:UIFontWeightRegular color:UIColor.secondaryLabelColor];
	UILabel *vl = [self label:v size:15 weight:UIFontWeightRegular color:UIColor.labelColor];
	kl.numberOfLines = 1;
	vl.numberOfLines = 1;
	vl.textAlignment = NSTextAlignmentRight;
	vl.lineBreakMode = NSLineBreakByTruncatingTail;
	kl.translatesAutoresizingMaskIntoConstraints = NO;
	vl.translatesAutoresizingMaskIntoConstraints = NO;
	[kl setContentHuggingPriority:UILayoutPriorityRequired forAxis:UILayoutConstraintAxisHorizontal];
	[kl setContentCompressionResistancePriority:UILayoutPriorityRequired forAxis:UILayoutConstraintAxisHorizontal];
	[head addSubview:kl];
	[head addSubview:vl];
	NSMutableArray<NSLayoutConstraint *> *c = [NSMutableArray arrayWithArray:@[
		[head.heightAnchor constraintEqualToConstant:49.7 - hair],
		[kl.leadingAnchor constraintEqualToAnchor:head.leadingAnchor],
		[kl.centerYAnchor constraintEqualToAnchor:head.centerYAnchor],
		[vl.centerYAnchor constraintEqualToAnchor:head.centerYAnchor],
		[vl.leadingAnchor constraintGreaterThanOrEqualToAnchor:kl.trailingAnchor constant:16],
	]];
	SPGlyph *chev = nil;
	if (detail.length > 0) {
		chev = [SPGlyph glyph:SPGlyphChevron];
		[head addSubview:chev];
		[c addObjectsFromArray:@[
			[chev.trailingAnchor constraintEqualToAnchor:head.trailingAnchor constant:-1.6],
			[chev.centerYAnchor constraintEqualToAnchor:head.centerYAnchor constant:0.5],
			[vl.trailingAnchor constraintEqualToAnchor:chev.leadingAnchor constant:-9.3],
		]];
	} else {
		[c addObject:[vl.trailingAnchor constraintEqualToAnchor:head.trailingAnchor]];
	}
	[stack addArrangedSubview:head];
	if (chev != nil) {
		UILabel *dl = [self label:@"" size:15 weight:UIFontWeightRegular color:UIColor.secondaryLabelColor];
		dl.attributedText = detail;
		dl.numberOfLines = 0;
		dl.hidden = YES;
		UIView *dbox = padded(dl, 0, 0);
		dbox.hidden = YES;
		[c addObject:[dl.bottomAnchor constraintEqualToAnchor:dbox.bottomAnchor]];
		[stack addArrangedSubview:dbox];
		UIView *pad = [UIView new];
		pad.translatesAutoresizingMaskIntoConstraints = NO;
		[c addObject:[pad.heightAnchor constraintEqualToConstant:14]];
		pad.hidden = YES;
		[stack addArrangedSubview:pad];
		__weak UIView *wchev = chev, *wdbox = dbox, *wpad = pad;
		__weak UILabel *wdl = dl;
		SPTapHandler *tap = [SPTapHandler handlerWithBlock:^{
			if (wdbox.hidden) {
				wchev.hidden = YES;
				wdl.hidden = NO;
				wdbox.hidden = NO;
				wpad.hidden = NO;
			}
		}];
		[head addGestureRecognizer:[[UITapGestureRecognizer alloc] initWithTarget:tap action:@selector(fire)]];
		objc_setAssociatedObject(head, &kTapHandlerKey, tap, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
	}
	UIView *line = [UIView new];
	line.translatesAutoresizingMaskIntoConstraints = NO;
	line.backgroundColor = UIColor.separatorColor;
	[c addObject:[line.heightAnchor constraintEqualToConstant:hair]];
	[stack addArrangedSubview:line];
	[NSLayoutConstraint activateConstraints:c];
	if (valueOut != NULL) {
		*valueOut = vl;
	}
	return stack;
}

/* the top: icon, name, developer, Get (and "In-App Purchases" beside it when known) */
- (UIView *)header
{
	SPApp *a = self.app;
	UIView *head = [UIView new];
	head.translatesAutoresizingMaskIntoConstraints = NO;
	UIImageView *icon = icon_view(122);
	load_image(a.iconURL, icon);
	UILabel *name = make_label(24, UIFontWeightBold, UIColor.labelColor, 2);
	NSMutableParagraphStyle *ps = [NSMutableParagraphStyle new];
	ps.minimumLineHeight = ps.maximumLineHeight = 27;
	ps.lineBreakMode = NSLineBreakByTruncatingTail;
	name.attributedText = [[NSAttributedString alloc] initWithString:wrap18(a.name)
	    attributes:@{ NSFontAttributeName: name.font, NSForegroundColorAttributeName: UIColor.labelColor, NSParagraphStyleAttributeName: ps }];
	/* (Apple's pages show the app's tagline here, else its developer; the public catalog has no taglines, and our
	 * subtitle for Apple apps is only the genre -- so the developer, as on Get.png) */
	UILabel *sub = make_label(16, UIFontWeightRegular, UIColor.secondaryLabelColor, 1);
	BOOL apple = [a.source isEqualToString:@"apple"];
	sub.text = (!apple && a.subtitle.length > 0) ? a.subtitle : a.developer;
	SPGetButton *get = [[SPGetButton alloc] initProminent:YES];
	get.app = a;
	[get update];
	UILabel *iap = make_label(10, UIFontWeightRegular, UIColor.secondaryLabelColor, 2);
	NSMutableParagraphStyle *ips = [NSMutableParagraphStyle new];
	ips.minimumLineHeight = ips.maximumLineHeight = 10;
	iap.attributedText = [[NSAttributedString alloc] initWithString:@"In-App\nPurchases"
	    attributes:@{ NSFontAttributeName: iap.font, NSForegroundColorAttributeName: UIColor.secondaryLabelColor, NSParagraphStyleAttributeName: ips }];
	_iapLabel = iap;
	[self iapChanged];
	[[NSNotificationCenter defaultCenter] addObserver:self selector:@selector(iapChanged) name:kCatalogChanged object:nil];
	for (UIView *v in @[ icon, name, sub, get, iap ]) {
		[head addSubview:v];
	}
	[NSLayoutConstraint activateConstraints:@[
		[icon.topAnchor constraintEqualToAnchor:head.topAnchor],
		[icon.leadingAnchor constraintEqualToAnchor:head.leadingAnchor],
		[icon.bottomAnchor constraintEqualToAnchor:head.bottomAnchor],
		[name.firstBaselineAnchor constraintEqualToAnchor:icon.topAnchor constant:22.2],
		[name.leadingAnchor constraintEqualToAnchor:icon.trailingAnchor constant:17],
		[name.trailingAnchor constraintLessThanOrEqualToAnchor:head.trailingAnchor],
		[sub.firstBaselineAnchor constraintEqualToAnchor:name.lastBaselineAnchor constant:23.5],
		[sub.leadingAnchor constraintEqualToAnchor:name.leadingAnchor],
		[sub.trailingAnchor constraintLessThanOrEqualToAnchor:head.trailingAnchor],
		[get.leadingAnchor constraintEqualToAnchor:name.leadingAnchor],
		[get.bottomAnchor constraintEqualToAnchor:icon.bottomAnchor],
		[iap.leadingAnchor constraintEqualToAnchor:get.trailingAnchor constant:7],
		[iap.centerYAnchor constraintEqualToAnchor:get.centerYAnchor],
	]];
	return head;
}

/*
 * The info strip. Positions from the rule above it (Get.png): caps label baseline 25, the big middle's baseline 58.2
 * (a picture's centre 48), the line under it at baseline 81.1 (the stars' centre 76.6), dividers from 28.5 to 68.5.
 */
- (UIView *)infoStrip
{
	SPApp *a = self.app;
	UIScrollView *sv = [UIScrollView new];
	sv.translatesAutoresizingMaskIntoConstraints = NO;
	sv.showsHorizontalScrollIndicator = NO;
	sv.alwaysBounceHorizontal = YES;
	[sv.heightAnchor constraintEqualToConstant:96].active = YES;
	UIView *content = [UIView new];
	content.translatesAutoresizingMaskIntoConstraints = NO;
	[sv addSubview:content];
	UIColor *grey = UIColor.systemGrayColor;

	NSMutableArray<NSArray *> *cols = [NSMutableArray array];
	/* (all96) an app from a repo source has no ratings, age rating or languages: DEVELOPER / VERSION / SIZE only */
	BOOL apple = [a.source isEqualToString:@"apple"];
	BOOL rated = a.ratingCount > 0;
	if (apple) {
		[cols addObject:@[ rated ? [NSString stringWithFormat:@"%@ %@", short_count(a.ratingCount), a.ratingCount == 1 ? @"RATING" : @"RATINGS"] : @"RATINGS",
			rated ? [NSString stringWithFormat:@"%.1f", a.rating] : @"--", stars_view(rated ? a.rating : 0, grey) ]];
		[cols addObject:@[ @"AGE RATING", a.ageRating.length > 0 ? a.ageRating : @"4+", @"In-App Controls" ]];
		/* (all96, owner) CATEGORY (replaces Get.png's CHART): the category's icon + its name */
		NSString *catName = a.category.length > 0 ? a.category : @"App";
		[cols addObject:@[ @"CATEGORY", strip_glyph(category_symbol(a.category), 25, 33), catName ]];
	}
	/* the developer glyph: a person in a square, enlarged (owner 12-02: the old 24-pt one looked too small) */
	UIImageView *dev = strip_glyph(@"person.crop.square", 30, 34);
	[cols addObject:@[ @"DEVELOPER", dev, a.developer.length > 0 ? a.developer : @"--" ]];
	if (apple) {
		NSArray<NSString *> *langs = a.languages ?: @[];
		NSString *lang = [langs containsObject:@"EN"] || langs.count == 0 ? @"EN" : langs.firstObject;
		NSString *langLine = langs.count > 1 ? [NSString stringWithFormat:@"+ %lu More", (unsigned long)(langs.count - 1)] :
		    ([[NSLocale localeWithLocaleIdentifier:@"en_US"] localizedStringForLanguageCode:lang.lowercaseString] ?: @"English");
		[cols addObject:@[ @"LANGUAGE", lang, langLine ]];
	} else {
		NSString *repo = [SPCatalog shared].sourceNames[a.source] ?: [NSURL URLWithString:a.source].host ?: @"Source";
		[cols addObject:@[ @"VERSION", a.version.length > 0 ? a.version : @"--", repo ]];
	}
	NSArray<NSString *> *size = size_parts(a.size);
	[cols addObject:@[ @"SIZE", size[0], size[1] ]];

	NSMutableArray<NSLayoutConstraint *> *c = [NSMutableArray array];
	CGFloat x = 20, hair = 1.0 / UIScreen.mainScreen.scale;
	for (NSUInteger i = 0; i < cols.count; i++) {
		NSArray *col = cols[i];
		UILabel *top = make_label(12, UIFontWeightSemibold, UIColor.systemGray2Color, 1);
		top.text = col[0];
		UIView *mid = col[1], *low = col[2];
		BOOL midText = [col[1] isKindOfClass:[NSString class]], lowText = [col[2] isKindOfClass:[NSString class]];
		if (midText) {
			UILabel *m = make_label(23, UIFontWeightSemibold, grey, 1);
			m.text = col[1];
			mid = m;
		}
		if (lowText) {
			UILabel *l = make_label(13, UIFontWeightRegular, grey, 1);
			l.text = col[2];
			l.lineBreakMode = NSLineBreakByTruncatingTail;
			low = l;
		}
		CGFloat lw = lowText ? MIN(((UILabel *)low).intrinsicContentSize.width, 150) : [low systemLayoutSizeFittingSize:UILayoutFittingCompressedSize].width;
		CGFloat mw = midText ? ((UILabel *)mid).intrinsicContentSize.width : 27;
		CGFloat w = MAX(MAX(top.intrinsicContentSize.width, mw), lw);
		CGFloat colW = MAX(109, ceil(w) + 18);
		CGFloat centre = x + colW / 2 - (i == 0 ? 3.7 : 0);       /* (the first column sits 3.7 left of its middle on Get.png) */
		for (UIView *v in @[ top, mid, low ]) {
			v.translatesAutoresizingMaskIntoConstraints = NO;
			[content addSubview:v];
			[c addObject:[v.centerXAnchor constraintEqualToAnchor:content.leadingAnchor constant:centre]];
		}
		[c addObject:[top.firstBaselineAnchor constraintEqualToAnchor:content.topAnchor constant:25]];
		[c addObject:midText ? [mid.firstBaselineAnchor constraintEqualToAnchor:content.topAnchor constant:58.2] :
		    [mid.centerYAnchor constraintEqualToAnchor:content.topAnchor constant:48]];
		[c addObject:lowText ? [low.firstBaselineAnchor constraintEqualToAnchor:content.topAnchor constant:81.1] :
		    [low.centerYAnchor constraintEqualToAnchor:content.topAnchor constant:76.6]];
		if (lowText) {
			[c addObject:[low.widthAnchor constraintLessThanOrEqualToConstant:colW - 18]];
		}
		if (i > 0) {
			UIView *d = [UIView new];
			d.translatesAutoresizingMaskIntoConstraints = NO;
			d.backgroundColor = UIColor.separatorColor;
			[content addSubview:d];
			[c addObjectsFromArray:@[
				[d.leadingAnchor constraintEqualToAnchor:content.leadingAnchor constant:x],
				[d.widthAnchor constraintEqualToConstant:hair],
				[d.topAnchor constraintEqualToAnchor:content.topAnchor constant:28.5],
				[d.heightAnchor constraintEqualToConstant:40],
			]];
		}
		x += colW;
	}
	[c addObjectsFromArray:@[
		[content.topAnchor constraintEqualToAnchor:sv.contentLayoutGuide.topAnchor],
		[content.bottomAnchor constraintEqualToAnchor:sv.contentLayoutGuide.bottomAnchor],
		[content.leadingAnchor constraintEqualToAnchor:sv.contentLayoutGuide.leadingAnchor],
		[content.trailingAnchor constraintEqualToAnchor:sv.contentLayoutGuide.trailingAnchor],
		[content.heightAnchor constraintEqualToAnchor:sv.frameLayoutGuide.heightAnchor],
		[content.widthAnchor constraintEqualToConstant:x + 20],
	]];
	[NSLayoutConstraint activateConstraints:c];
	return sv;
}

/*
 * The screenshots. Apple shows them all at ONE row height; each tile's width is that height times its own picture's
 * aspect, so nothing is cropped or stretched. The row height comes from the FIRST screenshot (index 0), not whichever
 * downloads first: a portrait primary (as most apps are) is sized so it reads 252 pt wide (Get.png), a landscape
 * primary is given a shorter height. Each tile's width is set from its own aspect as it loads.
 */
- (UIView *)screenshots
{
	UIScrollView *shots = [UIScrollView new];
	shots.showsHorizontalScrollIndicator = NO;
	shots.translatesAutoresizingMaskIntoConstraints = NO;
	shots.decelerationRate = UIScrollViewDecelerationRateFast;
	_shotsHeight = [shots.heightAnchor constraintEqualToConstant:546];       /* (the tall portrait row; #0 confirms it) */
	_shotsHeight.active = YES;
	_shotWidths = [NSMutableArray array];
	_shotViews = [NSMutableArray array];
	UIStackView *row = [UIStackView new];
	row.axis = UILayoutConstraintAxisHorizontal;
	row.spacing = 10;
	row.translatesAutoresizingMaskIntoConstraints = NO;
	[shots addSubview:row];
	[NSLayoutConstraint activateConstraints:@[
		[row.topAnchor constraintEqualToAnchor:shots.contentLayoutGuide.topAnchor],
		[row.bottomAnchor constraintEqualToAnchor:shots.contentLayoutGuide.bottomAnchor],
		[row.leadingAnchor constraintEqualToAnchor:shots.contentLayoutGuide.leadingAnchor constant:20],
		[row.trailingAnchor constraintEqualToAnchor:shots.contentLayoutGuide.trailingAnchor constant:-20],
		[row.heightAnchor constraintEqualToAnchor:shots.frameLayoutGuide.heightAnchor],
	]];
	__weak SPDetailVC *ws = self;
	NSUInteger idx = 0;
	for (NSURL *u in self.app.screenshots) {
		UIImageView *s = [UIImageView new];
		s.contentMode = UIViewContentModeScaleAspectFill;
		s.clipsToBounds = YES;
		s.layer.cornerRadius = 24;
		s.layer.cornerCurve = kCACornerCurveContinuous;
		s.layer.borderWidth = 0.5;
		s.layer.borderColor = [UIColor.separatorColor colorWithAlphaComponent:0.4].CGColor;
		s.backgroundColor = UIColor.secondarySystemFillColor;
		NSLayoutConstraint *w = [s.widthAnchor constraintEqualToConstant:252];
		w.active = YES;
		[_shotWidths addObject:w];
		[_shotViews addObject:s];
		[row addArrangedSubview:s];
		NSUInteger i = idx++;
		fetch_image(u, ^(UIImage *img) {
			s.image = img;
			[ws sizeShots:img index:i];
		});
	}
	return shots;
}

/* the common row height, derived once from screenshot #0; then every loaded tile gets its own width = height x aspect */
- (void)sizeShots:(UIImage *)img index:(NSUInteger)i
{
	CGFloat aspect = (img.size.width > 0 && img.size.height > 0) ? img.size.width / img.size.height : 0;
	if (aspect <= 0) {
		return;
	}
	if (i == 0 && !_shotsSized) {
		_shotsSized = YES;
		/* (owner 12-02) one TALL height for every app -- 546 pt, the 6.9" portrait height on Get.png -- and each tile's
		 * width follows its own aspect, so a 5.5" app's shots are as tall as a 6.9" app's, just a touch wider. A
		 * landscape primary (rare) gets a shorter row so it is not enormous. */
		_shotRowH = aspect < 1 ? 546 : 300;
		if (aspect >= 1) {
			/* (owner 12-04, reference 9.PNG, Minecraft) a landscape primary is as wide as the page minus 20 pt each side
			 * (388 of 430 there, the next one peeking 10 pt after it) and as tall as its aspect gives (180 there),
			 * corners ~11 pt. It was a fixed 300-pt row before = a 650-pt tile running off the screen. */
			CGFloat page = self.view.bounds.size.width > 0 ? self.view.bounds.size.width : UIScreen.mainScreen.bounds.size.width;
			_shotRowH = floor((page - 40) / aspect);
			for (UIImageView *v in _shotViews) {
				v.layer.cornerRadius = 11;
			}
		}
		_shotsHeight.constant = _shotRowH;
		/* tiles that downloaded before #0 did: size each from its own picture now */
		for (NSUInteger k = 0; k < _shotViews.count; k++) {
			UIImage *im = _shotViews[k].image;
			if (im != nil && im.size.width > 0 && im.size.height > 0) {
				_shotWidths[k].constant = ceil(_shotRowH * im.size.width / im.size.height);
			}
		}
	}
	if (_shotRowH > 0 && i < _shotViews.count) {
		_shotWidths[i].constant = ceil(_shotRowH * aspect);   /* each tile its own width -> no crop, no stretch */
	}
}

- (void)share
{
	NSURL *u = self.app.trackId > 0 ? [NSURL URLWithString:[NSString stringWithFormat:@"https://apps.apple.com/%@/app/id%lld", kStoreCountry, self.app.trackId]] :
	    self.app.downloadURL;
	UIActivityViewController *a = [[UIActivityViewController alloc] initWithActivityItems:u != nil ? @[ u ] : @[ self.app.name ?: @"" ]
	    applicationActivities:nil];
	[self presentViewController:a animated:YES completion:nil];
}

- (void)viewDidLoad
{
	[super viewDidLoad];
	self.view.backgroundColor = UIColor.systemBackgroundColor;
	self.navigationItem.largeTitleDisplayMode = UINavigationItemLargeTitleDisplayModeNever;
	self.navigationItem.rightBarButtonItem = [[UIBarButtonItem alloc] initWithImage:[UIImage systemImageNamed:@"square.and.arrow.up"]
	    style:UIBarButtonItemStylePlain target:self action:@selector(share)];
	UIScrollView *scroll = [UIScrollView new];
	scroll.translatesAutoresizingMaskIntoConstraints = NO;
	[self.view addSubview:scroll];
	UIStackView *col = [UIStackView new];
	col.axis = UILayoutConstraintAxisVertical;
	col.spacing = 18;
	col.translatesAutoresizingMaskIntoConstraints = NO;
	[scroll addSubview:col];
	[NSLayoutConstraint activateConstraints:@[
		[scroll.topAnchor constraintEqualToAnchor:self.view.topAnchor],
		[scroll.bottomAnchor constraintEqualToAnchor:self.view.bottomAnchor],
		[scroll.leadingAnchor constraintEqualToAnchor:self.view.leadingAnchor],
		[scroll.trailingAnchor constraintEqualToAnchor:self.view.trailingAnchor],
		[col.topAnchor constraintEqualToAnchor:scroll.contentLayoutGuide.topAnchor constant:12],
		[col.bottomAnchor constraintEqualToAnchor:scroll.contentLayoutGuide.bottomAnchor constant:-30],
		[col.leadingAnchor constraintEqualToAnchor:scroll.frameLayoutGuide.leadingAnchor],
		[col.trailingAnchor constraintEqualToAnchor:scroll.frameLayoutGuide.trailingAnchor],
	]];

	UIView *head = padded([self header], 20, 20);
	[col addArrangedSubview:head];
	[col setCustomSpacing:22 afterView:head];
	UIView *rule = padded([self separator], 20, 0);
	[col addArrangedSubview:rule];
	[col setCustomSpacing:0 afterView:rule];
	UIView *strip = [self infoStrip];
	[col addArrangedSubview:strip];
	[col setCustomSpacing:18 afterView:strip];

	/* screenshots */
	if (self.app.screenshots.count > 0) {
		UIView *shots = [self screenshots];
		[col addArrangedSubview:shots];
		[col setCustomSpacing:10.6 afterView:shots];
	}
	/* (12-04, measured in 0.png) the device row 10.6 under the screenshots, the rule 23.3 under it, the description's
	 * first line (ascender ink 22 under the rule) 18.5 after */
	UIView *devices = [self deviceRow];
	[col addArrangedSubview:devices];
	[col setCustomSpacing:23.3 afterView:devices];
	UIView *devRule = padded([self separator], 20, 20);
	[col addArrangedSubview:devRule];
	[col setCustomSpacing:18.5 afterView:devRule];

	/* description */
	if (self.app.summary.length > 0) {
		[col addArrangedSubview:padded([self label:self.app.summary size:15 weight:UIFontWeightRegular color:UIColor.labelColor], 20, 20)];
		[col addArrangedSubview:padded([self separator], 20, 20)];
	}

	/* information */
	NSString *size = self.app.size > 0 ? [NSByteCountFormatter stringFromByteCount:self.app.size countStyle:NSByteCountFormatterCountStyleFile] : @"--";
	/*
	 * (owner 12-04, reference 11.png) rows 49.7 apart, each ending in its hairline, no gaps; the title's baseline 8.6
	 * over the first row. Apple apps: Provider, Size, Category, Compatibility, Languages, Age Rating, In-App Purchases,
	 * Copyright (the last two from the app's public page: iap_want_page / iapChanged). Repo apps have no such data:
	 * Provider, Size, Category, Compatibility, Age Rating, Version, Source.
	 */
	UIView *title = padded([self label:@"Information" size:22 weight:UIFontWeightBold color:UIColor.labelColor], 20, 20);
	[col addArrangedSubview:title];
	[col setCustomSpacing:3.3 afterView:title];
	BOOL apple = [self.app.source isEqualToString:@"apple"];
	UIStackView *rows = [UIStackView new];
	rows.axis = UILayoutConstraintAxisVertical;
	rows.translatesAutoresizingMaskIntoConstraints = NO;
	NSString *provider = self.app.seller.length > 0 ? self.app.seller : (self.app.developer.length ? self.app.developer : @"--");
	[rows addArrangedSubview:[self infoRow:@"Provider" value:provider detail:nil valueLabel:NULL]];
	[rows addArrangedSubview:[self infoRow:@"Size" value:size detail:nil valueLabel:NULL]];
	[rows addArrangedSubview:[self infoRow:@"Category" value:[self categoryValue] detail:nil valueLabel:NULL]];
	[rows addArrangedSubview:[self infoRow:@"Compatibility" value:[self compatibilityValue] detail:[self compatibilityDetail] valueLabel:NULL]];
	NSAttributedString *(^grey)(NSString *) = ^NSAttributedString *(NSString *t) {
		return [[NSAttributedString alloc] initWithString:t attributes:@{
			NSFontAttributeName: [UIFont systemFontOfSize:15], NSForegroundColorAttributeName: UIColor.secondaryLabelColor }];
	};
	if (apple) {
		NSArray<NSString *> *langs = [self languageNames];
		NSString *lv = langs.count == 0 ? @"--" : (langs.count == 1 ? langs[0] :
		    [NSString stringWithFormat:@"%@ and %lu more", langs[0], (unsigned long)(langs.count - 1)]);
		[rows addArrangedSubview:[self infoRow:@"Languages" value:lv
		    detail:langs.count > 1 ? grey([langs componentsJoinedByString:@", "]) : nil valueLabel:NULL]];
	}
	NSString *age = self.app.ageRating.length ? self.app.ageRating : @"--";
	[rows addArrangedSubview:[self infoRow:@"Age Rating" value:age
	    detail:self.app.advisories.count > 0 ? grey([self.app.advisories componentsJoinedByString:@"\n"]) : nil valueLabel:NULL]];
	if (apple) {
		UILabel *v = nil;
		[rows addArrangedSubview:[self infoRow:@"In-App Purchases" value:@"" detail:nil valueLabel:&v]];
		_infoIAP = v;
		[rows addArrangedSubview:[self infoRow:@"Copyright" value:@"" detail:nil valueLabel:&v]];
		_infoCopyright = v;
		[self iapChanged];      /* (fills both when known; asks the public page otherwise) */
	} else {
		NSString *src = [SPCatalog shared].sourceNames[self.app.source] ?: [NSURL URLWithString:self.app.source].host ?: @"--";
		[rows addArrangedSubview:[self infoRow:@"Version" value:self.app.version.length ? self.app.version : @"--" detail:nil valueLabel:NULL]];
		[rows addArrangedSubview:[self infoRow:@"Source" value:src detail:nil valueLabel:NULL]];
	}
	[col addArrangedSubview:padded(rows, 20, 20)];
}
@end

/* ================================================================== a chart row (Games.png) */

/* icon 62, rank, name (2 lines) over a grey line, the button on the right ("In-App Purchases" under it when known) */
@interface SPRankCell : UITableViewCell
- (void)show:(SPApp *)a rank:(NSInteger)rank;
@end

@implementation SPRankCell {
	UIImageView *_icon;
	UILabel *_rank, *_name, *_sub, *_iap;
	SPGetButton *_get;
	NSLayoutConstraint *_textAfterRank, *_textAfterIcon, *_getCentered, *_getRaised;
}

- (instancetype)initWithStyle:(UITableViewCellStyle)style reuseIdentifier:(NSString *)rid
{
	if ((self = [super initWithStyle:style reuseIdentifier:rid])) {
		_icon = icon_view(62);
		_rank = make_label(19, UIFontWeightSemibold, UIColor.labelColor, 1);
		[_rank setContentHuggingPriority:UILayoutPriorityRequired forAxis:UILayoutConstraintAxisHorizontal];
		[_rank setContentCompressionResistancePriority:UILayoutPriorityRequired forAxis:UILayoutConstraintAxisHorizontal];
		_name = make_label(19, UIFontWeightRegular, UIColor.labelColor, 2);
		_sub = make_label(15, UIFontWeightRegular, UIColor.secondaryLabelColor, 1);
		_iap = make_label(10.5, UIFontWeightRegular, UIColor.secondaryLabelColor, 1);
		_iap.text = @"In-App Purchases";
		_get = [[SPGetButton alloc] initProminent:NO];
		UIStackView *text = [[UIStackView alloc] initWithArrangedSubviews:@[ _name, _sub ]];
		text.axis = UILayoutConstraintAxisVertical;
		text.spacing = 2;
		text.translatesAutoresizingMaskIntoConstraints = NO;
		for (UIView *v in @[ _icon, _rank, text, _get, _iap ]) {
			[self.contentView addSubview:v];
		}
		_textAfterRank = [text.leadingAnchor constraintEqualToAnchor:_rank.trailingAnchor constant:12];
		_textAfterIcon = [text.leadingAnchor constraintEqualToAnchor:_icon.trailingAnchor constant:14];
		_getCentered = [_get.centerYAnchor constraintEqualToAnchor:_icon.centerYAnchor];
		_getRaised = [_get.centerYAnchor constraintEqualToAnchor:_icon.centerYAnchor constant:-8];
		[NSLayoutConstraint activateConstraints:@[
			[_icon.leadingAnchor constraintEqualToAnchor:self.contentView.leadingAnchor constant:20],
			[_icon.centerYAnchor constraintEqualToAnchor:self.contentView.centerYAnchor],
			[_rank.leadingAnchor constraintEqualToAnchor:_icon.trailingAnchor constant:10],
			[_rank.firstBaselineAnchor constraintEqualToAnchor:_name.firstBaselineAnchor],
			[text.centerYAnchor constraintEqualToAnchor:_icon.centerYAnchor],
			[text.trailingAnchor constraintLessThanOrEqualToAnchor:_get.leadingAnchor constant:-10],
			[_get.trailingAnchor constraintEqualToAnchor:self.contentView.trailingAnchor constant:-20],
			[_iap.centerXAnchor constraintEqualToAnchor:_get.centerXAnchor],
			[_iap.topAnchor constraintEqualToAnchor:_get.bottomAnchor constant:4],
			_textAfterRank, _getCentered,
		]];
		self.separatorInset = UIEdgeInsetsMake(0, 92, 0, 20);
	}
	return self;
}

- (void)show:(SPApp *)a rank:(NSInteger)rank
{
	BOOL ranked = rank > 0;
	_rank.hidden = !ranked;
	_rank.text = ranked ? [NSString stringWithFormat:@"%ld", (long)rank] : @"";
	if (ranked) {
		_textAfterIcon.active = NO;
		_textAfterRank.active = YES;
	} else {
		_textAfterRank.active = NO;
		_textAfterIcon.active = YES;
	}
	self.separatorInset = UIEdgeInsetsMake(0, ranked ? 92 : 96, 0, 20);
	_name.text = wrap18(a.name);
	_sub.text = a.subtitle.length > 0 ? a.subtitle : a.developer;
	load_image(a.iconURL, _icon);
	_get.app = a;
	[_get update];
	iap_want(a);
	BOOL iap = a.hasIAP && installed_version(a.bundleID) == nil;
	_iap.hidden = !iap;
	if (iap) {
		_getCentered.active = NO;
		_getRaised.active = YES;
	} else {
		_getRaised.active = NO;
		_getCentered.active = YES;
	}
}
@end

/* ================================================================== Today's cards (Today.png) */

/* a card in a cell: its shadow, the rounded card on it, 20 pt in from the sides and 16 pt over the next one */
static UIView *
card_in_cell(UITableViewCell *c, UIColor *bg)
{
	c.selectionStyle = UITableViewCellSelectionStyleNone;
	c.backgroundColor = UIColor.clearColor;
	c.contentView.backgroundColor = UIColor.clearColor;
	UIView *shadow = [UIView new];
	shadow.translatesAutoresizingMaskIntoConstraints = NO;
	shadow.layer.shadowColor = UIColor.blackColor.CGColor;
	shadow.layer.shadowOpacity = 0.16;
	shadow.layer.shadowRadius = 16;
	shadow.layer.shadowOffset = CGSizeMake(0, 8);
	[c.contentView addSubview:shadow];
	UIView *card = [UIView new];
	card.translatesAutoresizingMaskIntoConstraints = NO;
	card.layer.cornerRadius = 26;
	card.layer.cornerCurve = kCACornerCurveContinuous;
	card.clipsToBounds = YES;
	card.backgroundColor = bg;
	[shadow addSubview:card];
	[NSLayoutConstraint activateConstraints:@[
		[shadow.topAnchor constraintEqualToAnchor:c.contentView.topAnchor],
		[shadow.bottomAnchor constraintEqualToAnchor:c.contentView.bottomAnchor constant:-16],
		[shadow.leadingAnchor constraintEqualToAnchor:c.contentView.leadingAnchor constant:20],
		[shadow.trailingAnchor constraintEqualToAnchor:c.contentView.trailingAnchor constant:-20],
		[card.topAnchor constraintEqualToAnchor:shadow.topAnchor],
		[card.bottomAnchor constraintEqualToAnchor:shadow.bottomAnchor],
		[card.leadingAnchor constraintEqualToAnchor:shadow.leadingAnchor],
		[card.trailingAnchor constraintEqualToAnchor:shadow.trailingAnchor],
	]];
	return card;
}

/* the app's line at a card's foot: icon, name over a line, the button (and "In-App Purchases") on the right */
static void
lockup(UIView *card, UIImageView *icon, UILabel *name, UILabel *sub, SPGetButton *get, UILabel *iap, CGFloat bottom, CGFloat gap,
    NSLayoutConstraint *__strong *centered, NSLayoutConstraint *__strong *raised)
{
	UIStackView *text = [[UIStackView alloc] initWithArrangedSubviews:@[ name, sub ]];
	text.axis = UILayoutConstraintAxisVertical;
	text.spacing = 1;
	text.translatesAutoresizingMaskIntoConstraints = NO;
	for (UIView *v in @[ icon, text, get, iap ]) {
		[card addSubview:v];
	}
	*centered = [get.centerYAnchor constraintEqualToAnchor:icon.centerYAnchor];
	*raised = [get.centerYAnchor constraintEqualToAnchor:icon.centerYAnchor constant:-8];
	[NSLayoutConstraint activateConstraints:@[
		[icon.leadingAnchor constraintEqualToAnchor:card.leadingAnchor constant:20],
		[icon.bottomAnchor constraintEqualToAnchor:card.bottomAnchor constant:-bottom],
		[text.leadingAnchor constraintEqualToAnchor:icon.trailingAnchor constant:gap],
		[text.centerYAnchor constraintEqualToAnchor:icon.centerYAnchor],
		[text.trailingAnchor constraintLessThanOrEqualToAnchor:get.leadingAnchor constant:-10],
		[get.trailingAnchor constraintEqualToAnchor:card.trailingAnchor constant:-20],
		[iap.centerXAnchor constraintEqualToAnchor:get.centerXAnchor],
		[iap.topAnchor constraintEqualToAnchor:get.bottomAnchor constant:4],
		*centered,
	]];
}

static void
set_iap(SPApp *a, UILabel *iap, NSLayoutConstraint *centered, NSLayoutConstraint *raised)
{
	iap_want(a);
	BOOL show = a.hasIAP && installed_version(a.bundleID) == nil;
	iap.hidden = !show;
	if (show) {
		centered.active = NO;
		raised.active = YES;
	} else {
		raised.active = NO;
		centered.active = YES;
	}
}

/*
 * The story card (all95, Today.png): the card in the artwork's colour; the artwork 5 pt in from the card's top and sides
 * (inner corners 21), fading into the colour; a "NOW AVAILABLE" tab in the colour over its top-left corner; the eyebrow,
 * a 34-pt title and a line over the fade; a darker band (82 pt) at the foot with the app: icon 50, name, line, Get.
 * The eyebrow and lines take a light accent of the colour (Today.png: green HSB 166/.55/.63, accent HSB ~180/.33/1).
 */
static UIColor *
card_tint(UIImage *img)
{
	UIColor *avg = average_color(img, CGRectMake(0, 0.55, 1, 0.45), 0);
	CGFloat h = 0, s = 0, b = 0, a = 1;
	[avg getHue:&h saturation:&s brightness:&b alpha:&a];
	if (s > 0.08) {
		s = MIN(0.75, MAX(s, 0.45));
	}
	return [UIColor colorWithHue:h saturation:s brightness:0.62 alpha:1];
}

static UIColor *
card_accent(UIColor *tint)
{
	CGFloat h = 0, s = 0, b = 0, a = 1;
	[tint getHue:&h saturation:&s brightness:&b alpha:&a];
	return s > 0.08 ? [UIColor colorWithHue:h saturation:0.33 brightness:1 alpha:1] : [UIColor colorWithWhite:1 alpha:0.75];
}

static UIColor *
darker(UIColor *c, CGFloat k)
{
	CGFloat h = 0, s = 0, b = 0, a = 1;
	[c getHue:&h saturation:&s brightness:&b alpha:&a];
	return [UIColor colorWithHue:h saturation:s brightness:b * k alpha:a];
}

@interface SPStoryCell : UITableViewCell
- (void)show:(SPApp *)a eyebrow:(NSString *)eyebrow;
@end

@implementation SPStoryCell {
	UIView *_card, *_fadeHost, *_tab, *_band;
	UIImageView *_art, *_icon;
	CAGradientLayer *_fade;
	UILabel *_tabLabel, *_eyebrow, *_title, *_line, *_name, *_sub, *_iap;
	SPGetButton *_get;
	NSURL *_artURL;
}

- (instancetype)initWithStyle:(UITableViewCellStyle)style reuseIdentifier:(NSString *)rid
{
	if ((self = [super initWithStyle:style reuseIdentifier:rid])) {
		_card = card_in_cell(self, UIColor.systemTealColor);
		_art = [UIImageView new];
		_art.translatesAutoresizingMaskIntoConstraints = NO;
		_art.contentMode = UIViewContentModeScaleAspectFill;
		_art.clipsToBounds = YES;
		_art.layer.cornerRadius = 21;
		_art.layer.cornerCurve = kCACornerCurveContinuous;
		_art.layer.maskedCorners = kCALayerMinXMinYCorner | kCALayerMaxXMinYCorner;
		_fadeHost = [UIView new];
		_fadeHost.translatesAutoresizingMaskIntoConstraints = NO;
		_fadeHost.userInteractionEnabled = NO;
		_fade = [CAGradientLayer layer];
		_fade.locations = @[ @0, @0.52, @0.8, @1 ];
		[_fadeHost.layer addSublayer:_fade];
		_tab = [UIView new];
		_tab.translatesAutoresizingMaskIntoConstraints = NO;
		_tab.layer.cornerRadius = 14;
		_tab.layer.cornerCurve = kCACornerCurveContinuous;
		_tab.layer.maskedCorners = kCALayerMaxXMaxYCorner;
		_tabLabel = make_label(16, UIFontWeightMedium, UIColor.whiteColor, 1);
		_tabLabel.text = @"NOW AVAILABLE";
		[_tab addSubview:_tabLabel];
		_band = [UIView new];
		_band.translatesAutoresizingMaskIntoConstraints = NO;
		_eyebrow = make_label(14, UIFontWeightSemibold, UIColor.whiteColor, 1);
		_title = make_label(34, UIFontWeightBold, UIColor.whiteColor, 3);
		_title.adjustsFontSizeToFitWidth = YES;
		_title.minimumScaleFactor = 0.75;
		_line = make_label(15, UIFontWeightRegular, UIColor.whiteColor, 2);
		_icon = icon_view(50);
		_name = make_label(17, UIFontWeightSemibold, UIColor.whiteColor, 2);
		_sub = make_label(15, UIFontWeightRegular, UIColor.whiteColor, 1);
		UIStackView *text = [[UIStackView alloc] initWithArrangedSubviews:@[ _name, _sub ]];
		text.axis = UILayoutConstraintAxisVertical;
		text.baselineRelativeArrangement = YES;     /* (name's last baseline to the line's: 19.9) */
		text.spacing = 19.9;
		text.translatesAutoresizingMaskIntoConstraints = NO;
		_get = [[SPGetButton alloc] initProminent:NO];
		_get.onDark = YES;
		_iap = make_label(10.5, UIFontWeightRegular, UIColor.whiteColor, 1);
		_iap.text = @"In-App Purchases";
		for (UIView *v in @[ _art, _fadeHost, _tab, _band, _eyebrow, _title, _line, _icon, text, _get, _iap ]) {
			[_card addSubview:v];
		}
		[NSLayoutConstraint activateConstraints:@[
			[_band.leadingAnchor constraintEqualToAnchor:_card.leadingAnchor],
			[_band.trailingAnchor constraintEqualToAnchor:_card.trailingAnchor],
			[_band.bottomAnchor constraintEqualToAnchor:_card.bottomAnchor],
			[_band.heightAnchor constraintEqualToConstant:82.4],
			[_art.topAnchor constraintEqualToAnchor:_card.topAnchor constant:5],
			[_art.leadingAnchor constraintEqualToAnchor:_card.leadingAnchor constant:5],
			[_art.trailingAnchor constraintEqualToAnchor:_card.trailingAnchor constant:-5],
			[_art.bottomAnchor constraintEqualToAnchor:_band.topAnchor],
			[_fadeHost.topAnchor constraintEqualToAnchor:_art.topAnchor],
			[_fadeHost.leadingAnchor constraintEqualToAnchor:_art.leadingAnchor],
			[_fadeHost.trailingAnchor constraintEqualToAnchor:_art.trailingAnchor],
			[_fadeHost.bottomAnchor constraintEqualToAnchor:_art.bottomAnchor],
			[_tab.topAnchor constraintEqualToAnchor:_card.topAnchor],
			[_tab.leadingAnchor constraintEqualToAnchor:_card.leadingAnchor],
			[_tab.heightAnchor constraintEqualToConstant:34],
			[_tabLabel.leadingAnchor constraintEqualToAnchor:_tab.leadingAnchor constant:16],
			[_tab.trailingAnchor constraintEqualToAnchor:_tabLabel.trailingAnchor constant:16],
			[_tabLabel.centerYAnchor constraintEqualToAnchor:_tab.topAnchor constant:18],
			/* the words, upwards from the band: line 19.7 over it, title 25 over the line, eyebrow 27.7 over the title */
			[_line.lastBaselineAnchor constraintEqualToAnchor:_band.topAnchor constant:-19.7],
			[_title.lastBaselineAnchor constraintEqualToAnchor:_line.firstBaselineAnchor constant:-25],
			[_eyebrow.lastBaselineAnchor constraintEqualToAnchor:_title.firstBaselineAnchor constant:-27.7],
			[_eyebrow.leadingAnchor constraintEqualToAnchor:_card.leadingAnchor constant:21],
			[_title.leadingAnchor constraintEqualToAnchor:_card.leadingAnchor constant:21],
			[_line.leadingAnchor constraintEqualToAnchor:_card.leadingAnchor constant:21],
			[_eyebrow.trailingAnchor constraintLessThanOrEqualToAnchor:_card.trailingAnchor constant:-21],
			[_title.trailingAnchor constraintLessThanOrEqualToAnchor:_card.trailingAnchor constant:-21],
			[_line.trailingAnchor constraintLessThanOrEqualToAnchor:_card.trailingAnchor constant:-21],
			/* the band: icon 50 at 20, the words 11 after it, Get 20 from the right, all on the band's middle */
			[_icon.leadingAnchor constraintEqualToAnchor:_card.leadingAnchor constant:20],
			[_icon.centerYAnchor constraintEqualToAnchor:_band.centerYAnchor],
			[text.leadingAnchor constraintEqualToAnchor:_icon.trailingAnchor constant:11],
			[text.centerYAnchor constraintEqualToAnchor:_band.centerYAnchor],
			[text.trailingAnchor constraintLessThanOrEqualToAnchor:_get.leadingAnchor constant:-10],
			[_get.trailingAnchor constraintEqualToAnchor:_card.trailingAnchor constant:-20],
			[_get.centerYAnchor constraintEqualToAnchor:_band.centerYAnchor],
			[_iap.centerXAnchor constraintEqualToAnchor:_get.centerXAnchor],
			[_iap.topAnchor constraintEqualToAnchor:_get.bottomAnchor constant:6],
		]];
	}
	return self;
}

- (void)layoutSubviews
{
	[super layoutSubviews];
	[CATransaction begin];
	[CATransaction setDisableActions:YES];
	_fade.frame = _fadeHost.bounds;
	[CATransaction commit];
}

- (void)tint:(UIColor *)c
{
	UIColor *accent = card_accent(c);
	[CATransaction begin];
	[CATransaction setDisableActions:YES];
	_card.backgroundColor = c;
	_tab.backgroundColor = c;
	_band.backgroundColor = darker(c, 0.89);
	_fade.colors = @[ (id)[c colorWithAlphaComponent:0].CGColor, (id)[c colorWithAlphaComponent:0].CGColor,
		(id)[c colorWithAlphaComponent:0.85].CGColor, (id)c.CGColor ];
	[CATransaction commit];
	_eyebrow.textColor = _line.textColor = _sub.textColor = _iap.textColor = accent;
}

- (void)show:(SPApp *)a eyebrow:(NSString *)eyebrow
{
	_eyebrow.text = eyebrow.uppercaseString;
	_title.text = a.name;
	_line.text = first_sentence(a.summary) ?: a.developer;
	_name.text = a.name;
	_sub.text = a.subtitle.length > 0 ? a.subtitle : a.developer;
	load_image(a.iconURL, _icon);
	_get.app = a;
	[_get update];
	iap_want(a);
	_iap.hidden = !(a.hasIAP && installed_version(a.bundleID) == nil);
	NSURL *u = a.screenshots.firstObject;
	_artURL = u;
	_art.image = nil;
	[self tint:[UIColor colorWithHue:0.46 saturation:0.55 brightness:0.62 alpha:1]];
	__weak SPStoryCell *ws = self;
	fetch_image(u, ^(UIImage *img) {
		SPStoryCell *s = ws;
		if (s == nil || ![s->_artURL isEqual:u]) {
			return;
		}
		s->_art.image = img;
		[s tint:card_tint(img)];
	});
}
@end

/* the short card: the app's screenshots washed in its colour, its big icon in the middle, the app at the foot */
@interface SPIconCell : UITableViewCell
- (void)show:(SPApp *)a;
@end

@implementation SPIconCell {
	UIView *_card, *_wash;
	NSArray<UIImageView *> *_tiles;
	UIImageView *_big, *_lockIcon;
	UILabel *_name, *_sub, *_iap;
	SPGetButton *_get;
	NSLayoutConstraint *_centered, *_raised;
	NSURL *_tintURL;
}

- (instancetype)initWithStyle:(UITableViewCellStyle)style reuseIdentifier:(NSString *)rid
{
	if ((self = [super initWithStyle:style reuseIdentifier:rid])) {
		_card = card_in_cell(self, UIColor.systemBlueColor);
		NSMutableArray *tiles = [NSMutableArray array];
		for (int i = 0; i < 3; i++) {
			UIImageView *t = [UIImageView new];
			t.contentMode = UIViewContentModeScaleAspectFill;
			t.clipsToBounds = YES;
			[tiles addObject:t];
		}
		_tiles = tiles;
		UIStackView *row = [[UIStackView alloc] initWithArrangedSubviews:tiles];
		row.distribution = UIStackViewDistributionFillEqually;
		row.spacing = 6;
		row.translatesAutoresizingMaskIntoConstraints = NO;
		_wash = [UIView new];
		_wash.translatesAutoresizingMaskIntoConstraints = NO;
		/* (Today.png: the icon 82, 13.5 from the top (14.5: owner 12-02), on a soft shadow, with a light rim) */
		_big = icon_view(82);
		_big.layer.borderWidth = 1;
		_big.layer.borderColor = [UIColor colorWithWhite:1 alpha:0.45].CGColor;
		UIView *bigHost = [UIView new];
		bigHost.translatesAutoresizingMaskIntoConstraints = NO;
		bigHost.layer.shadowColor = UIColor.blackColor.CGColor;
		bigHost.layer.shadowOpacity = 0.25;
		bigHost.layer.shadowRadius = 10;
		bigHost.layer.shadowOffset = CGSizeMake(0, 4);
		[bigHost addSubview:_big];
		[_card addSubview:row];
		[_card addSubview:_wash];
		[_card addSubview:bigHost];
		[NSLayoutConstraint activateConstraints:@[
			[_big.topAnchor constraintEqualToAnchor:bigHost.topAnchor],
			[_big.bottomAnchor constraintEqualToAnchor:bigHost.bottomAnchor],
			[_big.leadingAnchor constraintEqualToAnchor:bigHost.leadingAnchor],
			[_big.trailingAnchor constraintEqualToAnchor:bigHost.trailingAnchor],
		]];
		_name = make_label(17, UIFontWeightSemibold, UIColor.whiteColor, 1);
		_sub = make_label(15, UIFontWeightRegular, [UIColor colorWithWhite:1 alpha:0.55], 1);
		_get = [[SPGetButton alloc] initProminent:NO];
		_get.onDark = YES;
		_iap = make_label(10.5, UIFontWeightRegular, [UIColor colorWithWhite:1 alpha:0.9], 1);
		_iap.text = @"In-App Purchases";
		/* (the lockup without its own icon: the big one stands for it) */
		_lockIcon = [UIImageView new];
		_lockIcon.translatesAutoresizingMaskIntoConstraints = NO;
		[_lockIcon.widthAnchor constraintEqualToConstant:0].active = YES;
		[_lockIcon.heightAnchor constraintEqualToConstant:40].active = YES;
		NSLayoutConstraint *c = nil, *r = nil;
		lockup(_card, _lockIcon, _name, _sub, _get, _iap, 22, 0, &c, &r);     /* (its middle 42 over the card's foot) */
		_centered = c;
		_raised = r;
		[NSLayoutConstraint activateConstraints:@[
			[row.topAnchor constraintEqualToAnchor:_card.topAnchor constant:-30],
			[row.bottomAnchor constraintEqualToAnchor:_card.bottomAnchor constant:30],
			[row.leadingAnchor constraintEqualToAnchor:_card.leadingAnchor constant:-10],
			[row.trailingAnchor constraintEqualToAnchor:_card.trailingAnchor constant:10],
			[_wash.topAnchor constraintEqualToAnchor:_card.topAnchor],
			[_wash.bottomAnchor constraintEqualToAnchor:_card.bottomAnchor],
			[_wash.leadingAnchor constraintEqualToAnchor:_card.leadingAnchor],
			[_wash.trailingAnchor constraintEqualToAnchor:_card.trailingAnchor],
			[bigHost.centerXAnchor constraintEqualToAnchor:_card.centerXAnchor],
			[bigHost.topAnchor constraintEqualToAnchor:_card.topAnchor constant:14.5],
		]];
	}
	return self;
}

- (void)show:(SPApp *)a
{
	_name.text = a.name;
	_sub.text = a.subtitle.length > 0 ? a.subtitle : a.developer;
	load_image(a.iconURL, _big);
	_get.app = a;
	[_get update];
	set_iap(a, _iap, _centered, _raised);
	_raised.active = NO;        /* (Today.png: on this card Get stays level with the name, the label hangs under it) */
	_centered.active = YES;
	for (NSUInteger i = 0; i < _tiles.count; i++) {
		if (i < a.screenshots.count) {
			load_image(a.screenshots[i], _tiles[i]);
		} else {
			_tiles[i].image = nil;
		}
	}
	_wash.backgroundColor = [UIColor.systemBlueColor colorWithAlphaComponent:0.7];
	NSURL *u = a.screenshots.firstObject;
	_tintURL = u;
	__weak SPIconCell *ws = self;
	fetch_image(u, ^(UIImage *img) {
		SPIconCell *s = ws;
		if (s != nil && [s->_tintURL isEqual:u]) {
			s->_wash.backgroundColor = [average_color(img, CGRectMake(0, 0, 1, 1), 0.2) colorWithAlphaComponent:0.72];
		}
	});
}
@end

/* one app in a list card: icon 48, name, line, the button */
@interface SPListRow : UIControl
@property (strong) SPApp *app;
@property (copy) void (^open)(SPApp *app);
@property (strong) UIView *rule;
- (void)show:(SPApp *)a;
@end

@implementation SPListRow {
	UIImageView *_icon;
	UILabel *_name, *_sub, *_iap;
	SPGetButton *_get;
	NSLayoutConstraint *_centered, *_raised;
}

- (instancetype)init
{
	if ((self = [super initWithFrame:CGRectZero])) {
		self.translatesAutoresizingMaskIntoConstraints = NO;
		_icon = icon_view(48);
		_name = make_label(17, UIFontWeightRegular, UIColor.labelColor, 1);
		_sub = make_label(14, UIFontWeightRegular, UIColor.secondaryLabelColor, 1);
		_get = [[SPGetButton alloc] initProminent:NO];
		_iap = make_label(10.5, UIFontWeightRegular, UIColor.secondaryLabelColor, 1);
		_iap.text = @"In-App Purchases";
		NSLayoutConstraint *c = nil, *r = nil;
		lockup(self, _icon, _name, _sub, _get, _iap, 10, 12, &c, &r);
		_centered = c;
		_raised = r;
		_rule = [UIView new];
		_rule.translatesAutoresizingMaskIntoConstraints = NO;
		_rule.backgroundColor = UIColor.separatorColor;
		[self addSubview:_rule];
		[NSLayoutConstraint activateConstraints:@[
			[self.heightAnchor constraintEqualToConstant:68],
			[_rule.leadingAnchor constraintEqualToAnchor:_name.leadingAnchor],
			[_rule.trailingAnchor constraintEqualToAnchor:self.trailingAnchor constant:-20],
			[_rule.bottomAnchor constraintEqualToAnchor:self.bottomAnchor],
			[_rule.heightAnchor constraintEqualToConstant:0.5],
		]];
		[self addTarget:self action:@selector(tapped) forControlEvents:UIControlEventTouchUpInside];
	}
	return self;
}

- (void)show:(SPApp *)a
{
	self.app = a;
	_name.text = a.name;
	_sub.text = a.subtitle.length > 0 ? a.subtitle : a.developer;
	load_image(a.iconURL, _icon);
	_get.app = a;
	[_get update];
	set_iap(a, _iap, _centered, _raised);
}

- (void)tapped
{
	if (self.open != nil && self.app != nil) {
		self.open(self.app);
	}
}
@end

/* the list card: an eyebrow, a title and four apps, white on white with the cards' shadow */
@interface SPListCell : UITableViewCell
@property (copy) void (^open)(SPApp *app);
- (void)show:(NSArray<SPApp *> *)apps eyebrow:(NSString *)eyebrow title:(NSString *)title;
@end

@implementation SPListCell {
	UILabel *_eyebrow, *_title;
	NSArray<SPListRow *> *_rows;
}

- (instancetype)initWithStyle:(UITableViewCellStyle)style reuseIdentifier:(NSString *)rid
{
	if ((self = [super initWithStyle:style reuseIdentifier:rid])) {
		UIView *card = card_in_cell(self, UIColor.secondarySystemGroupedBackgroundColor);
		_eyebrow = make_label(14, UIFontWeightSemibold, UIColor.secondaryLabelColor, 1);
		_title = make_label(28, UIFontWeightBold, UIColor.labelColor, 1);
		_title.adjustsFontSizeToFitWidth = YES;
		_title.minimumScaleFactor = 0.8;
		NSMutableArray *rows = [NSMutableArray array];
		/* (the eyebrow and title inset 20 pt like the rows' icons; the rows themselves span the card) */
		UIStackView *head = [[UIStackView alloc] initWithArrangedSubviews:@[ _eyebrow, _title ]];
		head.axis = UILayoutConstraintAxisVertical;
		head.spacing = 4;
		head.layoutMargins = UIEdgeInsetsMake(0, 20, 0, 20);
		head.layoutMarginsRelativeArrangement = YES;
		UIStackView *stack = [UIStackView new];
		stack.axis = UILayoutConstraintAxisVertical;
		stack.translatesAutoresizingMaskIntoConstraints = NO;
		[stack addArrangedSubview:head];
		[stack setCustomSpacing:12 afterView:head];
		for (int i = 0; i < 4; i++) {
			SPListRow *r = [SPListRow new];
			__weak SPListCell *ws = self;
			r.open = ^(SPApp *app) {
				if (ws.open != nil) {
					ws.open(app);
				}
			};
			[rows addObject:r];
			[stack addArrangedSubview:r];
		}
		_rows = rows;
		[card addSubview:stack];
		[NSLayoutConstraint activateConstraints:@[
			[stack.topAnchor constraintEqualToAnchor:card.topAnchor constant:20],
			[stack.leadingAnchor constraintEqualToAnchor:card.leadingAnchor],
			[stack.trailingAnchor constraintEqualToAnchor:card.trailingAnchor],
		]];
	}
	return self;
}

- (void)show:(NSArray<SPApp *> *)apps eyebrow:(NSString *)eyebrow title:(NSString *)title
{
	_eyebrow.text = eyebrow.uppercaseString;
	_title.text = title;
	for (NSUInteger i = 0; i < _rows.count; i++) {
		SPListRow *r = _rows[i];
		r.hidden = i >= apps.count;
		r.rule.hidden = i + 1 >= MIN(apps.count, _rows.count);
		if (i < apps.count) {
			[r show:apps[i]];
		}
	}
}
@end

/* ================================================================== Search: the Browse tiles (Search.png) */

/*
 * The 20 tiles as the App Store shows them. Their 3D artwork comes from Apple's servers, so the tiles are cut from the
 * owner's own reference screenshots (3x, the same 430-pt screen; work/appstore/scripts/browse-tiles.py) into
 * /hakios/share/store/browse/NN.jpg. Each opens Apple's chart for it (genre ids checked against the live charts).
 */
static NSArray<NSArray<NSString *> *> *
browse_tiles(void)
{
	return @[
		@[ @"Top Downloaded Apps", @"apps-free" ], @[ @"Top Downloaded Games", @"games-free" ],
		@[ @"Top-Selling Apps", @"apps-paid" ], @[ @"Top-Selling Games", @"games-paid" ],
		@[ @"Casual Games", @"genre-7003" ], @[ @"Strategy Games", @"genre-7017" ],
		@[ @"Social Networking", @"genre-6005" ], @[ @"Puzzle Games", @"genre-7012" ],
		@[ @"Adventure Games", @"genre-7002" ], @[ @"Simulation Games", @"genre-7015" ],
		@[ @"Photo & Video", @"genre-6008" ], @[ @"Productivity", @"genre-6007" ],
		@[ @"Card Games", @"genre-7005" ], @[ @"Action Games", @"genre-7001" ],
		@[ @"Finance", @"genre-6015" ], @[ @"Lifestyle", @"genre-6012" ],
		@[ @"Music Apps", @"genre-6011" ], @[ @"Trivia Games", @"genre-7018" ],
		@[ @"Utilities", @"genre-6002" ], @[ @"Family Games", @"genre-7009" ],
	];
}

/* one row of two tiles: 190 x 107 pt each, 10 pt apart and 10 pt over the next row */
@interface SPTileRowCell : UITableViewCell
@property (copy) void (^open)(NSUInteger index);
- (void)showRow:(NSUInteger)row;
@end

@implementation SPTileRowCell {
	NSArray<UIButton *> *_tiles;
	NSUInteger _row;
}

- (instancetype)initWithStyle:(UITableViewCellStyle)style reuseIdentifier:(NSString *)rid
{
	if ((self = [super initWithStyle:style reuseIdentifier:rid])) {
		self.selectionStyle = UITableViewCellSelectionStyleNone;
		self.backgroundColor = UIColor.clearColor;
		NSMutableArray *tiles = [NSMutableArray array];
		for (int i = 0; i < 2; i++) {
			UIButton *t = [UIButton buttonWithType:UIButtonTypeCustom];
			t.translatesAutoresizingMaskIntoConstraints = NO;
			t.layer.cornerRadius = 19;
			t.layer.cornerCurve = kCACornerCurveContinuous;
			t.clipsToBounds = YES;
			t.imageView.contentMode = UIViewContentModeScaleAspectFill;
			t.contentHorizontalAlignment = UIControlContentHorizontalAlignmentFill;
			t.contentVerticalAlignment = UIControlContentVerticalAlignmentFill;
			t.adjustsImageWhenHighlighted = YES;
			t.tag = i;
			[t addTarget:self action:@selector(tapped:) forControlEvents:UIControlEventTouchUpInside];
			[self.contentView addSubview:t];
			[tiles addObject:t];
		}
		_tiles = tiles;
		UIButton *l = tiles[0], *r = tiles[1];
		[NSLayoutConstraint activateConstraints:@[
			[l.leadingAnchor constraintEqualToAnchor:self.contentView.leadingAnchor constant:20],
			[r.trailingAnchor constraintEqualToAnchor:self.contentView.trailingAnchor constant:-20],
			[r.leadingAnchor constraintEqualToAnchor:l.trailingAnchor constant:10],
			[l.widthAnchor constraintEqualToAnchor:r.widthAnchor],
			[l.topAnchor constraintEqualToAnchor:self.contentView.topAnchor],
			[r.topAnchor constraintEqualToAnchor:self.contentView.topAnchor],
			[l.heightAnchor constraintEqualToAnchor:l.widthAnchor multiplier:107.0 / 190.0],
			[r.heightAnchor constraintEqualToAnchor:l.heightAnchor],
		]];
	}
	return self;
}

- (void)showRow:(NSUInteger)row
{
	_row = row;
	NSArray *all = browse_tiles();
	for (UIButton *t in _tiles) {
		NSUInteger i = row * 2 + (NSUInteger)t.tag;
		t.hidden = i >= all.count;
		if (i >= all.count) {
			continue;
		}
		NSString *path = [NSString stringWithFormat:@"/hakios/share/store/browse/%02lu.jpg", (unsigned long)i];
		UIImage *img = [UIImage imageWithContentsOfFile:path];
		[t setImage:img forState:UIControlStateNormal];
		/* (without the picture: the tile's name on grey, so it still works) */
		[t setTitle:img == nil ? all[i][0] : nil forState:UIControlStateNormal];
		t.backgroundColor = img == nil ? UIColor.systemGray3Color : UIColor.clearColor;
		t.accessibilityLabel = all[i][0];
	}
}

- (void)tapped:(UIButton *)t
{
	if (self.open != nil) {
		self.open(_row * 2 + (NSUInteger)t.tag);
	}
}
@end

/* Search's top: the header, then the capsule search field (Search.png: 45 pt tall, 59 pt down, 20 pt in) */
static UIView *
make_search_header(UITextField **field_out)
{
	UIView *v = make_header(@"Search", nil);
	v.frame = CGRectMake(0, 0, 430, 118);
	UIView *capsule = [UIView new];
	capsule.translatesAutoresizingMaskIntoConstraints = NO;
	capsule.backgroundColor = UIColor.tertiarySystemFillColor;
	capsule.layer.cornerRadius = 22.5;
	capsule.layer.cornerCurve = kCACornerCurveContinuous;
	UIImageSymbolConfiguration *sc = [UIImageSymbolConfiguration configurationWithPointSize:19 weight:UIImageSymbolWeightSemibold];
	UIImageView *glass = [[UIImageView alloc] initWithImage:[UIImage systemImageNamed:@"magnifyingglass" withConfiguration:sc]];
	UIImageView *mic = [[UIImageView alloc] initWithImage:[UIImage systemImageNamed:@"mic" withConfiguration:sc]];
	glass.tintColor = mic.tintColor = UIColor.labelColor;
	UITextField *f = [UITextField new];
	f.font = [UIFont systemFontOfSize:18];
	f.attributedPlaceholder = [[NSAttributedString alloc] initWithString:@"Games, Apps, Stories, and More"
	    attributes:@{ NSForegroundColorAttributeName: UIColor.secondaryLabelColor }];
	f.returnKeyType = UIReturnKeySearch;
	f.autocorrectionType = UITextAutocorrectionTypeNo;
	f.autocapitalizationType = UITextAutocapitalizationTypeNone;
	f.clearButtonMode = UITextFieldViewModeWhileEditing;
	for (UIView *x in @[ glass, mic, f ]) {
		x.translatesAutoresizingMaskIntoConstraints = NO;
		[capsule addSubview:x];
	}
	[v addSubview:capsule];
	[NSLayoutConstraint activateConstraints:@[
		[capsule.leadingAnchor constraintEqualToAnchor:v.leadingAnchor constant:20],
		[capsule.trailingAnchor constraintEqualToAnchor:v.trailingAnchor constant:-20],
		[capsule.topAnchor constraintEqualToAnchor:v.topAnchor constant:59],
		[capsule.heightAnchor constraintEqualToConstant:45],
		[glass.leadingAnchor constraintEqualToAnchor:capsule.leadingAnchor constant:15],
		[glass.centerYAnchor constraintEqualToAnchor:capsule.centerYAnchor],
		[mic.trailingAnchor constraintEqualToAnchor:capsule.trailingAnchor constant:-16],
		[mic.centerYAnchor constraintEqualToAnchor:capsule.centerYAnchor],
		[f.leadingAnchor constraintEqualToAnchor:glass.trailingAnchor constant:9],
		[f.trailingAnchor constraintEqualToAnchor:mic.leadingAnchor constant:-10],
		[f.topAnchor constraintEqualToAnchor:capsule.topAnchor],
		[f.bottomAnchor constraintEqualToAnchor:capsule.bottomAnchor],
	]];
	*field_out = f;
	return v;
}

/* ================================================================== a tab's page */

/* (SPSource, all96: one repo source's apps, pushed from the Sources tab; .category holds the source's URL) */
typedef NS_ENUM(NSInteger, SPKind) { SPToday, SPGames, SPApps, SPSources, SPSearch, SPCategory, SPSource };

/* (all95, Today.png: story 478, icon card 168, 17 apart) */
static const CGFloat kStoryHeight = 478, kIconCardHeight = 168, kListCardHeight = 20 + 18 + 4 + 34 + 12 + 4 * 68 + 8, kCardGap = 17;

@interface SPPageVC : UIViewController <UITableViewDataSource, UITableViewDelegate, UISearchResultsUpdating>
@property SPKind kind;
@property (weak) UIViewController *apple;   /* (the earlier overlay's Apple root; unused with our own tab bar) */
@property (strong) UITableView *table;
@property (strong) NSArray<SPApp *> *rows;
@property (strong) NSArray<NSDictionary *> *cards;
@property (strong) UISegmentedControl *seg;
@property (copy) NSString *query;
@property (strong) NSURLSessionDataTask *searchTask;
@property (copy) NSString *category;        /* SPCategory: its chart ("genre-7012", "apps-free", ...) */
@property (strong) UITextField *field;      /* SPSearch: the search field in its header */
@end

@implementation SPPageVC

/* Search with nothing typed shows the Browse tiles; anything typed, Apple's results */
- (BOOL)browsing
{
	return self.kind == SPSearch && [self.query stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceCharacterSet].length == 0;
}

- (void)searchChanged:(UITextField *)f
{
	self.query = f.text;
	if ([self browsing]) {
		[self.searchTask cancel];
		self.rows = @[];
		[self.table reloadData];
		return;
	}
	[self searchApple:self.query];
}

- (void)searchReturn:(UITextField *)f
{
	[f resignFirstResponder];
}

- (void)openCategory:(NSUInteger)index
{
	NSArray *t = browse_tiles();
	if (index >= t.count) {
		return;
	}
	SPPageVC *p = [SPPageVC new];
	p.kind = SPCategory;
	p.category = t[index][1];
	p.title = t[index][0];
	[self.navigationController pushViewController:p animated:YES];
}

- (void)viewDidLoad
{
	[super viewDidLoad];
	self.view.backgroundColor = UIColor.systemBackgroundColor;
	self.navigationItem.backButtonDisplayMode = UINavigationItemBackButtonDisplayModeMinimal;    /* (Get.png: a round "<" only) */
	self.table = [[UITableView alloc] initWithFrame:CGRectZero style:UITableViewStylePlain];
	self.table.translatesAutoresizingMaskIntoConstraints = NO;
	self.table.dataSource = self;
	self.table.delegate = self;
	self.table.backgroundColor = UIColor.systemBackgroundColor;
	self.table.separatorColor = UIColor.separatorColor;
	self.table.sectionHeaderTopPadding = 0;
	if (self.kind == SPToday) {
		self.table.separatorStyle = UITableViewCellSeparatorStyleNone;
	}
	[self.table registerClass:[SPRankCell class] forCellReuseIdentifier:@"rank"];
	[self.table registerClass:[SPStoryCell class] forCellReuseIdentifier:@"story"];
	[self.table registerClass:[SPIconCell class] forCellReuseIdentifier:@"icon"];
	[self.table registerClass:[SPListCell class] forCellReuseIdentifier:@"list"];
	[self.table registerClass:[SPTileRowCell class] forCellReuseIdentifier:@"tiles"];
	[self.view addSubview:self.table];
	[NSLayoutConstraint activateConstraints:@[
		[self.table.topAnchor constraintEqualToAnchor:self.view.topAnchor],
		[self.table.bottomAnchor constraintEqualToAnchor:self.view.bottomAnchor],
		[self.table.leadingAnchor constraintEqualToAnchor:self.view.leadingAnchor],
		[self.table.trailingAnchor constraintEqualToAnchor:self.view.trailingAnchor],
	]];
	[self setContentScrollView:self.table forEdge:NSDirectionalRectEdgeTop];
	if (self.kind == SPGames || self.kind == SPApps) {
		NSString *w = self.kind == SPGames ? @"Games" : @"Apps";
		self.seg = [[UISegmentedControl alloc] initWithItems:@[ [@"Free " stringByAppendingString:w], [@"Paid " stringByAppendingString:w] ]];
		self.seg.selectedSegmentIndex = 0;
		UIFont *f = [UIFont systemFontOfSize:15 weight:UIFontWeightMedium];
		[self.seg setTitleTextAttributes:@{ NSFontAttributeName: f } forState:UIControlStateNormal];
		[self.seg setTitleTextAttributes:@{ NSFontAttributeName: f } forState:UIControlStateSelected];
		[self.seg addTarget:self action:@selector(reload) forControlEvents:UIControlEventValueChanged];
	}
	if (self.kind == SPSearch) {
		/* (Search.png: the same header as the other tabs, the capsule field under it, then Browse) */
		UITextField *f = nil;
		self.table.tableHeaderView = make_search_header(&f);
		self.field = f;
		[f addTarget:self action:@selector(searchChanged:) forControlEvents:UIControlEventEditingChanged];
		[f addTarget:self action:@selector(searchReturn:) forControlEvents:UIControlEventEditingDidEndOnExit];
		self.table.keyboardDismissMode = UIScrollViewKeyboardDismissModeOnDrag;
	} else if (self.kind == SPCategory || self.kind == SPSource) {
		/* (a Browse category or a repo source, pushed: the navigation bar's title and back button) */
		self.navigationItem.largeTitleDisplayMode = UINavigationItemLargeTitleDisplayModeAlways;
	} else {
		self.table.tableHeaderView = make_header(self.title, self.seg);
	}
	UIRefreshControl *rc = [UIRefreshControl new];
	[rc addTarget:self action:@selector(pulled:) forControlEvents:UIControlEventValueChanged];
	self.table.refreshControl = rc;
	[[NSNotificationCenter defaultCenter] addObserver:self selector:@selector(reload) name:kCatalogChanged object:nil];
	[self reload];
}

- (void)viewWillAppear:(BOOL)animated
{
	[super viewWillAppear:animated];
	[self.navigationController setNavigationBarHidden:self.kind != SPCategory && self.kind != SPSource animated:animated];
}

- (void)dealloc
{
	[[NSNotificationCenter defaultCenter] removeObserver:self];
}

- (void)pulled:(UIRefreshControl *)rc
{
	[[SPCatalog shared] refresh];
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(1.2 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
		[rc endRefreshing];
	});
}

- (NSString *)chartKey
{
	NSString *base = self.kind == SPGames ? @"games" : @"apps";
	return [base stringByAppendingString:self.seg.selectedSegmentIndex == 1 ? @"-paid" : @"-free"];
}

/* Today: Apple's charts laid out as the Today tab's cards (story, short card, a list), over and over */
- (NSArray<NSDictionary *> *)todayCards
{
	NSArray<SPApp *> *g = [[SPCatalog shared] chart:@"games-free"], *a = [[SPCatalog shared] chart:@"apps-free"];
	NSMutableArray *cards = [NSMutableArray array];
	void (^story)(NSArray *, NSUInteger, NSString *) = ^(NSArray *l, NSUInteger i, NSString *eyebrow) {
		if (i < l.count) {
			SPApp *x = l[i];
			[cards addObject:@{ @"type": @"story", @"app": x, @"eyebrow": eyebrow ?: (x.category ?: @"") }];
		}
	};
	void (^icon)(NSArray *, NSUInteger) = ^(NSArray *l, NSUInteger i) {
		if (i < l.count) {
			[cards addObject:@{ @"type": @"icon", @"app": l[i] }];
		}
	};
	void (^list)(NSArray *, NSUInteger, NSString *, NSString *) = ^(NSArray *l, NSUInteger from, NSString *eyebrow, NSString *title) {
		if (from < l.count) {
			NSArray *some = [l subarrayWithRange:NSMakeRange(from, MIN((NSUInteger)4, l.count - from))];
			[cards addObject:@{ @"type": @"list", @"apps": some, @"eyebrow": eyebrow, @"title": title }];
		}
	};
	story(g, 0, @"Game of the Day");
	icon(a, 0);
	list(a, 1, @"Now Trending", @"Popular iPhone Apps");
	story(a, 5, @"App of the Day");
	icon(g, 1);
	list(g, 2, @"Top Free Games", @"Play these this week");
	story(g, 6, nil);
	icon(a, 6);
	list(a, 7, @"Trending", @"Apps everyone's getting");
	story(a, 11, nil);
	return cards;
}

- (void)reload
{
	switch (self.kind) {
	case SPSearch:
		return;         /* (Search rows come from Apple's live search, searchApple:) */
	case SPCategory:
		self.rows = [[SPCatalog shared] chart:self.category];
		[[SPCatalog shared] fetchChart:self.category force:NO];
		break;
	case SPToday:
		self.cards = [self todayCards];
		break;
	case SPGames:
	case SPApps:
		self.rows = [[SPCatalog shared] chart:[self chartKey]];
		[[SPCatalog shared] fetchChart:[self chartKey] force:NO];
		break;
	case SPSources:
		break;
	case SPSource: {
		NSMutableArray<SPApp *> *mine = [NSMutableArray array];
		for (SPApp *a in [SPCatalog shared].apps) {
			if ([a.source isEqualToString:self.category]) {
				[mine addObject:a];
			}
		}
		self.rows = mine;
		break;
	}
	}
	[self.table reloadData];
}

/* ---- Search: the tab's search field queries Apple's iTunes Search API live */
- (void)searchApple:(NSString *)term
{
	[self.searchTask cancel];
	NSString *t = [term stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
	if (t.length == 0) {
		self.rows = @[];
		[self.table reloadData];
		return;
	}
	NSString *enc = [t stringByAddingPercentEncodingWithAllowedCharacters:[NSCharacterSet URLQueryAllowedCharacterSet]] ?: t;
	NSString *u = [NSString stringWithFormat:@"https://itunes.apple.com/search?term=%@&entity=software&country=%@&limit=50", enc, kStoreCountry];
	self.searchTask = [[NSURLSession sharedSession] dataTaskWithURL:[NSURL URLWithString:u]
	    completionHandler:^(NSData *data, NSURLResponse *r, NSError *e) {
		id root = data != nil ? [NSJSONSerialization JSONObjectWithData:data options:0 error:nil] : nil;
		NSArray<SPApp *> *apps = [[SPCatalog shared] parseAppleResults:[root isKindOfClass:[NSDictionary class]] ? root[@"results"] : nil];
		dispatch_async(dispatch_get_main_queue(), ^{
			if (![self.query isEqualToString:term]) {
				return;         /* a newer keystroke superseded this one */
			}
			self.rows = apps;
			[self.table reloadData];
		});
	}];
	[self.searchTask resume];
}

- (void)updateSearchResultsForSearchController:(UISearchController *)sc
{
	self.query = sc.searchBar.text;
	[self searchApple:self.query];
}

- (void)openApp:(SPApp *)a
{
	SPDetailVC *d = [SPDetailVC new];
	d.app = a;
	[self.navigationController pushViewController:d animated:YES];
}

/* ---- the rows */
- (NSInteger)numberOfSectionsInTableView:(UITableView *)tv
{
	return 1;
}

- (NSInteger)tableView:(UITableView *)tv numberOfRowsInSection:(NSInteger)s
{
	if (self.kind == SPSources) {
		return (NSInteger)[SPCatalog shared].sources.count + 1;
	}
	if (self.kind == SPToday) {
		return (NSInteger)self.cards.count;
	}
	if ([self browsing]) {
		return (NSInteger)((browse_tiles().count + 1) / 2);
	}
	return (NSInteger)self.rows.count;
}

/* Search's "Browse ›" over the tiles (22 pt bold, Search.png) */
- (UIView *)tableView:(UITableView *)tv viewForHeaderInSection:(NSInteger)s
{
	if (![self browsing]) {
		return nil;
	}
	UIView *h = [UIView new];
	h.backgroundColor = UIColor.systemBackgroundColor;
	UILabel *l = make_label(22, UIFontWeightBold, UIColor.labelColor, 1);
	l.text = @"Browse";
	UIImageView *chev = [[UIImageView alloc] initWithImage:[UIImage systemImageNamed:@"chevron.right"
	    withConfiguration:[UIImageSymbolConfiguration configurationWithPointSize:17 weight:UIImageSymbolWeightSemibold]]];
	chev.translatesAutoresizingMaskIntoConstraints = NO;
	chev.tintColor = UIColor.secondaryLabelColor;
	[h addSubview:l];
	[h addSubview:chev];
	[NSLayoutConstraint activateConstraints:@[
		[l.leadingAnchor constraintEqualToAnchor:h.leadingAnchor constant:20],
		[l.bottomAnchor constraintEqualToAnchor:h.bottomAnchor constant:-14],
		[chev.leadingAnchor constraintEqualToAnchor:l.trailingAnchor constant:6],
		[chev.centerYAnchor constraintEqualToAnchor:l.centerYAnchor constant:1],
	]];
	return h;
}

- (CGFloat)tableView:(UITableView *)tv heightForHeaderInSection:(NSInteger)s
{
	return [self browsing] ? 48 : 0;
}

- (CGFloat)tableView:(UITableView *)tv heightForRowAtIndexPath:(NSIndexPath *)ip
{
	if ([self browsing]) {
		return floor((tv.bounds.size.width - 50) / 2 * 107.0 / 190.0) + 10;
	}
	if (self.kind == SPToday) {
		NSString *type = self.cards[(NSUInteger)ip.row][@"type"];
		CGFloat h = [type isEqualToString:@"story"] ? kStoryHeight : [type isEqualToString:@"icon"] ? kIconCardHeight : kListCardHeight;
		return h + kCardGap;
	}
	if (self.kind == SPSources) {
		return 64;
	}
	return 82;
}

- (UITableViewCell *)tableView:(UITableView *)tv cellForRowAtIndexPath:(NSIndexPath *)ip
{
	if (self.kind == SPSources) {
		UITableViewCell *c = [tv dequeueReusableCellWithIdentifier:@"src"] ?:
		    [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleSubtitle reuseIdentifier:@"src"];
		NSArray *srcs = [SPCatalog shared].sources;
		if ((NSUInteger)ip.row == srcs.count) {
			c.textLabel.text = @"Add Source";
			c.textLabel.textColor = UIColor.systemBlueColor;
			c.detailTextLabel.text = @"An AltStore, SideStore, Feather or ESign repository URL";
			c.imageView.image = [UIImage systemImageNamed:@"plus.circle.fill"];
			c.accessoryType = UITableViewCellAccessoryNone;
		} else {
			c.accessoryType = UITableViewCellAccessoryDisclosureIndicator;
			NSString *s = srcs[(NSUInteger)ip.row];
			NSUInteger n = 0;
			for (SPApp *a in [SPCatalog shared].apps) {
				n += [a.source isEqualToString:s];
			}
			c.textLabel.text = [SPCatalog shared].sourceNames[s] ?: [NSURL URLWithString:s].host ?: s;
			c.textLabel.textColor = UIColor.labelColor;
			c.detailTextLabel.text = [NSString stringWithFormat:@"%lu apps · %@", (unsigned long)n, s];
			c.imageView.image = [UIImage systemImageNamed:@"shippingbox.fill"];
		}
		c.detailTextLabel.textColor = UIColor.secondaryLabelColor;
		return c;
	}
	if (self.kind == SPToday) {
		NSDictionary *card = self.cards[(NSUInteger)ip.row];
		NSString *type = card[@"type"];
		if ([type isEqualToString:@"story"]) {
			SPStoryCell *c = [tv dequeueReusableCellWithIdentifier:@"story" forIndexPath:ip];
			[c show:card[@"app"] eyebrow:card[@"eyebrow"]];
			return c;
		}
		if ([type isEqualToString:@"icon"]) {
			SPIconCell *c = [tv dequeueReusableCellWithIdentifier:@"icon" forIndexPath:ip];
			[c show:card[@"app"]];
			return c;
		}
		SPListCell *c = [tv dequeueReusableCellWithIdentifier:@"list" forIndexPath:ip];
		__weak SPPageVC *ws = self;
		c.open = ^(SPApp *app) {
			[ws openApp:app];
		};
		[c show:card[@"apps"] eyebrow:card[@"eyebrow"] title:card[@"title"]];
		return c;
	}
	if ([self browsing]) {
		SPTileRowCell *t = [tv dequeueReusableCellWithIdentifier:@"tiles" forIndexPath:ip];
		__weak SPPageVC *ws = self;
		t.open = ^(NSUInteger index) {
			[ws openCategory:index];
		};
		[t showRow:(NSUInteger)ip.row];
		return t;
	}
	SPRankCell *c = [tv dequeueReusableCellWithIdentifier:@"rank" forIndexPath:ip];
	[c show:self.rows[(NSUInteger)ip.row] rank:(self.kind == SPSearch || self.kind == SPSource) ? 0 : ip.row + 1];
	return c;
}

- (void)tableView:(UITableView *)tv didSelectRowAtIndexPath:(NSIndexPath *)ip
{
	[tv deselectRowAtIndexPath:ip animated:YES];
	if (self.kind == SPSources) {
		NSArray *srcs = [SPCatalog shared].sources;
		if ((NSUInteger)ip.row == srcs.count) {
			[self addSource];
		} else if ((NSUInteger)ip.row < srcs.count) {
			/* (all96) a source: its apps, as Apple-style rows (no ranks), each opening its app page */
			NSString *s = srcs[(NSUInteger)ip.row];
			SPPageVC *p = [SPPageVC new];
			p.kind = SPSource;
			p.category = s;
			p.title = [SPCatalog shared].sourceNames[s] ?: [NSURL URLWithString:s].host ?: s;
			[self.navigationController pushViewController:p animated:YES];
		}
		return;
	}
	if (self.kind == SPToday) {
		SPApp *a = self.cards[(NSUInteger)ip.row][@"app"];
		if (a != nil) {
			[self openApp:a];
		}
		return;
	}
	if ([self browsing] || (NSUInteger)ip.row >= self.rows.count) {
		return;         /* (the tiles open their categories themselves) */
	}
	[self openApp:self.rows[(NSUInteger)ip.row]];
}

- (BOOL)tableView:(UITableView *)tv canEditRowAtIndexPath:(NSIndexPath *)ip
{
	return self.kind == SPSources && (NSUInteger)ip.row < [SPCatalog shared].sources.count;
}

- (void)tableView:(UITableView *)tv commitEditingStyle:(UITableViewCellEditingStyle)style forRowAtIndexPath:(NSIndexPath *)ip
{
	NSMutableArray *s = [[SPCatalog shared].sources mutableCopy];
	[s removeObjectAtIndex:(NSUInteger)ip.row];
	[[SPCatalog shared] setSources:s];
	[tv reloadData];
}

- (void)addSource
{
	UIAlertController *a = [UIAlertController alertControllerWithTitle:@"Add Source" message:@"Enter a repository URL."
	    preferredStyle:UIAlertControllerStyleAlert];
	[a addTextFieldWithConfigurationHandler:^(UITextField *f) {
		f.placeholder = @"https://";
		f.keyboardType = UIKeyboardTypeURL;
		f.autocapitalizationType = UITextAutocapitalizationTypeNone;
		f.autocorrectionType = UITextAutocorrectionTypeNo;
	}];
	[a addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel handler:nil]];
	__weak UIAlertController *wa = a;
	[a addAction:[UIAlertAction actionWithTitle:@"Add" style:UIAlertActionStyleDefault handler:^(UIAlertAction *x) {
		NSString *u = [wa.textFields.firstObject.text stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceCharacterSet];
		if (u.length == 0 || [NSURL URLWithString:u] == nil) {
			return;
		}
		NSMutableArray *s = [[SPCatalog shared].sources mutableCopy];
		if (![s containsObject:u]) {
			[s addObject:u];
		}
		[[SPCatalog shared] setSources:s];
		[self.table reloadData];
	}]];
	[self presentViewController:a animated:YES completion:nil];
}
@end

/* ================================================================== the Apple Account sheet (all95, Profile.png) */

/* a tappable plain view: its colour darkens while pressed, ACTION on release */
@interface SPTap : UIControl
@property (copy) void (^action)(void);
@property (strong) UIColor *normalColor;
@end

@implementation SPTap
- (instancetype)init
{
	if ((self = [super initWithFrame:CGRectZero])) {
		self.translatesAutoresizingMaskIntoConstraints = NO;
		[self addTarget:self action:@selector(fire) forControlEvents:UIControlEventTouchUpInside];
	}
	return self;
}

- (void)setNormalColor:(UIColor *)c
{
	_normalColor = c;
	self.backgroundColor = c;
}

- (void)setHighlighted:(BOOL)h
{
	[super setHighlighted:h];
	self.backgroundColor = (h && self.action != nil) ? UIColor.systemGray5Color : self.normalColor;
}

- (void)fire
{
	if (self.action != nil) {
		self.action();
	}
}
@end

static UIImageView *
chevron_view(void)
{
	UIImageView *v = [[UIImageView alloc] initWithImage:[UIImage systemImageNamed:@"chevron.right"
	    withConfiguration:[UIImageSymbolConfiguration configurationWithPointSize:14 weight:UIImageSymbolWeightSemibold]]];
	v.translatesAutoresizingMaskIntoConstraints = NO;
	v.tintColor = UIColor.tertiaryLabelColor;
	return v;
}

static void
open_settings(void)
{
	[UIApplication.sharedApplication openURL:[NSURL URLWithString:UIApplicationOpenSettingsURLString] options:@{} completionHandler:nil];
}

/* ---- App Updates / Apps: the App Store apps on this iPhone (iTunes lookup by bundle id), Update / Open buttons */
@interface SPInstalledVC : UIViewController <UITableViewDataSource, UITableViewDelegate>
@property BOOL updatesOnly;
@end

@implementation SPInstalledVC {
	UITableView *_table;
	NSArray<SPApp *> *_apps;
	UILabel *_empty;
}

/* the bundle ids of the user's apps (LSApplicationWorkspace; type "User" = not built in) */
static NSArray<NSString *> *
user_app_ids(void)
{
	NSMutableArray<NSString *> *ids = [NSMutableArray array];
	Class w = NSClassFromString(@"LSApplicationWorkspace");
	id ws = w ? ((id (*)(id, SEL))objc_msgSend)(w, @selector(defaultWorkspace)) : nil;
	SEL all = [ws respondsToSelector:@selector(allInstalledApplications)] ? @selector(allInstalledApplications) : @selector(allApplications);
	NSArray *proxies = [ws respondsToSelector:all] ? ((id (*)(id, SEL))objc_msgSend)(ws, all) : nil;
	for (id p in [proxies isKindOfClass:[NSArray class]] ? proxies : @[]) {
		NSString *type = [p respondsToSelector:@selector(applicationType)] ? ((id (*)(id, SEL))objc_msgSend)(p, @selector(applicationType)) : nil;
		NSString *bid = [p respondsToSelector:@selector(bundleIdentifier)] ? ((id (*)(id, SEL))objc_msgSend)(p, @selector(bundleIdentifier)) : nil;
		if ([type isKindOfClass:[NSString class]] && [type isEqualToString:@"User"] && [bid isKindOfClass:[NSString class]]) {
			[ids addObject:bid];
		}
	}
	return ids;
}

- (void)viewDidLoad
{
	[super viewDidLoad];
	self.title = self.updatesOnly ? @"App Updates" : @"Apps";
	self.navigationItem.largeTitleDisplayMode = UINavigationItemLargeTitleDisplayModeNever;
	self.navigationItem.backButtonDisplayMode = UINavigationItemBackButtonDisplayModeMinimal;
	self.view.backgroundColor = UIColor.systemBackgroundColor;
	_table = [[UITableView alloc] initWithFrame:CGRectZero style:UITableViewStylePlain];
	_table.translatesAutoresizingMaskIntoConstraints = NO;
	_table.dataSource = self;
	_table.delegate = self;
	_table.rowHeight = 82;
	[_table registerClass:[SPRankCell class] forCellReuseIdentifier:@"rank"];
	[self.view addSubview:_table];
	_empty = make_label(17, UIFontWeightRegular, UIColor.secondaryLabelColor, 0);
	_empty.textAlignment = NSTextAlignmentCenter;
	_empty.text = @"Loading…";
	[self.view addSubview:_empty];
	[NSLayoutConstraint activateConstraints:@[
		[_table.topAnchor constraintEqualToAnchor:self.view.topAnchor],
		[_table.bottomAnchor constraintEqualToAnchor:self.view.bottomAnchor],
		[_table.leadingAnchor constraintEqualToAnchor:self.view.leadingAnchor],
		[_table.trailingAnchor constraintEqualToAnchor:self.view.trailingAnchor],
		[_empty.centerXAnchor constraintEqualToAnchor:self.view.centerXAnchor],
		[_empty.centerYAnchor constraintEqualToAnchor:self.view.centerYAnchor],
		[_empty.widthAnchor constraintLessThanOrEqualToAnchor:self.view.widthAnchor constant:-60],
	]];
	[[NSNotificationCenter defaultCenter] addObserver:self selector:@selector(jobChanged) name:kJobChanged object:nil];
	[self load];
}

- (void)dealloc
{
	[[NSNotificationCenter defaultCenter] removeObserver:self];
}

- (void)jobChanged
{
	if (self.updatesOnly) {
		[_table reloadData];      /* (an update that finished now shows Open; it leaves the list on the next visit) */
	}
}

- (void)load
{
	BOOL updates = self.updatesOnly;
	__weak SPInstalledVC *ws = self;
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		NSArray<NSString *> *ids = user_app_ids();
		NSMutableArray<SPApp *> *found = [NSMutableArray array];
		dispatch_group_t g = dispatch_group_create();
		for (NSUInteger i = 0; i < ids.count; i += 100) {
			NSArray *some = [ids subarrayWithRange:NSMakeRange(i, MIN((NSUInteger)100, ids.count - i))];
			NSString *u = [NSString stringWithFormat:@"https://itunes.apple.com/lookup?bundleId=%@&country=%@",
			    [[some componentsJoinedByString:@","] stringByAddingPercentEncodingWithAllowedCharacters:NSCharacterSet.URLQueryAllowedCharacterSet], kStoreCountry];
			dispatch_group_enter(g);
			[[[NSURLSession sharedSession] dataTaskWithURL:[NSURL URLWithString:u] completionHandler:^(NSData *d, NSURLResponse *r, NSError *e) {
				id root = d != nil ? [NSJSONSerialization JSONObjectWithData:d options:0 error:nil] : nil;
				NSArray<SPApp *> *apps = [[SPCatalog shared] parseAppleResults:[root isKindOfClass:[NSDictionary class]] ? root[@"results"] : nil];
				@synchronized (found) {
					[found addObjectsFromArray:apps];
				}
				dispatch_group_leave(g);
			}] resume];
		}
		dispatch_group_wait(g, dispatch_time(DISPATCH_TIME_NOW, 30 * NSEC_PER_SEC));
		NSMutableArray<SPApp *> *keep = [NSMutableArray array];
		@synchronized (found) {
			for (SPApp *a in found) {
				NSString *have = installed_version(a.bundleID);
				BOOL newer = have.length > 0 && a.version.length > 0 && [a.version compare:have options:NSNumericSearch] == NSOrderedDescending;
				if (!updates || newer) {
					[keep addObject:a];
				}
			}
		}
		[keep sortUsingComparator:^NSComparisonResult(SPApp *x, SPApp *y) {
			return [x.name localizedCaseInsensitiveCompare:y.name];
		}];
		say(@"%@: %lu user apps, %lu shown", updates ? @"updates" : @"apps", (unsigned long)ids.count, (unsigned long)keep.count);
		dispatch_async(dispatch_get_main_queue(), ^{
			SPInstalledVC *s = ws;
			if (s == nil) {
				return;
			}
			s->_apps = keep;
			s->_empty.text = keep.count > 0 ? nil : (updates ? @"All apps are up to date." : @"No App Store apps on this iPhone.");
			s->_empty.hidden = keep.count > 0;
			[s->_table reloadData];
		});
	});
}

- (NSInteger)tableView:(UITableView *)tv numberOfRowsInSection:(NSInteger)s
{
	return (NSInteger)_apps.count;
}

- (UITableViewCell *)tableView:(UITableView *)tv cellForRowAtIndexPath:(NSIndexPath *)ip
{
	SPRankCell *c = [tv dequeueReusableCellWithIdentifier:@"rank" forIndexPath:ip];
	[c show:_apps[(NSUInteger)ip.row] rank:0];
	return c;
}

- (void)tableView:(UITableView *)tv didSelectRowAtIndexPath:(NSIndexPath *)ip
{
	[tv deselectRowAtIndexPath:ip animated:YES];
	SPDetailVC *d = [SPDetailVC new];
	d.app = _apps[(NSUInteger)ip.row];
	[self.navigationController pushViewController:d animated:YES];
}
@end

/*
 * The sheet. Measured from the sheet's top on Profile.png: the Apple Account mark (29) and "Apple Account" (17 semibold)
 * on the close button's line, 45 down; the account card 113 down (88 tall: monogram 56, name 18 semibold, a grey line,
 * a chevron); 36 lower the list card (five rows of 54, rules 20 in); 40 lower three tiles (61 tall, 8 apart: a blue
 * symbol, a 15-pt blue label); 40 lower "App Store Settings" (54). Cards white, corners 26, on the grouped grey.
 */
@interface SPAccountVC : UIViewController
@end

@implementation SPAccountVC {
	UILabel *_name, *_sub;
}

- (void)viewWillAppear:(BOOL)animated
{
	[super viewWillAppear:animated];
	[self.navigationController setNavigationBarHidden:YES animated:animated];
}

- (void)dealloc
{
	[[NSNotificationCenter defaultCenter] removeObserver:self];
}

- (SPTap *)card:(CGFloat)height
{
	SPTap *c = [SPTap new];
	c.normalColor = UIColor.secondarySystemGroupedBackgroundColor;
	c.layer.cornerRadius = 26;
	c.layer.cornerCurve = kCACornerCurveContinuous;
	c.clipsToBounds = YES;
	[c.heightAnchor constraintEqualToConstant:height].active = YES;
	return c;
}

- (void)accountChanged
{
	_name.text = g_account != nil ? (g_account_name.length > 0 ? g_account_name : g_account) : @"Sign In";
	_sub.text = g_account != nil ? @"Account info, payments and settings" : @"Sign in to download apps";
}

/* the colourful Apple Account mark: iOS's own dot ring (AppleAccountUI) with the Apple logo in the middle */
static UIView *
account_mark(void)
{
	UIView *v = [UIView new];
	v.translatesAutoresizingMaskIntoConstraints = NO;
	UIImage *ring = [UIImage imageWithContentsOfFile:@"/System/Library/PrivateFrameworks/AppleAccountUI.framework/sign-in-header-dark.png"];
	UIImageView *apple = [[UIImageView alloc] initWithImage:[UIImage systemImageNamed:@"applelogo"
	    withConfiguration:[UIImageSymbolConfiguration configurationWithPointSize:ring != nil ? 9 : 20 weight:UIImageSymbolWeightRegular]]];
	apple.translatesAutoresizingMaskIntoConstraints = NO;
	apple.tintColor = UIColor.labelColor;
	if (ring != nil) {
		UIImageView *r = [[UIImageView alloc] initWithImage:ring];
		r.translatesAutoresizingMaskIntoConstraints = NO;
		r.contentMode = UIViewContentModeScaleAspectFit;
		[v addSubview:r];
		[NSLayoutConstraint activateConstraints:@[
			[r.topAnchor constraintEqualToAnchor:v.topAnchor],
			[r.bottomAnchor constraintEqualToAnchor:v.bottomAnchor],
			[r.leadingAnchor constraintEqualToAnchor:v.leadingAnchor],
			[r.trailingAnchor constraintEqualToAnchor:v.trailingAnchor],
		]];
	}
	[v addSubview:apple];
	[NSLayoutConstraint activateConstraints:@[
		[v.widthAnchor constraintEqualToConstant:29],
		[v.heightAnchor constraintEqualToConstant:29],
		[apple.centerXAnchor constraintEqualToAnchor:v.centerXAnchor],
		[apple.centerYAnchor constraintEqualToAnchor:v.centerYAnchor constant:-0.5],
	]];
	return v;
}

/* the round close button: iOS 26+'s glass button when there is one, else a white disc */
static UIButton *
close_button(id target, SEL action)
{
	UIButton *b = [UIButton buttonWithType:UIButtonTypeSystem];
	b.translatesAutoresizingMaskIntoConstraints = NO;
	UIImage *x = [UIImage systemImageNamed:@"xmark" withConfiguration:[UIImageSymbolConfiguration configurationWithPointSize:17 weight:UIImageSymbolWeightMedium]];
	Class k = [UIButtonConfiguration class];
	if ([k respondsToSelector:@selector(glassButtonConfiguration)]) {
		UIButtonConfiguration *cfg = ((id (*)(id, SEL))objc_msgSend)(k, @selector(glassButtonConfiguration));
		cfg.image = x;
		cfg.baseForegroundColor = UIColor.labelColor;
		cfg.cornerStyle = UIButtonConfigurationCornerStyleCapsule;
		b.configuration = cfg;
	} else {
		[b setImage:x forState:UIControlStateNormal];
		b.tintColor = UIColor.labelColor;
		b.backgroundColor = UIColor.secondarySystemGroupedBackgroundColor;
		b.layer.cornerRadius = 22;
		b.layer.shadowColor = UIColor.blackColor.CGColor;
		b.layer.shadowOpacity = 0.12;
		b.layer.shadowRadius = 6;
		b.layer.shadowOffset = CGSizeMake(0, 2);
	}
	[b addTarget:target action:action forControlEvents:UIControlEventTouchUpInside];
	[NSLayoutConstraint activateConstraints:@[
		[b.widthAnchor constraintEqualToConstant:44],
		[b.heightAnchor constraintEqualToConstant:44],
	]];
	return b;
}

- (void)close
{
	[self.navigationController dismissViewControllerAnimated:YES completion:nil];
}

- (void)push:(BOOL)updates
{
	SPInstalledVC *v = [SPInstalledVC new];
	v.updatesOnly = updates;
	[self.navigationController pushViewController:v animated:YES];
}

- (void)viewDidLoad
{
	[super viewDidLoad];
	self.view.backgroundColor = UIColor.systemGroupedBackgroundColor;
	self.navigationItem.backButtonDisplayMode = UINavigationItemBackButtonDisplayModeMinimal;
	UIScrollView *scroll = [UIScrollView new];
	scroll.translatesAutoresizingMaskIntoConstraints = NO;
	scroll.contentInsetAdjustmentBehavior = UIScrollViewContentInsetAdjustmentNever;
	scroll.alwaysBounceVertical = YES;
	[self.view addSubview:scroll];
	UIView *page = [UIView new];
	page.translatesAutoresizingMaskIntoConstraints = NO;
	[scroll addSubview:page];
	__weak SPAccountVC *ws = self;

	/* the top line */
	UIView *mark = account_mark();
	UILabel *title = make_label(17, UIFontWeightSemibold, UIColor.labelColor, 1);
	title.text = @"Apple Account";
	UIButton *close = close_button(self, @selector(close));

	/* the account */
	SPTap *acct = [self card:88.3];
	acct.action = ^{
		account_options();
	};
	SPAvatar *av = [[SPAvatar alloc] initWithSide:56];
	[av useGrey];
	_name = make_label(18, UIFontWeightSemibold, UIColor.labelColor, 1);
	_sub = make_label(15, UIFontWeightRegular, UIColor.secondaryLabelColor, 1);
	UIImageView *chev = chevron_view();
	for (UIView *v in @[ av, _name, _sub, chev ]) {
		v.userInteractionEnabled = NO;
		[acct addSubview:v];
	}
	[self accountChanged];
	[[NSNotificationCenter defaultCenter] addObserver:self selector:@selector(accountChanged) name:kAccountChanged object:nil];

	/* the list */
	SPTap *list = [self card:5 * 54];      /* (no action of its own: its rows are the buttons) */
	NSArray<NSArray *> *rows = @[
		@[ @"App Updates", ^{ [ws push:YES]; } ],
		@[ @"Apps & Purchase History", ^{ [ws push:NO]; } ],
		@[ @"Notifications", ^{ open_settings(); } ],
		@[ @"Ratings & Reviews", ^{ show_message(@"Ratings & Reviews", @"You haven’t rated or reviewed any apps from this iPhone."); } ],
		@[ @"Personalized Recommendations", ^{ show_message(@"Personalized Recommendations",
		    @"This App Store’s pages come from Apple’s public top charts; nothing you do here is used to choose them."); } ],
	];
	NSMutableArray<NSLayoutConstraint *> *c = [NSMutableArray array];
	CGFloat hair = 1.0 / UIScreen.mainScreen.scale;
	for (NSUInteger i = 0; i < rows.count; i++) {
		SPTap *r = [SPTap new];
		r.normalColor = UIColor.clearColor;
		r.action = rows[i][1];
		UILabel *l = make_label(17, UIFontWeightRegular, UIColor.labelColor, 1);
		l.text = rows[i][0];
		UIImageView *ch = chevron_view();
		for (UIView *v in @[ l, ch ]) {
			v.userInteractionEnabled = NO;
			[r addSubview:v];
		}
		[list addSubview:r];
		[c addObjectsFromArray:@[
			[r.topAnchor constraintEqualToAnchor:list.topAnchor constant:54 * i],
			[r.heightAnchor constraintEqualToConstant:54],
			[r.leadingAnchor constraintEqualToAnchor:list.leadingAnchor],
			[r.trailingAnchor constraintEqualToAnchor:list.trailingAnchor],
			[l.leadingAnchor constraintEqualToAnchor:r.leadingAnchor constant:20],
			[l.centerYAnchor constraintEqualToAnchor:r.centerYAnchor],
			[l.trailingAnchor constraintLessThanOrEqualToAnchor:ch.leadingAnchor constant:-8],
			[ch.trailingAnchor constraintEqualToAnchor:r.trailingAnchor constant:-23.3],
			[ch.centerYAnchor constraintEqualToAnchor:r.centerYAnchor],
		]];
		if (i + 1 < rows.count) {
			UIView *rule = [UIView new];
			rule.translatesAutoresizingMaskIntoConstraints = NO;
			rule.backgroundColor = UIColor.separatorColor;
			rule.userInteractionEnabled = NO;
			[list addSubview:rule];
			[c addObjectsFromArray:@[
				[rule.leadingAnchor constraintEqualToAnchor:list.leadingAnchor constant:20],
				[rule.trailingAnchor constraintEqualToAnchor:list.trailingAnchor constant:-20],
				[rule.heightAnchor constraintEqualToConstant:hair],
				[rule.bottomAnchor constraintEqualToAnchor:r.bottomAnchor],
			]];
		}
	}

	/* the three tiles */
	UIStackView *tiles = [UIStackView new];
	tiles.translatesAutoresizingMaskIntoConstraints = NO;
	tiles.axis = UILayoutConstraintAxisHorizontal;
	tiles.distribution = UIStackViewDistributionFillEqually;
	tiles.spacing = 8.3;
	NSArray<NSArray *> *tileDefs = @[ @[ @"Add Money", @"dollarsign" ], @[ @"Redeem Code", @"" ], @[ @"Send Gift Card", @"giftcard" ] ];
	UIImageSymbolConfiguration *tsc = [UIImageSymbolConfiguration configurationWithPointSize:16 weight:UIImageSymbolWeightSemibold];
	for (NSArray *t in tileDefs) {
		SPTap *tile = [self card:61.2];
		NSString *name = t[0];
		tile.action = ^{
			show_message(name, [NSString stringWithFormat:@"%@ isn’t available on this iPhone.", name]);
		};
		UIView *sym;
		if ([t[1] length] > 0) {
			UIImageView *iv = [[UIImageView alloc] initWithImage:[UIImage systemImageNamed:t[1] withConfiguration:tsc]];
			iv.tintColor = UIColor.systemBlueColor;
			sym = iv;
		} else {
			/* (Redeem Code: a card with the Apple logo on it) */
			sym = [UIView new];
			UIImageView *card = [[UIImageView alloc] initWithImage:[UIImage systemImageNamed:@"rectangle" withConfiguration:tsc]];
			UIImageView *logo = [[UIImageView alloc] initWithImage:[UIImage systemImageNamed:@"applelogo"
			    withConfiguration:[UIImageSymbolConfiguration configurationWithPointSize:8 weight:UIImageSymbolWeightBold]]];
			for (UIImageView *iv in @[ card, logo ]) {
				iv.translatesAutoresizingMaskIntoConstraints = NO;
				iv.tintColor = UIColor.systemBlueColor;
				[sym addSubview:iv];
				[NSLayoutConstraint activateConstraints:@[
					[iv.centerXAnchor constraintEqualToAnchor:sym.centerXAnchor],
					[iv.centerYAnchor constraintEqualToAnchor:sym.centerYAnchor],
				]];
			}
			[NSLayoutConstraint activateConstraints:@[
				[sym.widthAnchor constraintEqualToAnchor:card.widthAnchor],
				[sym.heightAnchor constraintEqualToAnchor:card.heightAnchor],
			]];
		}
		sym.translatesAutoresizingMaskIntoConstraints = NO;
		UILabel *l = make_label(15, UIFontWeightRegular, UIColor.systemBlueColor, 1);
		l.text = name;
		l.adjustsFontSizeToFitWidth = YES;
		l.minimumScaleFactor = 0.8;
		for (UIView *v in @[ sym, l ]) {
			v.userInteractionEnabled = NO;
			[tile addSubview:v];
		}
		[c addObjectsFromArray:@[
			[sym.centerXAnchor constraintEqualToAnchor:tile.centerXAnchor],
			[sym.centerYAnchor constraintEqualToAnchor:tile.topAnchor constant:20],
			[l.centerXAnchor constraintEqualToAnchor:tile.centerXAnchor],
			[l.firstBaselineAnchor constraintEqualToAnchor:tile.topAnchor constant:47.3],
			[l.widthAnchor constraintLessThanOrEqualToAnchor:tile.widthAnchor constant:-12],
		]];
		[tiles addArrangedSubview:tile];
	}

	/* App Store Settings */
	SPTap *settings = [self card:54.1];
	settings.action = ^{
		open_settings();
	};
	UIImageView *gear = [[UIImageView alloc] initWithImage:[UIImage systemImageNamed:@"gear"
	    withConfiguration:[UIImageSymbolConfiguration configurationWithPointSize:22 weight:UIImageSymbolWeightRegular]]];
	gear.translatesAutoresizingMaskIntoConstraints = NO;
	gear.tintColor = UIColor.systemBlueColor;
	UILabel *sl = make_label(17, UIFontWeightRegular, UIColor.systemBlueColor, 1);
	sl.text = @"App Store Settings";
	for (UIView *v in @[ gear, sl ]) {
		v.userInteractionEnabled = NO;
		[settings addSubview:v];
	}

	for (UIView *v in @[ mark, title, close, acct, list, tiles, settings ]) {
		[page addSubview:v];
	}
	[c addObjectsFromArray:@[
		[scroll.topAnchor constraintEqualToAnchor:self.view.topAnchor],
		[scroll.bottomAnchor constraintEqualToAnchor:self.view.bottomAnchor],
		[scroll.leadingAnchor constraintEqualToAnchor:self.view.leadingAnchor],
		[scroll.trailingAnchor constraintEqualToAnchor:self.view.trailingAnchor],
		[page.topAnchor constraintEqualToAnchor:scroll.contentLayoutGuide.topAnchor],
		[page.bottomAnchor constraintEqualToAnchor:scroll.contentLayoutGuide.bottomAnchor],
		[page.leadingAnchor constraintEqualToAnchor:scroll.frameLayoutGuide.leadingAnchor],
		[page.trailingAnchor constraintEqualToAnchor:scroll.frameLayoutGuide.trailingAnchor],
		[mark.leadingAnchor constraintEqualToAnchor:page.leadingAnchor constant:21],
		[mark.centerYAnchor constraintEqualToAnchor:page.topAnchor constant:44.6],
		[title.leadingAnchor constraintEqualToAnchor:mark.trailingAnchor constant:8.7],
		[title.centerYAnchor constraintEqualToAnchor:page.topAnchor constant:44.6],
		[close.trailingAnchor constraintEqualToAnchor:page.trailingAnchor constant:-21.7],
		[close.centerYAnchor constraintEqualToAnchor:page.topAnchor constant:45],
		[acct.topAnchor constraintEqualToAnchor:page.topAnchor constant:113.2],
		[list.topAnchor constraintEqualToAnchor:acct.bottomAnchor constant:36.3],
		[tiles.topAnchor constraintEqualToAnchor:list.bottomAnchor constant:40.5],
		[settings.topAnchor constraintEqualToAnchor:tiles.bottomAnchor constant:40.5],
		[settings.bottomAnchor constraintEqualToAnchor:page.bottomAnchor constant:-40],
		/* the account card's insides */
		[av.leadingAnchor constraintEqualToAnchor:acct.leadingAnchor constant:21],
		[av.centerYAnchor constraintEqualToAnchor:acct.centerYAnchor],
		[_name.leadingAnchor constraintEqualToAnchor:av.trailingAnchor constant:11],
		[_name.firstBaselineAnchor constraintEqualToAnchor:acct.topAnchor constant:40.5],
		[_name.trailingAnchor constraintLessThanOrEqualToAnchor:chev.leadingAnchor constant:-8],
		[_sub.leadingAnchor constraintEqualToAnchor:_name.leadingAnchor],
		[_sub.firstBaselineAnchor constraintEqualToAnchor:acct.topAnchor constant:61.4],
		[_sub.trailingAnchor constraintLessThanOrEqualToAnchor:chev.leadingAnchor constant:-8],
		[chev.trailingAnchor constraintEqualToAnchor:acct.trailingAnchor constant:-23.3],
		[chev.centerYAnchor constraintEqualToAnchor:acct.centerYAnchor],
		/* App Store Settings' insides */
		[gear.centerXAnchor constraintEqualToAnchor:settings.leadingAnchor constant:33.5],
		[gear.centerYAnchor constraintEqualToAnchor:settings.centerYAnchor],
		[sl.leadingAnchor constraintEqualToAnchor:settings.leadingAnchor constant:62.8],
		[sl.centerYAnchor constraintEqualToAnchor:settings.centerYAnchor],
	]];
	for (UIView *v in @[ acct, list, tiles, settings ]) {
		[c addObject:[v.leadingAnchor constraintEqualToAnchor:page.leadingAnchor constant:20]];
		[c addObject:[v.trailingAnchor constraintEqualToAnchor:page.trailingAnchor constant:-20]];
	}
	[NSLayoutConstraint activateConstraints:c];
}
@end

static void
present_account_sheet(void)
{
	SPAccountVC *vc = [SPAccountVC new];
	UINavigationController *nav = [[UINavigationController alloc] initWithRootViewController:vc];
	nav.modalPresentationStyle = UIModalPresentationPageSheet;
	[top_vc() presentViewController:nav animated:YES completion:nil];
	refresh_account();      /* (the name may have changed since the store opened) */
}

/* ================================================================== putting our pages under Apple's frame */

static const void *kOurs = &kOurs, *kApple = &kApple;

static SPKind
kind_for(UIViewController *tabVC, NSUInteger index)
{
	NSString *t = tabVC.tabBarItem.title.lowercaseString ?: @"";
	if ([t containsString:@"today"]) return SPToday;
	if ([t containsString:@"game"]) return SPGames;
	if ([t containsString:@"app"]) return SPApps;
	if ([t containsString:@"arcade"]) return SPSources;
	if ([t containsString:@"search"]) return SPSearch;
	switch (index) {
	case 0: return SPToday;
	case 1: return SPGames;
	case 2: return SPApps;
	case 3: return SPSources;
	default: return SPSearch;
	}
}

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
	return find_tabs(vc.presentedViewController);
}

/*
 * (all74) OVER Apple's page, not instead of it. The App Store makes its tabs lazily: a tab not yet opened holds a
 * TabPlaceholderViewController, and opening the tab swaps it for the real page -- all73 had replaced the placeholders,
 * and tapping Today crashed the App Store. Now Apple's page stays where it is (its title, profile button, search field
 * untouched) and ours is its child, covering its view; when Apple swaps the placeholder for the real page, the next
 * check covers the new one.
 */
static void
cover(UIViewController *apple, SPKind kind)
{
	SPPageVC *ours = [SPPageVC new];
	ours.kind = kind;
	ours.apple = apple;
	[apple addChildViewController:ours];
	ours.view.frame = apple.view.bounds;
	ours.view.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
	[apple.view addSubview:ours.view];
	[ours didMoveToParentViewController:apple];
	if ([apple.view isKindOfClass:[UIScrollView class]]) {
		((UIScrollView *)apple.view).scrollEnabled = NO;   /* (Apple's page is a scroll view: ours must not move with it) */
	}
	if (@available(iOS 15.0, *)) {
		[apple setContentScrollView:ours.table forEdge:NSDirectionalRectEdgeTop];
	}
	if (kind == SPSearch) {
		UISearchController *sc = apple.navigationItem.searchController;
		if (sc == nil) {
			sc = [[UISearchController alloc] initWithSearchResultsController:nil];
			sc.searchBar.placeholder = @"Games, Apps, and More";
			apple.navigationItem.searchController = sc;
			apple.navigationItem.hidesSearchBarWhenScrolling = NO;
		}
		sc.searchResultsUpdater = ours;
		sc.obscuresBackgroundDuringPresentation = NO;
	}
	objc_setAssociatedObject(apple, kOurs, ours, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
	say(@"tab \"%@\": our %@ page over Apple's %@", apple.navigationController.tabBarItem.title ?: @"?",
	    @[ @"Today", @"Games", @"Apps", @"Sources", @"Search" ][(NSUInteger)kind], NSStringFromClass([apple class]));
}

/* keep ours on top and the size of Apple's page (Apple may add views later; a scroll view's bounds move) */
static void
keep(UIViewController *apple, SPPageVC *ours)
{
	UIView *v = ours.view;
	if (v.superview != apple.view) {
		[apple.view addSubview:v];
	}
	if (apple.view.subviews.lastObject != v) {
		[apple.view bringSubviewToFront:v];
	}
	if (!CGRectEqualToRect(v.frame, apple.view.bounds)) {
		v.frame = apple.view.bounds;
	}
}

/*
 * (all83) On this port the App Store often never builds its own five tab pages -- its tab bar controller shows only a
 * full-window JULoadingViewController and stays there, so there is nothing to lay our pages over. So we OWN the tab bar
 * controller's pages: we give it our own five navigation controllers (Today / Games / Apps / Sources / Search), each with
 * one of our view controllers and a tab bar item. Apple's native tab bar chrome stays; the pages are entirely ours, fed by
 * Apple's public catalog. Re-asserted each second in case Apple swaps its own content back in.
 */
static BOOL
is_ours(UITabBarController *tabs)
{
	for (UIViewController *vc in tabs.viewControllers) {
		UIViewController *root = [vc isKindOfClass:[UINavigationController class]] ? ((UINavigationController *)vc).viewControllers.firstObject : nil;
		if (![root isKindOfClass:[SPPageVC class]]) {
			return NO;
		}
	}
	return tabs.viewControllers.count == 5;
}

static UINavigationController *
make_nav(SPKind kind, NSString *title, NSString *sym, NSInteger tag)
{
	SPPageVC *p = [SPPageVC new];
	p.kind = kind;
	p.title = title;
	UINavigationController *nav = [[UINavigationController alloc] initWithRootViewController:p];
	nav.navigationBar.prefersLargeTitles = YES;
	/* Games: the App Store's own rocket, from its asset catalog (we run inside AppStore.app); SF Symbols has none */
	UIImage *image = kind == SPGames ? [UIImage imageNamed:@"GamesTabIcon"] : nil;
	if (image == nil) {
		image = [UIImage systemImageNamed:sym];
	}
	nav.tabBarItem = [[UITabBarItem alloc] initWithTitle:title image:image tag:tag];
	/* (Search: its own capsule field in its header -- make_search_header -- not the navigation bar's) */
	return nav;
}

/*
 * When Apple's App Store never builds its own tabs (it sits on a JULoadingViewController and its StoreTabBarController
 * renders an empty bar because it manages its own items), we present OUR OWN UITabBarController full-screen over the App
 * Store. It is a plain UITabBarController, so its tab bar is the real native iOS bar, with our five tabs and pages.
 */
static UITabBarController *g_own_tabs;

static void
present_own_tabs(void)
{
	if (g_own_tabs != nil && g_own_tabs.viewIfLoaded.window != nil) {
		return;         /* already up */
	}
	UIWindow *key = nil;
	for (UIScene *scene in UIApplication.sharedApplication.connectedScenes) {
		if (![scene isKindOfClass:[UIWindowScene class]]) {
			continue;
		}
		for (UIWindow *w in ((UIWindowScene *)scene).windows) {
			if (w.isKeyWindow) {
				key = w;
			}
		}
	}
	if (key == nil || key.rootViewController == nil) {
		return;
	}
	UITabBarController *tc = [UITabBarController new];
	tc.viewControllers = @[
		make_nav(SPToday, @"Today", @"doc.text.image", 0),
		make_nav(SPGames, @"Games", @"gamecontroller.fill", 1),
		make_nav(SPApps, @"Apps", @"square.stack.3d.up.fill", 2),
		make_nav(SPSources, @"Sources", @"square.and.arrow.down.on.square", 3),
		make_nav(SPSearch, @"Search", @"magnifyingglass", 4),
	];
	tc.modalPresentationStyle = UIModalPresentationFullScreen;
	g_own_tabs = tc;
	UIViewController *top = key.rootViewController;
	while (top.presentedViewController != nil && top.presentedViewController != tc) {
		top = top.presentedViewController;
	}
	[top presentViewController:tc animated:NO completion:nil];
	say(@"presented our own native tab bar (Today/Games/Apps/Sources/Search) over the App Store");
}

/* Apple's own per-tab navigation controllers (StoreNavigationController with a non-SPPageVC root), as opposed to the
 * loading view the App Store shows while it has not built them, or the ones we install ourselves. */
static NSUInteger
native_navs(UITabBarController *tabs)
{
	NSUInteger n = 0;
	for (UIViewController *vc in tabs.viewControllers) {
		if (![vc isKindOfClass:[UINavigationController class]]) {
			continue;
		}
		UIViewController *root = ((UINavigationController *)vc).viewControllers.firstObject;
		if (root != nil && ![root isKindOfClass:[SPPageVC class]]) {
			n++;
		}
	}
	return n;
}

static const void *kOwnTabs = &kOwnTabs;

static void
check_tabs(void)
{
	/* Our own native tab bar IS the store (Apple's own App Store never finishes loading on this port, and its empty
	 * StoreTabBarController is useless). Present ours as soon as there is a window, and re-present if it ever goes away. */
	if (g_own_tabs != nil && g_own_tabs.viewIfLoaded.window != nil) {
		return;
	}
	present_own_tabs();
}

/* (all73) what the App Store's windows hold: classes of the view controllers, 4 levels, said a few times */
static void
describe_vc(UIViewController *vc, int depth, NSMutableString *out)
{
	if (vc == nil || depth > 4) {
		return;
	}
	[out appendFormat:@"%*s%@%@%@ | ", depth * 2, "", NSStringFromClass([vc class]),
	    vc.tabBarItem.title.length ? [NSString stringWithFormat:@" \"%@\"", vc.tabBarItem.title] : @"",
	    [vc isKindOfClass:[UITabBarController class]] ? @" [TABS]" : @""];
	for (UIViewController *c in vc.childViewControllers) {
		describe_vc(c, depth + 1, out);
	}
	if (vc.presentedViewController != nil) {
		[out appendString:@"presented: "];
		describe_vc(vc.presentedViewController, depth + 1, out);
	}
}

static void
describe_windows(void)
{
	for (UIScene *scene in UIApplication.sharedApplication.connectedScenes) {
		if (![scene isKindOfClass:[UIWindowScene class]]) {
			continue;
		}
		for (UIWindow *w in ((UIWindowScene *)scene).windows) {
			NSMutableString *s = [NSMutableString string];
			describe_vc(w.rootViewController, 0, s);
			say(@"window %@ (key %d): %@", NSStringFromClass([w class]), w.isKeyWindow, s.length > 1500 ? [s substringToIndex:1500] : s);
		}
	}
}

__attribute__((constructor)) static void
storepages_start(void)
{
	if (strcmp(getprogname(), "AppStore") != 0) {
		return;
	}
	/*
	 * (all73) NOTHING at load: all72 read its settings and started its fetches the moment the App Store loaded, and that
	 * boot the App Store's own frame (tab bar, profile) never appeared. Now: once the app is active, wait 3 s more, look
	 * (the windows' view controllers, said), and only then fetch and take the tabs over.
	 */
	__block id token = [[NSNotificationCenter defaultCenter] addObserverForName:UIApplicationDidBecomeActiveNotification
	    object:nil queue:[NSOperationQueue mainQueue] usingBlock:^(NSNotification *n) {
		[[NSNotificationCenter defaultCenter] removeObserver:token];
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
			describe_windows();
			say(@"in the App Store: our pages under Apple's tab bar (sources %@)",
			    [[SPCatalog shared].sources componentsJoinedByString:@", "]);
			(void)[SPCatalog shared];        /* (cached charts at once; refetched only when over an hour old) */
			refresh_account();
			__block int looks = 0;
			[NSTimer scheduledTimerWithTimeInterval:1.0 repeats:YES block:^(NSTimer *t) {
				@try {
					check_tabs();
					if (++looks == 10 || looks == 30) {
						describe_windows();
					}
				} @catch (NSException *e) {
					say(@"check: %@", e.reason);
				}
			}];
		});
	}];
}
