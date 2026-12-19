/*
 * (popsicle, iOS 27, 11-26) Files' "iCloudDrive" (one word): once, at boot (rc.jobs, as root), the two places on the kept
 * /private/var (var_flash=ufs) that still hold the iCloud Drive file provider's name as it was before the system image's
 * InfoPlist.loctable fix (darwin/tools/mkimage26.py trim_loctable, "en-iphoneos"):
 *  1. LaunchServices' records of CloudDocs.framework's plug-ins. LaunchServices reads a bundle's strings when it registers
 *     it and, with /private/var kept, registers the system's bundles again only when the system's build changes (init.c
 *     set_aside_launchservices). Its database is NOT removed (it also holds the apps installed here by uicache, which a
 *     new database would lose): lsd is asked to register this one framework's plug-ins again
 *     (-[LSApplicationWorkspace rebuildDatabaseContentForFrameworkAtURL:completionHandler:] -> lsd
 *     _LSServer_RefreshContentInFrameworkAtURL, entitlement com.apple.lsapplicationworkspace.rebuildappdatabases).
 *  2. FileProvider's provider-domain cache, <system group group.com.apple.FileProvider.DomainCaching>/.domainscache.plist
 *     (FileProvider.framework _FPGetSharedDomainCachingPath): fileproviderd's FPProviderDomain list (names included),
 *     archived for its clients (Files) to read before they ask; fileproviderd writes it again. Removed -- nothing else is in
 *     it; no document, account, keychain or FileProvider storage is touched.
 * Then fileproviderd is ended (SIGTERM; launchd starts it again when it is asked) so that it makes its provider list from
 * the new records (FPDProviderDescriptor initWithExtensionRecord: takes the name from the LaunchServices record).
 * Marker /private/var/hakios/icloud-label.done: never again once it ran. Lines: "hakios: icloud-label cache reset: ...".
 * The names printed are the provider's (Apple's strings), nothing of the owner's.
 */
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* LaunchServices' private classes, reached by name (no link to their symbols) */
@interface NSObject (HakiosLS)
+ (id)defaultWorkspace;
- (void)rebuildDatabaseContentForFrameworkAtURL:(NSURL *)url completionHandler:(void (^)(BOOL ok, NSError *error))handler;
- (id)initWithBundleIdentifier:(NSString *)identifier error:(NSError **)error;
- (id)objectForKey:(NSString *)key ofClass:(Class)cls;
@end

extern int proc_listallpids(void *buffer, int buffersize);
extern int proc_name(int pid, void *buffer, uint32_t buffersize);

#define MARK "/private/var/hakios/icloud-label.done"
#define FRAMEWORK "/System/Library/PrivateFrameworks/CloudDocs.framework"
#define PROVIDER @"com.apple.CloudDocs.iCloudDriveFileProvider"
#define SYSTEM_GROUPS "/private/var/containers/Shared/SystemGroup"
#define CACHE_GROUP "group.com.apple.FileProvider.DomainCaching"

static void
say(const char *format, ...)
{
	va_list ap;

	printf("hakios: icloud-label cache reset: ");
	va_start(ap, format);
	vprintf(format, ap);
	va_end(ap);
	printf("\n");
	fflush(stdout);
}

/* the provider's name as LaunchServices has it: its localized name, and its Info.plist's CFBundleDisplayName */
static void
names(const char *when)
{
	Class record = NSClassFromString(@"LSApplicationExtensionRecord");
	NSError *error = nil;
	id r = record != Nil ? [[record alloc] initWithBundleIdentifier:PROVIDER error:&error] : nil;
	id localized = nil, plain = nil, info;

	if (r == nil) {
		say("%s: no LaunchServices record of %s (%s)", when, PROVIDER.UTF8String,
		    error != nil ? error.localizedDescription.UTF8String : "no error given");
		return;
	}
	@try {
		localized = [r valueForKey:@"localizedName"];
		info = [r valueForKey:@"infoDictionary"];
		plain = [info respondsToSelector:@selector(objectForKey:ofClass:)] ? [info objectForKey:@"CFBundleDisplayName"
		    ofClass:[NSString class]] : nil;
	} @catch (NSException *e) {
		say("%s: the record answered with an exception (%s)", when, e.name.UTF8String);
	}
	say("%s: LaunchServices' localized name \"%s\", Info.plist CFBundleDisplayName \"%s\"", when,
	    [localized isKindOfClass:[NSString class]] ? [localized UTF8String] : "(none)",
	    [plain isKindOfClass:[NSString class]] ? [plain UTF8String] : "(none)");
}

