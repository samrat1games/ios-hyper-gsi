/*
 * libhakios-accountpane.dylib -- injected into Preferences (etc/inject.conf).
 *
 * (popsicle 2026-11-30) The baked, unverifiable iCloud account makes Settings show an "Update Apple
 * Account Settings" repair cell (a CFU) under the Apple Account / iCloud pane. It is a PSSpecifier added
 * by AccountSettingsUI's ACUISettingsController. Hook -[PSListController specifiers], and for the account
 * controllers drop the CFU/repair specifier by name, so the cell disappears. Logs every account-ish cell
 * it sees (Preferences' stderr/console IS captured) so the exact title/identifier is visible to refine.
 */
#include <objc/runtime.h>
#include <objc/message.h>
#include <stdarg.h>
#include <stdio.h>
#include <unistd.h>
#include <fcntl.h>
#include <string.h>

static void
say(const char *fmt, ...)
{
	static int fd = -2;
	char buf[1024];
	va_list ap;
	int n;

	if (fd == -2) {
		fd = open("/dev/console", O_WRONLY | O_APPEND);
	}
	if (fd < 0) {
		return;
	}
	va_start(ap, fmt);
	n = vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	if (n > 0) {
		write(fd, buf, (size_t)(n < (int)sizeof(buf) ? n : (int)sizeof(buf)));
	}
}

static id msg(id o, const char *sel) { return ((id (*)(id, SEL))objc_msgSend)(o, sel_registerName(sel)); }

/* should this specifier be dropped? (the account-repair CFU cell) */
static int
is_cfu_cell(id spec)
{
	id name = msg(spec, "name");
	const char *n;

	if (name == NULL) {
		return 0;
	}
	n = ((const char *(*)(id, SEL))objc_msgSend)(name, sel_registerName("UTF8String"));
	if (n == NULL) {
		return 0;
	}
	/* the repair/CFU titles iOS uses; the legit account cell is just "Apple Account" and is kept */
	if (strstr(n, "Update Apple Account") != NULL || strstr(n, "Update Apple ID") != NULL ||
	    strstr(n, "Verification") != NULL || (strstr(n, "Sign In") != NULL && strstr(n, "iCloud") != NULL) ||
	    strstr(n, "Account Settings Updated") != NULL) {
		return 1;
	}
	return 0;
}

static id (*old_specifiers)(id, SEL);
static id
new_specifiers(id self, SEL _cmd)
{
	id specs = old_specifiers(self, _cmd);
	const char *cls = object_getClassName(self);
	int touch = cls != NULL && (strstr(cls, "ACUISettings") != NULL || strstr(cls, "AppleAccount") != NULL ||
	    strstr(cls, "iCloud") != NULL || strstr(cls, "AAUI") != NULL || strstr(cls, "AccountsUI") != NULL);
	unsigned long n, i;
	id kept;
	int removed = 0;

	if (specs == NULL || !touch) {
		return specs;
	}
	n = ((unsigned long (*)(id, SEL))objc_msgSend)(specs, sel_registerName("count"));
	kept = ((id (*)(id, SEL))objc_msgSend)((id)objc_getClass("NSMutableArray"), sel_registerName("array"));
	for (i = 0; i < n; i++) {
		id spec = ((id (*)(id, SEL, unsigned long))objc_msgSend)(specs, sel_registerName("objectAtIndex:"), i);
		id name = msg(spec, "name");
		const char *nm = name != NULL ? ((const char *(*)(id, SEL))objc_msgSend)(name, sel_registerName("UTF8String")) : "(nil)";

		if (is_cfu_cell(spec)) {
			say("hakios: accountpane: %s: DROPPED cell \"%s\"\n", cls, nm != NULL ? nm : "");
			removed++;
			continue;
		}
		if (nm != NULL && (strstr(nm, "Account") != NULL || strstr(nm, "Apple") != NULL || strstr(nm, "iCloud") != NULL || strstr(nm, "Update") != NULL)) {
			say("hakios: accountpane: %s: cell \"%s\" (kept)\n", cls, nm);
		}
		((void (*)(id, SEL, id))objc_msgSend)(kept, sel_registerName("addObject:"), spec);
	}
	if (removed > 0) {
		return kept;
	}
	return specs;
}

__attribute__((constructor))
static void
hakios_accountpane_init(void)
{
	Class pslc = objc_getClass("PSListController");
	Method m;

	if (pslc == NULL) {
		say("hakios: accountpane: no PSListController\n");
		return;
	}
	m = class_getInstanceMethod(pslc, sel_registerName("specifiers"));
	if (m != NULL) {
		old_specifiers = (id (*)(id, SEL))method_getImplementation(m);
		method_setImplementation(m, (IMP)new_specifiers);
		say("hakios: accountpane: hooked -[PSListController specifiers]\n");
	} else {
		say("hakios: accountpane: no -specifiers method\n");
	}
}
