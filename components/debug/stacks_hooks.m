/*
 * libhakios-stacks.dylib, part 2 (2026-12-07 21:30, DIAGNOSTIC): Jetpack Joyride stays at 40% with nothing blocked (stacks.c)
 * and airplane mode does not help: it waits for an asynchronous answer. Every request a game's loader commonly waits on is
 * logged when it is made and when (if) its answer comes, with the time since the start:
 *   "stacks: hook +T s ATT request" ... "stacks: hook +T s ATT answer status 0"
 * ATT (tracking prompt), notification authorization, Game Center authenticate handler, CloudKit account status, the iCloud
 * key-value store, StoreKit product requests and the ubiquity container. Log only; every original runs unchanged.
 */
#import <Foundation/Foundation.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <objc/runtime.h>
#include <stdarg.h>
#include <time.h>
#include <unistd.h>

extern void hakios_stacks_say(const char *fmt, ...);

static double t0;
static double now_s(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec + ts.tv_nsec / 1e9;
}
#define SAY(fmt, ...) hakios_stacks_say("stacks: hook +%.1f s " fmt, now_s() - t0, ##__VA_ARGS__)

/* (21:45) the answers to an SKProductsRequest come to its delegate: its class's methods, hooked once per class */
static BOOL store_answered;

static void hook_store_delegate(Class c)
{
	static NSMutableSet *done;
	@synchronized([NSObject class]) {
		if (!done) done = [NSMutableSet set];
		NSString *key = @(class_getName(c));
		if ([done containsObject:key]) return;
		[done addObject:key];
	}
	Method m;
	if ((m = class_getInstanceMethod(c, sel_getUid("productsRequest:didReceiveResponse:")))) {
		IMP o = method_getImplementation(m);
		method_setImplementation(m, imp_implementationWithBlock(^(id self, id req, id resp) {
			store_answered = YES;
			NSArray *ok = [resp valueForKey:@"products"], *bad = [resp valueForKey:@"invalidProductIdentifiers"];
			SAY("StoreKit answer: %lu products, %lu invalid ids", (unsigned long)ok.count, (unsigned long)bad.count);
			((void (*)(id, SEL, id, id))o)(self, sel_getUid("productsRequest:didReceiveResponse:"), req, resp);
		}));
	}
	if ((m = class_getInstanceMethod(c, sel_getUid("request:didFailWithError:")))) {
		IMP o = method_getImplementation(m);
		method_setImplementation(m, imp_implementationWithBlock(^(id self, id req, NSError *e) {
			store_answered = YES;
			SAY("StoreKit answer: FAILED %s", e.description.UTF8String);
			((void (*)(id, SEL, id, id))o)(self, sel_getUid("request:didFailWithError:"), req, e);
		}));
	}
	if ((m = class_getInstanceMethod(c, sel_getUid("requestDidFinish:")))) {
		IMP o = method_getImplementation(m);
		method_setImplementation(m, imp_implementationWithBlock(^(id self, id req) {
			SAY("StoreKit request finished");
			((void (*)(id, SEL, id))o)(self, sel_getUid("requestDidFinish:"), req);
		}));
	}
	hakios_stacks_say("stacks: hook on the StoreKit delegate %s", class_getName(c));
}

/* one hook per (class, selector, instance/class); installed once, as soon as the class exists */
struct hook {
	const char *cls, *sel;
	BOOL meta;
	id (^make)(IMP orig);
	BOOL done;
};

typedef void (^StatusBlock)(NSUInteger);
typedef void (^BoolErrBlock)(BOOL, NSError *);
typedef void (^VCErrBlock)(id, NSError *);
typedef void (^IntErrBlock)(NSInteger, NSError *);