/* 1: lsd registers the framework's plug-ins again; 0 ok, -1 failed */
static int
refresh_framework(void)
{
	Class workspace = NSClassFromString(@"LSApplicationWorkspace");
	id ws = workspace != Nil ? [workspace defaultWorkspace] : nil;
	dispatch_semaphore_t done = dispatch_semaphore_create(0);
	__block BOOL answered_ok = NO;
	__block NSString *why = nil;

	if (ws == nil || ![ws respondsToSelector:@selector(rebuildDatabaseContentForFrameworkAtURL:completionHandler:)]) {
		say("re-registering %s: FAILED (no LSApplicationWorkspace rebuildDatabaseContentForFrameworkAtURL: here)", FRAMEWORK);
		return -1;
	}
	[ws rebuildDatabaseContentForFrameworkAtURL:[NSURL fileURLWithPath:@FRAMEWORK isDirectory:YES]
	    completionHandler:^(BOOL ok, NSError *error) {
		answered_ok = ok;
		why = error != nil ? [NSString stringWithFormat:@"%@ %ld: %@", error.domain, (long)error.code,
		    error.localizedDescription] : nil;
		dispatch_semaphore_signal(done);
	}];
	if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 90 * NSEC_PER_SEC)) != 0) {
		say("re-registering %s: FAILED (lsd did not answer in 90 s)", FRAMEWORK);
		return -1;
	}
	if (!answered_ok) {
		say("re-registering %s: FAILED (%s)", FRAMEWORK, why != nil ? why.UTF8String : "no error given");
		return -1;
	}
	say("re-registered %s (LaunchServices' records of its plug-ins; its database kept)", FRAMEWORK);
	return 0;
}

/* 2: the provider-domain cache: SystemGroup/<dir>/.domainscache.plist whose container metadata names its group */
static int
remove_domain_cache(void)
{
	NSFileManager *fm = [NSFileManager defaultManager];
	NSArray *dirs = [fm contentsOfDirectoryAtPath:@SYSTEM_GROUPS error:NULL];
	int removed = 0;

	for (NSString *dir in dirs) {
		NSString *base = [@SYSTEM_GROUPS stringByAppendingPathComponent:dir];
		NSString *cache = [base stringByAppendingPathComponent:@".domainscache.plist"];
		NSDictionary *meta;
		BOOL ours;

		if (![fm fileExistsAtPath:cache]) {
			continue;
		}
		meta = [NSDictionary dictionaryWithContentsOfFile:[base stringByAppendingPathComponent:@".com.apple.mcmmetadata.plist"]];
		ours = [dir isEqualToString:@CACHE_GROUP] || [meta[@"MCMMetadataIdentifier"] isEqual:@CACHE_GROUP];
		if (!ours) {
			say("left alone: %s (its container is not %s)", cache.UTF8String, CACHE_GROUP);
			continue;
		}
		if (unlink(cache.fileSystemRepresentation) == 0) {
			say("removed %s", cache.UTF8String);
			removed++;
		} else {
			say("could NOT remove %s: %s", cache.UTF8String, strerror(errno));
		}
	}
	if (removed == 0) {
		say("no FileProvider domain cache (.domainscache.plist of %s) found", CACHE_GROUP);
	}
	return removed;
}

/* fileproviderd ended, so that it makes its providers again from the new records; how many */
static int
end_fileproviderd(void)
{
	static int pids[4096];
	int n = proc_listallpids(pids, sizeof(pids)), ended = 0;

	for (int i = 0; i < n && i < (int)(sizeof(pids) / sizeof(pids[0])); i++) {
		char name[64] = "";

		if (pids[i] > 1 && proc_name(pids[i], name, sizeof(name)) > 0 && strcmp(name, "fileproviderd") == 0 &&
		    kill(pids[i], SIGTERM) == 0) {
			ended++;
		}
	}
	say("fileproviderd %s", ended > 0 ? "ended (launchd starts it again when it is asked)" : "was not running");
	return ended;
}

int
main(void)
{
	@autoreleasepool {
		char text[160];
		int fd, ok;

		if (access(MARK, F_OK) == 0) {
			say("already done (%s)", MARK);
			return 0;
		}
		dlopen("/System/Library/Frameworks/CoreServices.framework/CoreServices", RTLD_NOW);
		names("before");
		ok = refresh_framework() == 0;
		names("after");
		remove_domain_cache();
		end_fileproviderd();
		/* once, whatever came of it (the owner's approval was for one run) */
		mkdir("/private/var/hakios", 0755);
		fd = open(MARK, O_WRONLY | O_CREAT | O_TRUNC, 0644);
		if (fd >= 0) {
			snprintf(text, sizeof(text), "%s %ld\n", ok ? "re-registered" : "re-registering failed", (long)time(NULL));
			write(fd, text, strlen(text));
			close(fd);
		}
		say("%s; %s written: not run again", ok ? "done" : "done with the failure above", MARK);
	}
	return 0;
}
