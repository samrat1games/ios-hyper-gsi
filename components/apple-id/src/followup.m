/*
 * libhakios-followup.dylib (2026-12-01): no "Update Apple Account Settings" in Settings, and no badge on Settings for it.
 *
 * That cell is a FOLLOW-UP (FollowUp.framework): a daemon posts an FLFollowUpItem to followupd (-[FLFollowUpController
 * postFollowUpItem:error:]), followupd keeps it, Settings lists the pending items at the top of its main list, and
 * followupd badges Settings' icon. The baked Apple Account has no credentials here (its keychain is not seeded:
 * root26-darwin.sh 12-01), so the account's "renew your credentials" follow-up comes back. When it is posted, Settings
 * rebuilds its main list -- and the Cellular / Personal Hotspot rows came out grey each time (owner, 12-01).
 *
 * In every process it is put into (etc/inject.conf):
 *  - a post of such an item is refused (answered YES, as posted) and the poster logged;
 *  - the pending items a process asks for come back without them (-pendingFollowUpItems:, ...WithCompletion:);
 * and in SpringBoard, 20 s after it starts and then every 60 s, the ones already kept are cleared
 * (-clearPendingFollowUpItemsWithUniqueIdentifiers:error:, with a controller of the item's own client), which takes the
 * badge away with them. Every item seen is logged once (title, identifiers).
 * The items: title "Update Apple Account" / "Update Apple ID", or AppleAccount's identifiers (com.apple.AAFollowUpIdentifier...).
 * Lines: "hakios-followup: NAME[PID]: ...".
 */
#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <stdarg.h>
#include <string.h>
#include <unistd.h>

static void
say(const char *format, ...)
{
	static int said;
	char line[600];
	int n = snprintf(line, sizeof(line), "hakios-followup: %s[%d]: ", getprogname(), getpid());
	va_list ap;

	if (said++ > 400) {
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
		(void)write(fd, line, (size_t)n);
		close(fd);
	}
}

static NSString *
get(id o, NSString *key)
{
	SEL s = NSSelectorFromString(key);
	if (o == nil || ![o respondsToSelector:s]) return nil;
	id v = ((id (*)(id, SEL))objc_msgSend)(o, s);
	return [v isKindOfClass:[NSString class]] ? v : nil;
}

static BOOL
unwanted(id item)
{
	NSString *title = get(item, @"title"), *ident = get(item, @"uniqueIdentifier");

	return [title containsString:@"Update Apple Account"] || [title containsString:@"Update Apple ID"] ||
	    [ident hasPrefix:@"com.apple.AAFollowUpIdentifier"];
}

static void
note(id item, const char *how)
{
	static NSMutableSet *seen;
	NSString *ident = get(item, @"uniqueIdentifier") ?: @"?";

	@synchronized ([NSObject class]) {
		if (seen == nil) seen = [NSMutableSet new];
		if ([seen containsObject:ident]) return;
		[seen addObject:ident];
	}
	say("%s item \"%s\" id %s client %s group %s%s", how, (get(item, @"title") ?: @"").UTF8String, ident.UTF8String,
	    (get(item, @"clientIdentifier") ?: @"?").UTF8String, (get(item, @"groupIdentifier") ?: @"?").UTF8String,
	    unwanted(item) ? " -> REMOVED" : "");
}

static NSArray *
without(NSArray *items, const char *how)
{
	if (![items isKindOfClass:[NSArray class]]) return items;
	NSMutableArray *kept = [NSMutableArray arrayWithCapacity:items.count];
	for (id item in items) {
		note(item, how);
		if (!unwanted(item)) [kept addObject:item];
	}
	return kept.count == items.count ? items : kept;
}

/* ---- the hooks on FLFollowUpController ---- */

static BOOL (*orig_post)(id, SEL, id, NSError **);
static BOOL
my_post(id self, SEL _cmd, id item, NSError **error)
{
	if (unwanted(item)) {
		note(item, "post refused:");
		say("post of \"%s\" refused (from %s)", (get(item, @"title") ?: @"?").UTF8String, getprogname());
		if (error) *error = nil;
		return YES;
	}
	return orig_post(self, _cmd, item, error);
}

