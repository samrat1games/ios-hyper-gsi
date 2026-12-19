/*
 * (iOS 27 port, draft 2026-11-24) components/rear/sb_rear.c, compiled into libhakios-sb.dylib (inj26.sh, beside
 * components/flashlight/sb_flashlight.c). Port of 16.5's inject_sb.c rear_cc_module(): the Rear Display button
 * (com.ioshyper.controlcenter.rear, components/rear/rear_module.m) put among Control Center's controls, after the Flashlight.
 *
 * Differences from 16.5: /private/var persists on 27, so this is done ONCE (key "ccAdded" in com.ioshyper.rear.plist) and a
 * user who removes the button keeps it removed; only where the kernel has the rear screen (kern.hakios.rear_power exists);
 * a few seconds after SpringBoard starts (Control Center's settings provider is made lazily).
 * TO VERIFY on 27: iOS 18+'s Control Center is a paged grid -- CCSModuleSettingsProvider's ordered list still exists
 * (syms27: orderedUserEnabledModuleIdentifiers, setAndSaveOrderedUserEnabledModuleIdentifiers:) but may not place a new
 * module on the grid; if the button does not show, the user adds it once in Control Center's edit mode ("Add a Control"),
 * which persists, and this file can go.
 * Lines on /dev/console: "rear-cc: ...".
 */
#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>
#include <fcntl.h>
#include <limits.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

#define REAR_MODULE     "com.ioshyper.controlcenter.rear"
#define REAR_PREFS      "/var/mobile/Library/Preferences/com.ioshyper.rear.plist"
#define MSG(ret, ...)   ((ret (*)(__VA_ARGS__))objc_msgSend)

static void
rc_say(const char *format, ...)
{
	char line[300];
	int n = snprintf(line, sizeof(line), "rear-cc: ");
	va_list ap;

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

/* the prefs dictionary (the module and reard share it), mutable; NULL on failure */
static id
prefs_load(void)
{
	Class dict = objc_getClass("NSMutableDictionary");
	id path = (id)CFSTR(REAR_PREFS);
	id d = MSG(id, Class, SEL, id)(dict, sel_registerName("dictionaryWithContentsOfFile:"), path);

	return d != nil ? d : MSG(id, Class, SEL)(dict, sel_registerName("dictionary"));
}

static void
rear_cc_module(void)
{
	Class cls = objc_getClass("CCSModuleSettingsProvider");
	id provider = cls ? MSG(id, Class, SEL)(cls, sel_registerName("sharedProvider")) : nil;
	id ours = (id)CFSTR(REAR_MODULE), flashlight = (id)CFSTR("com.apple.control-center.FlashlightModule");
	id prefs = prefs_load(), key = (id)CFSTR("ccAdded"), list, changed;
	unsigned long at;

	if (MSG(id, id, SEL, id)(prefs, sel_registerName("objectForKey:"), key) != nil) {
		return;                 /* (done once already: the user's arrangement is theirs) */
	}
	if (provider == nil) {
		rc_say("no CCSModuleSettingsProvider: the button is not added");
		return;
	}
	list = MSG(id, id, SEL)(provider, sel_registerName("orderedUserEnabledModuleIdentifiers"));
	if (list == nil) {
		rc_say("no ordered module list");
		return;
	}
	if (!MSG(BOOL, id, SEL, id)(list, sel_registerName("containsObject:"), ours)) {
		changed = MSG(id, id, SEL)(list, sel_registerName("mutableCopy"));
		at = MSG(unsigned long, id, SEL, id)(list, sel_registerName("indexOfObject:"), flashlight);
		at = at == (unsigned long)LONG_MAX ? MSG(unsigned long, id, SEL)(list, sel_registerName("count")) : at + 1;
		MSG(void, id, SEL, id, unsigned long)(changed, sel_registerName("insertObject:atIndex:"), ours, at);
		MSG(void, id, SEL, id)(provider, sel_registerName("setAndSaveOrderedUserEnabledModuleIdentifiers:"), changed);
		MSG(void, id, SEL)(changed, sel_registerName("release"));
		rc_say("the Rear Display button added to Control Center (place %lu)", at);
	}
	MSG(void, id, SEL, id, id)(prefs, sel_registerName("setObject:forKey:"), (id)kCFBooleanTrue, key);
	MSG(BOOL, id, SEL, id, BOOL)(prefs, sel_registerName("writeToFile:atomically:"), (id)CFSTR(REAR_PREFS), YES);
}

static int
kernel_has_rear(void)
{
	int v;
	size_t n = sizeof(v);

	return sysctlbyname("kern.hakios.rear_power", &v, &n, NULL, 0) == 0;
}

__attribute__((constructor))
static void
hakios_sb_rear_init(void)
{
	if (strcmp(getprogname(), "SpringBoard") != 0) {
		return;
	}
	/* (never at constructor time: SpringBoard's frameworks are not up yet; 16.5 did it from its own init, later) */
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 8 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
		if (kernel_has_rear()) {
			rear_cc_module();
		}
	});
}