static struct hook hooks[] = {
	{ "ATTrackingManager", "requestTrackingAuthorizationWithCompletionHandler:", YES, ^id(IMP orig) {
		return ^(id self, StatusBlock h) {
			SAY("ATT request (tracking prompt)");
			StatusBlock w = h ? ^(NSUInteger s) { SAY("ATT answer status %lu", (unsigned long)s); h(s); } : nil;
			((void (*)(id, SEL, id))orig)(self, sel_getUid("requestTrackingAuthorizationWithCompletionHandler:"), w);
		};
	}, NO },
	{ "ATTrackingManager", "trackingAuthorizationStatus", YES, ^id(IMP orig) {
		return ^NSUInteger(id self) {
			NSUInteger s = ((NSUInteger (*)(id, SEL))orig)(self, sel_getUid("trackingAuthorizationStatus"));
			static int n;
			if (n++ < 5) SAY("ATT status asked: %lu", (unsigned long)s);
			return s;
		};
	}, NO },
	{ "UNUserNotificationCenter", "requestAuthorizationWithOptions:completionHandler:", NO, ^id(IMP orig) {
		return ^(id self, NSUInteger opts, BoolErrBlock h) {
			SAY("notifications authorization request (options %#lx)", (unsigned long)opts);
			BoolErrBlock w = h ? ^(BOOL g, NSError *e) { SAY("notifications answer granted %d error %s", g, e ? e.description.UTF8String : "none"); h(g, e); } : nil;
			((void (*)(id, SEL, NSUInteger, id))orig)(self, sel_getUid("requestAuthorizationWithOptions:completionHandler:"), opts, w);
		};
	}, NO },
	{ "GKLocalPlayer", "setAuthenticateHandler:", NO, ^id(IMP orig) {
		return ^(id self, VCErrBlock h) {
			SAY("Game Center authenticate handler set");
			VCErrBlock w = h ? ^(id vc, NSError *e) { SAY("Game Center answer: view controller %s, error %s", vc ? "YES" : "no", e ? e.description.UTF8String : "none"); h(vc, e); } : nil;
			((void (*)(id, SEL, id))orig)(self, sel_getUid("setAuthenticateHandler:"), w);
		};
	}, NO },
	{ "CKContainer", "accountStatusWithCompletionHandler:", NO, ^id(IMP orig) {
		return ^(id self, IntErrBlock h) {
			SAY("CloudKit account status request");
			IntErrBlock w = h ? ^(NSInteger s, NSError *e) { SAY("CloudKit answer status %ld error %s", (long)s, e ? e.description.UTF8String : "none"); h(s, e); } : nil;
			((void (*)(id, SEL, id))orig)(self, sel_getUid("accountStatusWithCompletionHandler:"), w);
		};
	}, NO },
	{ "NSUbiquitousKeyValueStore", "synchronize", NO, ^id(IMP orig) {
		return ^BOOL(id self) {
			double a = now_s();
			BOOL r = ((BOOL (*)(id, SEL))orig)(self, sel_getUid("synchronize"));
			SAY("iCloud key-value synchronize -> %d (%.0f ms)", r, (now_s() - a) * 1000);
			return r;
		};
	}, NO },
	{ "NSFileManager", "URLForUbiquityContainerIdentifier:", NO, ^id(IMP orig) {
		return ^id(id self, NSString *ident) {
			double a = now_s();
			id r = ((id (*)(id, SEL, id))orig)(self, sel_getUid("URLForUbiquityContainerIdentifier:"), ident);
			SAY("ubiquity container %s -> %s (%.0f ms)", ident ? ident.UTF8String : "(default)", r ? "a URL" : "nil", (now_s() - a) * 1000);
			return r;
		};
	}, NO },
	{ "SKProductsRequest", "start", NO, ^id(IMP orig) {
		return ^(id self) {
			id d = [self valueForKey:@"delegate"];
			SAY("StoreKit products request started (delegate %s)", class_getName(object_getClass(d)));
			if (d) hook_store_delegate(object_getClass(d));
			__block BOOL *answered = &store_answered;
			dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 20 * NSEC_PER_SEC), dispatch_get_global_queue(0, 0), ^{
				if (!*answered) SAY("StoreKit products request: NO answer after 20 s");
			});
			((void (*)(id, SEL))orig)(self, sel_getUid("start"));
		};
	}, NO },
	{ "SKPaymentQueue", "addTransactionObserver:", NO, ^id(IMP orig) {
		return ^(id self, id obs) {
			SAY("StoreKit transaction observer added (%s)", class_getName(object_getClass(obs)));
			((void (*)(id, SEL, id))orig)(self, sel_getUid("addTransactionObserver:"), obs);
		};
	}, NO },
	{ "SKPaymentQueue", "restoreCompletedTransactions", NO, ^id(IMP orig) {
		return ^(id self) {
			SAY("StoreKit restoreCompletedTransactions");
			((void (*)(id, SEL))orig)(self, sel_getUid("restoreCompletedTransactions"));
		};
	}, NO },
	{ "UIApplication", "registerForRemoteNotifications", NO, ^id(IMP orig) {
		return ^(id self) {
			SAY("registerForRemoteNotifications");
			((void (*)(id, SEL))orig)(self, sel_getUid("registerForRemoteNotifications"));
		};
	}, NO },
};

static void install(void)
{
	for (size_t i = 0; i < sizeof(hooks) / sizeof(hooks[0]); i++) {
		struct hook *h = &hooks[i];
		if (h->done) continue;
		Class c = objc_getClass(h->cls);
		if (!c) continue;
		if (h->meta) c = object_getClass(c);
		Method m = class_getInstanceMethod(c, sel_getUid(h->sel));
		if (!m) continue;
		h->done = YES;
		IMP orig = method_getImplementation(m);
		method_setImplementation(m, imp_implementationWithBlock(h->make(orig)));
		hakios_stacks_say("stacks: hook on %s%s %s", h->meta ? "+" : "-", h->cls, h->sel);
	}
}

static void added(const struct mach_header *mh, intptr_t slide)
{
	(void)mh; (void)slide;
	install();
}

__attribute__((constructor)) static void hooks_start(void)
{
	t0 = now_s();
	install();
	_dyld_register_func_for_add_image(added);
	/* the observers' answers: the delegate side of StoreKit and the key-value store's change notification */
	[[NSNotificationCenter defaultCenter] addObserverForName:@"NSUbiquitousKeyValueStoreDidChangeExternallyNotification" object:nil
	    queue:nil usingBlock:^(NSNotification *n) { SAY("iCloud key-value changed externally: %s", n.userInfo.description.UTF8String); }];
	[[NSNotificationCenter defaultCenter] addObserverForName:@"GKPlayerAuthenticationDidChangeNotificationName" object:nil
	    queue:nil usingBlock:^(NSNotification *n) { (void)n; SAY("Game Center authentication changed"); }];
}