static id (*orig_pending)(id, SEL, NSError **);
static id
my_pending(id self, SEL _cmd, NSError **error)
{
	return without(orig_pending(self, _cmd, error), "pending");
}

static void (*orig_pending_c)(id, SEL, id);
static void
my_pending_c(id self, SEL _cmd, id completion)
{
	if (completion == nil) {
		orig_pending_c(self, _cmd, completion);
		return;
	}
	void (^theirs)(id, id) = [completion copy];
	orig_pending_c(self, _cmd, ^(id items, id error) { theirs(without(items, "pending"), error); });
}

static void
hook(Class cls, const char *name, IMP mine, IMP *orig)
{
	Method m = class_getInstanceMethod(cls, sel_registerName(name));
	if (m == NULL) {
		say("-[%s %s] missing", class_getName(cls), name);
		return;
	}
	*orig = method_setImplementation(m, mine);
	say("-[%s %s] hooked (%s)", class_getName(cls), name, method_getTypeEncoding(m));
}

/* ---- SpringBoard: clear the kept ones (and with them the badge) ---- */

static void sweep_once(Class cls);

static void
sweep(Class cls)
{
	@autoreleasepool {
		@try {
			sweep_once(cls);
		} @catch (NSException *e) {
			say("sweep: exception %s: %s", e.name.UTF8String ?: "?", e.reason.UTF8String ?: "");
		}
	}
}

static void
sweep_once(Class cls)
{
	{
		SEL init_client = sel_registerName("initWithClientIdentifier:");
		id all = [cls instancesRespondToSelector:init_client] ?
		    ((id (*)(id, SEL, id))objc_msgSend)([cls alloc], init_client, nil) : [[cls alloc] init];
		SEL pending = sel_registerName("pendingFollowUpItems:");
		if (all == nil || orig_pending == NULL || ![all respondsToSelector:pending]) return;
		NSError *err = nil;
		NSArray *items = orig_pending(all, pending, &err);
		if (![items isKindOfClass:[NSArray class]]) {
			say("sweep: pending items not read (%s)", err.description.UTF8String ?: "nil");
			return;
		}
		for (id item in items) {
			note(item, "kept");
			if (!unwanted(item)) continue;
			NSString *client = get(item, @"clientIdentifier"), *ident = get(item, @"uniqueIdentifier");
			if (ident == nil) continue;
			id owner = client != nil && [cls instancesRespondToSelector:sel_registerName("initWithClientIdentifier:")] ?
			    ((id (*)(id, SEL, id))objc_msgSend)([cls alloc], sel_registerName("initWithClientIdentifier:"), client) : all;
			SEL clear = sel_registerName("clearPendingFollowUpItemsWithUniqueIdentifiers:error:");
			if (![owner respondsToSelector:clear]) {
				say("sweep: no clearPendingFollowUpItemsWithUniqueIdentifiers:error:");
				return;
			}
			NSError *e = nil;
			BOOL ok = ((BOOL (*)(id, SEL, id, NSError **))objc_msgSend)(owner, clear, @[ident], &e);
			static int told;
			if (told++ < 20) say("sweep: cleared %s (client %s): %s %s", ident.UTF8String, (client ?: @"?").UTF8String,
			    ok ? "ok" : "FAILED", ok ? "" : e.description.UTF8String ?: "");
		}
	}
}

/*
 * ---- accountsd: the "Apple Account Verification" alerts (12-01) ----
 * "Enter the password for <id> in Settings", 3-4 at every unlock: the account's credentials are not here, every daemon
 * that wants them asks accountsd to renew them (-[ACDAuthenticationPluginManager renewCredentialsForAccount:...]), and
 * accountsd asks the user. Its alerts go through +[ACDUserNotification showUserNotificationWithTitle:message:...]: those
 * whose title says Verification, or whose message wants a password in Settings, are not shown (their completion is not
 * called: the renewal ends at accountsd's own time limit, as an unanswered alert would). Logged: the title only (the
 * message has the Apple ID in it), and each renewal request: who asks (account type).
 */
