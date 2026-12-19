/*
 * libhakios-crashlog.dylib (DIAGNOSTIC images only): why a process dies, on /dev/console, without starting it again.
 * libhakios-oslog.dylib's execv is fine for a daemon but not for an application: RunningBoard and FrontBoard know the
 * process they launched, and after an exec the app had no scene ("Keyboard screen not found for window (null)", 12-01).
 * In the process itself instead:
 *  - standard error onto /dev/console (Swift's "Fatal error: ...", CoreFoundation's own last words);
 *  - the uncaught Objective-C exception: name, reason, its call stack;
 *  - SIGABRT / SIGSEGV / SIGBUS / SIGILL / SIGTRAP (Swift's traps are brk: SIGTRAP): the stack of the thread, each frame
 *    with its image and nearest exported symbol (dladdr), then the signal goes on as it would have.
 * Lines: "hakios-crashlog: NAME[PID]: ...". Put into processes by etc/inject.conf.
 */
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <execinfo.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int console = -1;

static void
say(const char *format, ...)
{
	char line[600];
	int n = snprintf(line, sizeof(line), "hakios-crashlog: %s[%d]: ", getprogname(), getpid());
	va_list ap;

	va_start(ap, format);
	n += vsnprintf(line + n, sizeof(line) - (size_t)n, format, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 2) {
		n = sizeof(line) - 2;
	}
	line[n++] = '\n';
	if (console >= 0) {
		(void)write(console, line, (size_t)n);
	}
}

static void
stack(void)
{
	void *frames[64];
	int count = backtrace(frames, 64);

	for (int i = 0; i < count; i++) {
		Dl_info info;
		const char *image = "?", *symbol = "?";
		uintptr_t offset = 0, address = (uintptr_t)frames[i];

		if (dladdr(frames[i], &info) != 0) {
			if (info.dli_fname != NULL) {
				const char *slash = strrchr(info.dli_fname, '/');
				image = slash != NULL ? slash + 1 : info.dli_fname;
			}
			if (info.dli_sname != NULL) {
				symbol = info.dli_sname;
				offset = address - (uintptr_t)info.dli_saddr;
			} else if (info.dli_fbase != NULL) {
				offset = address - (uintptr_t)info.dli_fbase;
			}
		}
		say("  #%02d %#lx %s %s +%#lx", i, (unsigned long)address, image, symbol, (unsigned long)offset);
	}
}

static void
exception(NSException *e)
{
	say("UNCAUGHT %s: %s", e.name.UTF8String ?: "?", e.reason.UTF8String ?: "(no reason)");
	unsigned n = 0;
	for (NSString *s in e.callStackSymbols) {
		if (n++ >= 48) {
			break;
		}
		say("  %s", s.UTF8String);
	}
}

static void
caught(int sig)
{
	static volatile sig_atomic_t once;

	if (!once) {
		once = 1;
		say("signal %d (%s): the thread's stack", sig, strsignal(sig));
		stack();
	}
	signal(sig, SIG_DFL);
	raise(sig);
}

__attribute__((constructor))
static void
hakios_crashlog_init(void)
{
	static const int sigs[] = { SIGABRT, SIGSEGV, SIGBUS, SIGILL, SIGTRAP };

	console = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK);
	if (console >= 0) {
		dup2(console, STDERR_FILENO);
	}
	NSSetUncaughtExceptionHandler(exception);
	for (unsigned i = 0; i < sizeof(sigs) / sizeof(sigs[0]); i++) {
		struct sigaction sa;

		memset(&sa, 0, sizeof(sa));
		sa.sa_handler = caught;
		sigemptyset(&sa.sa_mask);
		sigaction(sigs[i], &sa, NULL);
	}
	say("watching (stderr, uncaught exceptions, fatal signals)");
}
