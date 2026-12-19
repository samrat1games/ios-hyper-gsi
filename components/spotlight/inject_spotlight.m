/*
 * libhakios-spotlight (2026-12-11): built into spotlightknowledged, spotlightknowledged.updater, spotlightknowledged.graph
 * (inject.conf).
 *
 * Settings showed "Optimizing Search and Siri" forever (owner 12-11: it should never show). Settings' row asks
 * SpotlightKnowledge's PipelineCompleteness.currentStatus(); the pipeline never finishes because the knowledge daemon
 * dies at every start (crash signal 5 = Swift fatalError, libswiftCore _assertionFailure):
 *   SpotlightKnowledgeDaemon: "DocumentProcessing directory has unexpected protection class NSURLFileProtectionNone"
 *   (UpdaterDaemon.swift:924)
 * The check (SpotlightKnowledgeDaemon sub_20962b524) reads the directory's NSURLFileProtectionKey and wants
 * NSURLFileProtectionCompleteUntilFirstUserAuthentication (class C, iOS's default for what daemons create). Our /var has
 * no data protection (no Secure Enclave keybag): every file reads as None.
 * Here, in these daemons only, a protection read that answers None (or nothing) answers class C instead. Nothing is
 * written; other programs (MobileAsset's cryptex check wants class D) still see the real answer.
 * Lines on /dev/console: "hakios-spotlight: ...".
 */
#import <Foundation/Foundation.h>
#include <fcntl.h>
#include <objc/runtime.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void
say(const char *format, ...)
{
	static int said;
	char line[500];
	int n = snprintf(line, sizeof(line), "hakios-spotlight: %s[%d]: ", getprogname(), getpid());
	va_list ap;

	if (said++ >= 40) {
		return;
	}
	va_start(ap, format);
	n += vsnprintf(line + n, sizeof(line) - (size_t)n, format, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 2) {
		n = sizeof(line) - 2;
	}
	line[n++] = '\n';
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK);
	if (fd >= 0) {
		write(fd, line, (size_t)n);
		close(fd);
	}
}

static bool
is_none(id value)
{
	return value == nil || [value isEqual:NSURLFileProtectionNone];
}

/* the original of each hooked class (NSURL and any subclass with its own copy) */
#define MAX_HOOKS 12
static struct {
	Class class;
	IMP get, many;
} hooks[MAX_HOOKS];
static unsigned hook_count;

static IMP
original(id self, bool many)
{
	for (Class c = object_getClass(self); c != Nil; c = class_getSuperclass(c)) {
		for (unsigned i = 0; i < hook_count; i++) {
			if (hooks[i].class == c && (many ? hooks[i].many : hooks[i].get) != NULL) {
				return many ? hooks[i].many : hooks[i].get;
			}
		}
	}
	return NULL;
}

/* -[NSURL getResourceValue:forKey:error:] */
static BOOL
get_fn(NSURL *self, SEL _cmd, id *value, NSString *key, NSError **error)
{
	IMP was = original(self, false);
	BOOL ok = was != NULL ? ((BOOL (*)(id, SEL, id *, id, NSError **))was)(self, _cmd, value, key, error) : NO;

	if ([key isEqualToString:NSURLFileProtectionKey] && value != NULL && self.isFileURL && (!ok || is_none(*value))) {
		say("%s: protection %s -> class C (CompleteUntilFirstUserAuthentication)", self.path.UTF8String,
		    ok && *value != nil ? [[*value description] UTF8String] : "(none)");
		*value = NSURLFileProtectionCompleteUntilFirstUserAuthentication;
		if (error != NULL) {
			*error = nil;
		}
		return YES;
	}
	return ok;
}

/* -[NSURL resourceValuesForKeys:error:] */
static NSDictionary *
many_fn(NSURL *self, SEL _cmd, NSArray *keys, NSError **error)
{
	IMP was = original(self, true);
	NSDictionary *real = was != NULL ? ((NSDictionary *(*)(id, SEL, id, NSError **))was)(self, _cmd, keys, error) : nil;

	if (![keys containsObject:NSURLFileProtectionKey] || !self.isFileURL || !is_none(real[NSURLFileProtectionKey])) {
		return real;
	}
	if (real == nil && error != NULL && *error != nil) {
		return real;    /* (a real failure, e.g. the file is not there) */
	}
	NSMutableDictionary *answer = real != nil ? [real mutableCopy] : [NSMutableDictionary dictionary];

	answer[NSURLFileProtectionKey] = NSURLFileProtectionCompleteUntilFirstUserAuthentication;
	say("%s: protection (of %lu keys) -> class C", self.path.UTF8String, (unsigned long)keys.count);
	return answer;
}