static BOOL
nag(NSString *title, NSString *message)
{
	return [title localizedCaseInsensitiveContainsString:@"Verification"] ||
	    ([message localizedCaseInsensitiveContainsString:@"password"] && [message localizedCaseInsensitiveContainsString:@"Settings"]);
}

static void (*orig_un5)(id, SEL, id, id, id, id, id);
static void
my_un5(id self, SEL _cmd, id title, id message, id cancel, id other, id completion)
{
	if (nag(title, message)) {
		say("alert \"%s\" NOT shown", [title description].UTF8String ?: "?");
		return;
	}
	say("alert \"%s\" shown", [title description].UTF8String ?: "?");
	orig_un5(self, _cmd, title, message, cancel, other, completion);
}

static void (*orig_un6)(id, SEL, id, id, id, id, uintptr_t, id);
static void
my_un6(id self, SEL _cmd, id title, id message, id cancel, id other, uintptr_t level, id completion)
{
	if (nag(title, message)) {
		say("alert \"%s\" (level) NOT shown", [title description].UTF8String ?: "?");
		return;
	}
	say("alert \"%s\" (level) shown", [title description].UTF8String ?: "?");
	orig_un6(self, _cmd, title, message, cancel, other, level, completion);
}

static void (*orig_renew)(id, SEL, id, id, id, id);
static void
my_renew(id self, SEL _cmd, id account, id store, id options, id completion)
{
	static int told;
	id type = [account respondsToSelector:@selector(accountType)] ? [account valueForKey:@"accountType"] : nil;
	id typeid = [type respondsToSelector:@selector(identifier)] ? [type valueForKey:@"identifier"] : nil;
	NSString *keys = [options isKindOfClass:[NSDictionary class]] ?
	    [[(NSDictionary *)options allKeys] componentsJoinedByString:@","] : @"-";
	if (told++ < 40) say("renewal asked: %s, options %s", [typeid description].UTF8String ?: "?", keys.UTF8String);
	orig_renew(self, _cmd, account, store, options, completion);
}

static void
hook_class(Class meta, const char *name, IMP mine, IMP *orig, unsigned args)
{
	Method m = class_getInstanceMethod(meta, sel_registerName(name));
	if (m == NULL) {
		say("%s missing", name);
		return;
	}
	if (method_getNumberOfArguments(m) != args) {
		say("%s has %u arguments, not %u: left alone", name, method_getNumberOfArguments(m), args);
		return;
	}
	*orig = method_setImplementation(m, mine);
	say("%s hooked (%s)", name, method_getTypeEncoding(m));
}

static void
in_accountsd(void)
{
	Class un = objc_getClass("ACDUserNotification"), pm = objc_getClass("ACDAuthenticationPluginManager");

	if (un != Nil) {
		hook_class(object_getClass(un), "showUserNotificationWithTitle:message:cancelButtonTitle:otherButtonTitle:withCompletionBlock:",
		    (IMP)my_un5, (IMP *)&orig_un5, 7);
		hook_class(object_getClass(un),
		    "showUserNotificationWithTitle:message:cancelButtonTitle:otherButtonTitle:level:withCompletionBlock:",
		    (IMP)my_un6, (IMP *)&orig_un6, 8);
	} else {
		say("no ACDUserNotification");
	}
	if (pm != Nil) {
		hook_class(pm, "renewCredentialsForAccount:accountStore:options:completion:", (IMP)my_renew, (IMP *)&orig_renew, 6);
	}
}

/*
 * ---- SpringBoard: the alerts themselves (12-01) ----
 * accountsd's own alerts were not the ones (nothing logged there while 2 came at an unlock): some daemon raises them with
 * CFUserNotification, and every such alert is SpringBoard's SBUserNotificationAlert, activated through
 * -[SBAlertItemsController activateAlertItem:(animated:)]. One whose header is "Apple Account Verification" (or says
 * Verification and asks for a password) is not activated: it is answered "cancel" (-dismissIfNecessaryWithResponse: 3,
 * kCFUserNotificationCancelResponse), as a dismissal, so the daemon that asked does not wait. Every other alert as before.
 * Logged: the headers only (the message has the Apple ID in it).
 */
