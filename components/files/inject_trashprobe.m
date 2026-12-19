/*
 * libhakios-trashprobe.dylib (2026-11-28, DIAGNOSTIC): Files' "Recently Deleted" stays empty on iOS 27 here -- a file deleted in
 * On My iPhone is gone at once, and the log says nothing. This says, in Files, the On My iPhone storage extension and
 * fileproviderd, every NSFileManager trash / remove call and how it ended:
 *   "hakios: trash(PROC): trashItemAtURL <path> -> ok, now <path> | FAILED: <error>"
 *   "hakios: trash(PROC): removeItemAtURL <path> -> ok | FAILED: <error>"
 * so it shows whether the trash is ever asked for, by whom, and why it fails. Log only; nothing is changed.
 */
#import <Foundation/Foundation.h>
#include <fcntl.h>
#include <objc/runtime.h>
#include <stdarg.h>
#include <unistd.h>

static void
say(const char *format, ...)
{
	static int fd = -2;
	static unsigned said;
	char line[700];
	int n;
	va_list ap;

	if (said++ >= 200) {
		return;
	}
	if (fd == -2) {
		fd = open("/dev/console", O_WRONLY | O_NOCTTY);
	}
	n = snprintf(line, sizeof(line), "hakios: trash(%s): ", getprogname());
	va_start(ap, format);
	vsnprintf(line + n, sizeof(line) - (size_t)n, format, ap);
	va_end(ap);
	strlcat(line, "\n", sizeof(line));
	write(fd >= 0 ? fd : 2, line, strlen(line));
}

static const char *
path_of(NSURL *url)
{
	const char *p = url.path.UTF8String;
	return p ? p : "?";
}

static const char *
error_of(NSError *error)
{
	NSString *s = error ? [NSString stringWithFormat:@"%@ %ld %@", error.domain, (long)error.code, error.localizedDescription] : @"no error object";
	return s.UTF8String ?: "?";
}

static BOOL (*original_trash)(id, SEL, NSURL *, NSURL **, NSError **);
static BOOL (*original_remove_url)(id, SEL, NSURL *, NSError **);

static BOOL
trash(id self, SEL sel, NSURL *url, NSURL **resulting, NSError **error)
{
	NSURL *where = nil;
	NSError *e = nil;
	BOOL ok = original_trash(self, sel, url, &where, &e);

	if (resulting) {
		*resulting = where;
	}
	if (error) {
		*error = e;
	}
	if (ok) {
		say("trashItemAtURL %s -> ok, now %s", path_of(url), where ? path_of(where) : "(not said)");
	} else {
		say("trashItemAtURL %s -> FAILED: %s", path_of(url), error_of(e));
	}
	return ok;
}

static BOOL
remove_url(id self, SEL sel, NSURL *url, NSError **error)
{
	NSError *e = nil;
	BOOL ok = original_remove_url(self, sel, url, &e);

	if (error) {
		*error = e;
	}
	/* (only user files: the processes remove their own caches all the time) */
	const char *p = path_of(url);
	if (strstr(p, "File Provider Storage") != NULL || strstr(p, "/Documents") != NULL || strstr(p, ".Trash") != NULL) {
		say("removeItemAtURL %s -> %s%s", p, ok ? "ok" : "FAILED: ", ok ? "" : error_of(e));
	}
	return ok;
}

/*
 * (2026-11-29, DIAGNOSTIC) fileproviderd's own os_log on the console: it is what answers Files' "Recently Deleted", and its job
 * (on the system image) cannot be given OS_ACTIVITY_DT_MODE=1, nor does the boot line have room for exec_env. So the daemon,
 * started without it, sets it and starts itself again in place (same pid: launchd still has its job; the kernel inserts our
 * libraries again) -- libtrace reads the variable when the process starts, before any constructor of ours.
 */
#include <crt_externs.h>
#include <errno.h>
#include <mach-o/dyld.h>
#include <stdlib.h>

__attribute__((constructor(101))) static void
dtmode_again(void)
{
	char path[1024];
	uint32_t size = sizeof(path);

	if (strcmp(getprogname(), "fileproviderd") != 0 || getenv("OS_ACTIVITY_DT_MODE") != NULL ||
	    _NSGetExecutablePath(path, &size) != 0) {
		return;
	}
	setenv("OS_ACTIVITY_DT_MODE", "1", 1);
	say("started again with OS_ACTIVITY_DT_MODE=1: its os_log on the console");
	execve(path, *_NSGetArgv(), *_NSGetEnviron());
	say("could not start again (errno %d): os_log stays off the console", errno);
}

__attribute__((constructor)) static void
trashprobe_init(void)
{
	Class fm = [NSFileManager class];
	Method m;

	if ((m = class_getInstanceMethod(fm, @selector(trashItemAtURL:resultingItemURL:error:))) != NULL) {
		original_trash = (BOOL (*)(id, SEL, NSURL *, NSURL **, NSError **))method_setImplementation(m, (IMP)trash);
	}
	if ((m = class_getInstanceMethod(fm, @selector(removeItemAtURL:error:))) != NULL) {
		original_remove_url = (BOOL (*)(id, SEL, NSURL *, NSError **))method_setImplementation(m, (IMP)remove_url);
	}
	say("watching NSFileManager trash/remove (trash %s, remove %s)", original_trash ? "yes" : "no", original_remove_url ? "yes" : "no");
}
