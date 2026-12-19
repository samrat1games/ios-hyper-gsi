/*
 * libhakios-bgassets.dylib (2026-12-09): Background Assets for App Store apps installed by our installerd.
 * Inserted into backgroundassets.user only (etc/inject.conf).
 *
 * Control (process "Game", Apple-hosted "managed" asset packs) stayed black: it asks backgroundassets.user about its
 * packs right after willConnectToSession and the daemon threw the connection away:
 *   [security_exception] MacOS error: -67062 (errSecCSUnsigned)
 *   [client] Code signed Info.plist is nil
 *   Client connection rejected (could not validate on connection setup) from pid:N
 * The daemon validates a client by proc_pidpath_audittoken -> SecStaticCodeCreateWithPath -> SecCodeCopySigningInformation
 * (kSecCodeInfoPList) and SecTaskCopySigningIdentifier. installerd re-signs every Mach-O ad hoc with ldid one by one:
 * no Info.plist bound in the code directory, identifier = the file name (e.g. "Game"), no team id.
 *
 * Here, ONLY for code under /containers/Bundle/Application/ (third-party apps):
 *   - SecCodeCopySigningInformation: no Info.plist in the answer (or a failure) -> the bundle's own Info.plist is added
 *     (and the identifier, if missing, = CFBundleIdentifier); status 0.
 *   - SecTaskCopySigningIdentifier: an identifier that is not the bundle id -> the bundle id (as Apple-signed apps have).
 *   - every check and entitlement read is logged: "hakios-bgassets: ..." on the console (the daemon's stderr).
 * System clients are passed through untouched.
 */
#import <Foundation/Foundation.h>
#include <mach/message.h>
#include <string.h>
#include <stdio.h>

typedef struct __SecCode *SecStaticCodeRef;
typedef struct __SecTask *SecTaskRef;
extern OSStatus SecStaticCodeCreateWithPath(CFURLRef path, uint32_t flags, SecStaticCodeRef *code);
extern OSStatus SecCodeCopySigningInformation(SecStaticCodeRef code, uint32_t flags, CFDictionaryRef *info);
extern OSStatus SecCodeCopyPath(SecStaticCodeRef code, uint32_t flags, CFURLRef *path);
extern CFStringRef SecTaskCopySigningIdentifier(SecTaskRef task, CFErrorRef *error);
extern CFTypeRef SecTaskCopyValueForEntitlement(SecTaskRef task, CFStringRef entitlement, CFErrorRef *error);
extern const CFStringRef kSecCodeInfoPList;
extern const CFStringRef kSecCodeInfoIdentifier;
extern const CFStringRef kSecCodeInfoTeamIdentifier;
extern int proc_pidpath_audittoken(audit_token_t *token, void *buffer, uint32_t size);

static __thread char last_client[1024];        /* the executable of the client this thread looked at last */
static __thread char last_static[1024];        /* the path of the last static code made on this thread */

static void say(NSString *fmt, ...) NS_FORMAT_FUNCTION(1, 2);
static void say(NSString *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	NSString *s = [[NSString alloc] initWithFormat:fmt arguments:ap];
	va_end(ap);
	fprintf(stderr, "hakios-bgassets: %s\n", s.UTF8String);
}

/* the .app folder of a third-party app's file, or nil (system code) */
static NSString *app_dir(const char *path)
{
	if (path == NULL || path[0] == 0 || strstr(path, "/containers/Bundle/Application/") == NULL) {
		return nil;
	}
	NSString *p = [NSString stringWithUTF8String:path];
	while (p.length > 1) {
		if ([p.pathExtension isEqualToString:@"app"]) {
			return p;
		}
		p = p.stringByDeletingLastPathComponent;
	}
	return nil;
}

static NSDictionary *app_plist(NSString *dir)
{
	return dir ? [NSDictionary dictionaryWithContentsOfFile:[dir stringByAppendingPathComponent:@"Info.plist"]] : nil;
}

static int my_pidpath(audit_token_t *token, void *buffer, uint32_t size)
{
	int r = proc_pidpath_audittoken(token, buffer, size);
	if (r > 0 && buffer != NULL) {
		strlcpy(last_client, buffer, sizeof(last_client));
	}
	return r;
}

static OSStatus my_static_create(CFURLRef path, uint32_t flags, SecStaticCodeRef *code)
{
	OSStatus r = SecStaticCodeCreateWithPath(path, flags, code);
	char p[1024] = "";
	if (path != NULL) {
		CFURLGetFileSystemRepresentation(path, true, (UInt8 *)p, sizeof(p));
	}
	strlcpy(last_static, p, sizeof(last_static));
	if (app_dir(p) != nil) {
		say(@"static code for %s (flags 0x%x): status %d", p, flags, (int)r);
	}
	return r;
}