static NSString *
alert_text(id item, const char *name)
{
	SEL s = sel_registerName(name);
	if (![item respondsToSelector:s]) return nil;
	id v = ((id (*)(id, SEL))objc_msgSend)(item, s);
	return [v isKindOfClass:[NSString class]] ? v : nil;
}

static BOOL
blocked_alert(id item)
{
	static Class un;
	if (un == Nil) un = objc_getClass("SBUserNotificationAlert");
	if (un == Nil || ![item isKindOfClass:un]) return NO;
	NSString *header = alert_text(item, "alertHeader") ?: alert_text(item, "lockScreenAlertHeader");
	NSString *message = alert_text(item, "alertMessage") ?: alert_text(item, "lockScreenAlertMessage");
	BOOL block = [header localizedCaseInsensitiveContainsString:@"Apple Account Verification"] ||
	    [header localizedCaseInsensitiveContainsString:@"Apple ID Verification"] ||
	    ([header localizedCaseInsensitiveContainsString:@"Verification"] && [message localizedCaseInsensitiveContainsString:@"password"]);
	static int told;
	if (told++ < 60) say("popup \"%s\"%s", header.UTF8String ?: "(no header)", block ? ": BLOCKED" : "");
	if (block) {
		@try {
			SEL dismiss = sel_registerName("dismissIfNecessaryWithResponse:");
			if ([item respondsToSelector:dismiss]) {
				((void (*)(id, SEL, long))objc_msgSend)(item, dismiss, 3);
			} else if ([item respondsToSelector:@selector(cancel)]) {
				((void (*)(id, SEL))objc_msgSend)(item, @selector(cancel));
			}
		} @catch (NSException *e) {
			say("popup: answering it: %s", e.reason.UTF8String ?: "?");
		}
	}
	return block;
}

static void (*orig_activate)(id, SEL, id);
static void
my_activate(id self, SEL _cmd, id item)
{
	if (blocked_alert(item)) return;
	orig_activate(self, _cmd, item);
}

static void (*orig_activate_a)(id, SEL, id, BOOL);
static void
my_activate_a(id self, SEL _cmd, id item, BOOL animated)
{
	if (blocked_alert(item)) return;
	orig_activate_a(self, _cmd, item, animated);
}

static void
in_springboard(void)
{
	Class c = objc_getClass("SBAlertItemsController");
	if (c == Nil) {
		say("no SBAlertItemsController");
		return;
	}
	hook_class(c, "activateAlertItem:", (IMP)my_activate, (IMP *)&orig_activate, 3);
	hook_class(c, "activateAlertItem:animated:", (IMP)my_activate_a, (IMP *)&orig_activate_a, 4);
}

__attribute__((constructor))
static void
hakios_followup_init(void)
{
	if (strcmp(getprogname(), "accountsd") == 0) {
		in_accountsd();
	}
	if (strcmp(getprogname(), "SpringBoard") == 0) {
		in_springboard();
	}
	dlopen("/System/Library/PrivateFrameworks/FollowUp.framework/FollowUp", RTLD_NOW);
	Class cls = objc_getClass("FLFollowUpController");
	if (cls == Nil) {
		say("no FLFollowUpController");
		return;
	}
	hook(cls, "postFollowUpItem:error:", (IMP)my_post, (IMP *)&orig_post);
	hook(cls, "pendingFollowUpItems:", (IMP)my_pending, (IMP *)&orig_pending);
	hook(cls, "pendingFollowUpItemsWithCompletion:", (IMP)my_pending_c, (IMP *)&orig_pending_c);
	if (strcmp(getprogname(), "SpringBoard") == 0) {
		dispatch_source_t t = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0,
		    dispatch_get_global_queue(QOS_CLASS_UTILITY, 0));
		dispatch_source_set_timer(t, dispatch_time(DISPATCH_TIME_NOW, 20 * NSEC_PER_SEC), 60 * NSEC_PER_SEC, 5 * NSEC_PER_SEC);
		dispatch_source_set_event_handler(t, ^{ sweep(cls); });
		dispatch_resume(t);
		static dispatch_source_t keep;
		keep = t;
	}
}