static IMP attrs_was;

/* -[NSFileManager attributesOfItemAtPath:error:] (NSFileProtectionKey), in case a check takes that way */
static NSDictionary *
attrs_fn(NSFileManager *self, SEL _cmd, NSString *path, NSError **error)
{
	NSDictionary *real = ((NSDictionary *(*)(id, SEL, id, NSError **))attrs_was)(self, _cmd, path, error);
	id protection = real[NSFileProtectionKey];

	if (real == nil || !(protection == nil || [protection isEqual:NSFileProtectionNone])) {
		return real;
	}
	NSMutableDictionary *answer = [real mutableCopy];

	answer[NSFileProtectionKey] = NSFileProtectionCompleteUntilFirstUserAuthentication;
	return answer;
}

/* class's OWN copy of the two NSURL methods (not inherited ones) */
static void
hook_class(Class class)
{
	SEL get = sel_registerName("getResourceValue:forKey:error:"), many = sel_registerName("resourceValuesForKeys:error:");
	unsigned count = 0;
	Method *methods = class_copyMethodList(class, &count);
	IMP got = NULL, gotmany = NULL;

	for (unsigned i = 0; i < count; i++) {
		if (method_getName(methods[i]) == get) {
			got = method_setImplementation(methods[i], (IMP)get_fn);
		} else if (method_getName(methods[i]) == many) {
			gotmany = method_setImplementation(methods[i], (IMP)many_fn);
		}
	}
	free(methods);
	if ((got != NULL || gotmany != NULL) && hook_count < MAX_HOOKS) {
		hooks[hook_count].class = class;
		hooks[hook_count].get = got;
		hooks[hook_count].many = gotmany;
		hook_count++;
		say("-[%s ...]: %s%s", class_getName(class), got ? "getResourceValue " : "", gotmany ? "resourceValuesForKeys" : "");
	}
}

__attribute__((constructor))
static void
spotlight_init(void)
{
	Class base = [NSURL class];
	unsigned count = 0;
	Class *classes = objc_copyClassList(&count);

	hook_class(base);
	for (unsigned i = 0; i < count; i++) {
		Class c = classes[i];

		if (c == base) {
			continue;
		}
		for (Class s = class_getSuperclass(c); s != Nil; s = class_getSuperclass(s)) {
			if (s == base) {
				hook_class(c);
				break;
			}
		}
	}
	free(classes);
	{
		Method m = class_getInstanceMethod([NSFileManager class], @selector(attributesOfItemAtPath:error:));

		if (m != NULL) {
			attrs_was = method_setImplementation(m, (IMP)attrs_fn);
		}
	}
	say("loaded: file protection None reads as class C here (%u URL classes)", hook_count);
	/*
	 * (all298) the knowledge daemon now runs (all297), but Settings' "Optimizing Search and Siri" row stayed (owner 12-11):
	 * the pipeline is far from complete and may never be here. Apple's own override of the completeness level
	 * (SpotlightKnowledge: domain com.apple.SpotlightKnowledge, key PipelineCompletenessOverride, levels minimal / partial /
	 * substantial / complete) set to "complete" -> PipelineCompleteness reports done -> the row's progressDisplay hidden.
	 * Through cfprefsd (the domain's other keys stay). Owner: the row should never show.
	 */
	{
		CFStringRef domain = CFSTR("com.apple.SpotlightKnowledge"), key = CFSTR("PipelineCompletenessOverride");
		CFPropertyListRef now = CFPreferencesCopyAppValue(key, domain);
		bool set = now == NULL || CFGetTypeID(now) != CFStringGetTypeID() ||
		    CFStringCompare((CFStringRef)now, CFSTR("complete"), 0) != kCFCompareEqualTo;

		if (set) {
			CFPreferencesSetAppValue(key, CFSTR("complete"), domain);
			CFPreferencesAppSynchronize(domain);
		}
		say("com.apple.SpotlightKnowledge PipelineCompletenessOverride = \"complete\" (%s)", set ? "set now" : "already");
		if (now != NULL) {
			CFRelease(now);
		}
	}
}