static OSStatus my_signing_info(SecStaticCodeRef code, uint32_t flags, CFDictionaryRef *info)
{
	OSStatus r = SecCodeCopySigningInformation(code, flags, info);
	char p[1024] = "";
	CFURLRef url = NULL;
	if (code != NULL && SecCodeCopyPath(code, 0, &url) == 0 && url != NULL) {
		CFURLGetFileSystemRepresentation(url, true, (UInt8 *)p, sizeof(p));
		CFRelease(url);
	} else {
		strlcpy(p, last_static, sizeof(p));
	}
	NSString *dir = app_dir(p);
	if (dir == nil || info == NULL) {
		return r;
	}
	NSDictionary *have = (r == 0 && *info != NULL) ? (__bridge NSDictionary *)*info : nil;
	say(@"signing info for %@ (flags 0x%x): status %d, Info.plist %s, identifier %@, team %@", dir.lastPathComponent,
	    flags, (int)r, have[(__bridge NSString *)kSecCodeInfoPList] ? "yes" : "NO",
	    have[(__bridge NSString *)kSecCodeInfoIdentifier], have[(__bridge NSString *)kSecCodeInfoTeamIdentifier]);
	if (have[(__bridge NSString *)kSecCodeInfoPList] != nil) {
		return r;
	}
	NSDictionary *plist = app_plist(dir);
	if (plist == nil) {
		say(@"  no Info.plist readable in %@ -- left as it is", dir);
		return r;
	}
	NSMutableDictionary *d = have ? [have mutableCopy] : [NSMutableDictionary new];
	d[(__bridge NSString *)kSecCodeInfoPList] = plist;
	if (d[(__bridge NSString *)kSecCodeInfoIdentifier] == nil && plist[@"CFBundleIdentifier"] != nil) {
		d[(__bridge NSString *)kSecCodeInfoIdentifier] = plist[@"CFBundleIdentifier"];
	}
	if (have != nil) {
		CFRelease(*info);
	}
	*info = (CFDictionaryRef)CFBridgingRetain(d);
	say(@"  -> the bundle's Info.plist given (%lu keys, BAHasManagedAssetPacks %@), status 0", (unsigned long)plist.count,
	    plist[@"BAHasManagedAssetPacks"]);
	return 0;
}

static CFStringRef my_signing_identifier(SecTaskRef task, CFErrorRef *error)
{
	CFStringRef r = SecTaskCopySigningIdentifier(task, error);
	NSString *dir = app_dir(last_client);
	if (dir == nil) {
		return r;
	}
	NSString *bid = app_plist(dir)[@"CFBundleIdentifier"];
	say(@"signing identifier of %@: %@ (bundle id %@)", dir.lastPathComponent, (__bridge NSString *)r, bid);
	if (bid != nil && (r == NULL || ![(__bridge NSString *)r isEqualToString:bid])) {
		if (r != NULL) {
			CFRelease(r);
		}
		r = (CFStringRef)CFBridgingRetain([bid copy]);
		if (error != NULL) {
			*error = NULL;
		}
		say(@"  -> %@", bid);
	}
	return r;
}

static CFTypeRef my_entitlement(SecTaskRef task, CFStringRef entitlement, CFErrorRef *error)
{
	CFTypeRef r = SecTaskCopyValueForEntitlement(task, entitlement, error);
	if (app_dir(last_client) != nil) {
		NSString *v = r ? [(__bridge id)r description] : @"(none)";
		if (v.length > 120) {
			v = [[v substringToIndex:120] stringByAppendingString:@"..."];
		}
		say(@"entitlement %@ of %s: %@", (__bridge NSString *)entitlement, strrchr(last_client, '/') ?: last_client,
		    [v stringByReplacingOccurrencesOfString:@"\n" withString:@" "]);
	}
	return r;
}

__attribute__((used, section("__DATA,__interpose"))) static const struct {
	const void *replacement;
	const void *replacee;
} interposers[] = {
	{ (const void *)my_pidpath, (const void *)proc_pidpath_audittoken },
	{ (const void *)my_static_create, (const void *)SecStaticCodeCreateWithPath },
	{ (const void *)my_signing_info, (const void *)SecCodeCopySigningInformation },
	{ (const void *)my_signing_identifier, (const void *)SecTaskCopySigningIdentifier },
	{ (const void *)my_entitlement, (const void *)SecTaskCopyValueForEntitlement },
};

__attribute__((constructor)) static void bgassets_start(void)
{
	say(@"in %s: App Store apps' signing checks filled from their bundles", getprogname());
}
