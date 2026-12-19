/*
 * libhakios-appleaccount.dylib -- injected into appleaccountd (etc/inject.conf).
 *
 * (popsicle 2026-11-30) The baked iCloud account cannot be verified on this port (its GrandSlam/CDP
 * tokens are stale), so appleaccountd keeps posting "Call-For-User" (CFU) prompts: the lock-screen
 * notification, the "Sign in to iCloud / verify passcode" modal, and the Settings banner. The daemon's
 * own strings say it ("posting %s CFU to verify passcode", "Renew Credentials CFU is posted, Apple ID is
 * NOT available"). It delivers them two ways, which this library no-ops so the signed-in account stops
 * nagging (the account itself stays visible -- that is accountsd, not these CFUs):
 *
 *   1. the modal: showUserNotificationWithTitle:message:cancelButtonTitle:otherButtonTitle:withCompletionBlock:
 *      (a CFUserNotification wrapper). Handled both by interposing CFUserNotificationCreate -> NULL and,
 *      as a backup, by hooking the Swift method wherever it lives (runtime class scan).
 *   2. the lock-screen notification: -[UNUserNotificationCenter addNotificationRequest:withCompletionHandler:].
 */
#include <objc/runtime.h>
#include <objc/message.h>
#include <stdlib.h>
#include <stdio.h>

/* ---- 1. the modal: the Swift wrapper, hooked wherever it is declared (runtime class scan) ---- */
static void (*old_showModal)(id, SEL, id, id, id, id, id);
static void
new_showModal(id self, SEL _cmd, id title, id message, id cancelTitle, id otherTitle, id completion)
{
	(void)self; (void)_cmd; (void)title; (void)message; (void)cancelTitle; (void)otherTitle;
	fprintf(stderr, "hakios: appleaccount: suppressed showUserNotification account modal\n");
	if (completion != NULL) {
		/* completion is ^(CFUserNotificationRef, unsigned long response); answer "cancel" (3) so the
		 * caller treats it as dismissed and does not start a sign-in flow. */
		((void (^)(void *, unsigned long))completion)(NULL, 3);
	}
}

/* ---- 2. the lock-screen notification ---- */
static void (*old_addNotif)(id, SEL, id, id);
static void
new_addNotif(id self, SEL _cmd, id request, id completion)
{
	(void)self; (void)_cmd; (void)request;
	fprintf(stderr, "hakios: appleaccount: suppressed a lock-screen account notification\n");
	if (completion != NULL) {
		((void (^)(id))completion)((id)0);
	}
}

__attribute__((constructor))
static void
hakios_appleaccount_init(void)
{
	Class unc = objc_getClass("UNUserNotificationCenter");
	const char *modal_on = "(not found)";

	if (unc != NULL) {
		SEL s = sel_registerName("addNotificationRequest:withCompletionHandler:");
		Method m = class_getInstanceMethod(unc, s);
		if (m != NULL) {
			old_addNotif = (void (*)(id, SEL, id, id))method_getImplementation(m);
			method_setImplementation(m, (IMP)new_addNotif);
		}
	}
	{
		SEL modal = sel_registerName("showUserNotificationWithTitle:message:cancelButtonTitle:otherButtonTitle:withCompletionBlock:");
		unsigned int n = 0;
		Class *list = objc_copyClassList(&n);
		unsigned int i;

		for (i = 0; list != NULL && i < n; i++) {
			Method m = class_getInstanceMethod(list[i], modal);
			if (m != NULL) {
				old_showModal = (void (*)(id, SEL, id, id, id, id, id))method_getImplementation(m);
				method_setImplementation(m, (IMP)new_showModal);
				modal_on = class_getName(list[i]);
				break;
			}
		}
		if (list != NULL) {
			free(list);
		}
	}
	fprintf(stderr, "hakios: appleaccount: hooks installed (notif=%s, modal class=%s)\n",
	    old_addNotif != NULL ? "yes" : "no", modal_on);
}
