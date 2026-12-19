/*
 * libhakios-bt.dylib: music over Bluetooth that fits the controller's serial line, built into the system (the kernel puts it into
 * bluetoothd and audiomxd: etc/inject.conf). 2026-11-24, for iOS 27 (24A437): 16.5's tweak Enable Bluetooth 1.3
 * (com.ioshyper.bluetooth, ~/port/tweaks/EnableBluetooth) with 24A437's addresses.
 *
 * The line is stuck at 115200 baud and carries about 11000 bytes a second; bluetoothd sends AAC at up to 256 kbit/s, three
 * times that. So:
 *
 * 1. bluetoothd has debug settings for it (com.apple.MobileBluetooth.debug, a dictionary per section):
 *        A2DP = { DisableAAC = "TRUE"; DisableAACELD = "TRUE"; SBCBitpool = 8 (a NUMBER) }
 *    read (CFPreferencesCopyAppValue, 0x100039234) only when its settings object's virtual function 1 says so: 0x100011434, "b
 *    os_variant_has_internal_diagnostics(com.apple.bluetooth)", false on a customer build. That ONE entry of the object's table
 *    (0x100bb1f28) is replaced by a function that says yes. The settings themselves are written here as well, where they
 *    differ: /private/var is the phone's own and is not made from the image at each boot any more.
 *
 * 2. MONO: the same bytes for one channel instead of two. bluetoothd tells the headphones the format and works out the frame
 *    length, both fixed for joint stereo in its code: the first configuration byte (0x11 at 48 kHz, 0x21 at 44.1 kHz -> 0x18,
 *    0x28) where a stream is configured (0x1005bd1c4) and configured again (0x1005bebf8), and 2 * bitpool + 13 (0x1005bf2ac)
 *    -> 2 * bitpool + 8. audiomxd encodes: BTAudioHALPlugin's SBCEncoder (0x3db40) makes an AudioConverter whose output format
 *    is a literal (0x86800) with 2 channels -> 1; it sets joint stereo only "if 2 channels".
 *    All or none: every word is checked first, and so is the plug-in's file on the disk.
 *
 * 3. NO CONTROLLER (2026-11-25): bluetoothd ends with status 0 when the kernel has published no service "bluetooth" (bt= off, the chip
 *    silent, or its firmware still on its way), without taking what is queued on its Mach services; launchd starts it again for the
 *    same messages, and a client that asks synchronously waits for ever: Settings' main thread, in -[CBManager sharedPairingAgent]
 *    -> xpc_connection_send_message_with_reply_sync, until the watchdog ends it. So without the service bluetoothd is not let reach
 *    its main(): its Mach services are taken here, each message that wants an answer gets one with nothing in it but a failed
 *    result (a little later, so that a client that asks again at once does not spin: a connection refused, audiomxd asks
 *    thousands of times a second), and when the service comes the process ends with status 1: launchd starts it anew.
 *
 * On another build nothing matches, nothing is changed, and the log says so. Lines on /dev/console: "hakios-bt: ...".
 */
#import <Foundation/Foundation.h>
#import <mach-o/dyld.h>
#import <mach/mach.h>
#include <crt_externs.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <libkern/OSCacheControl.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

/* bluetoothd, 24A437 (addresses as linked) */
#define VTABLE_ENTRY    0x100bb1f28ULL
#define ENTRY_NOW       0x100011434ULL
static const struct { uint64_t address; uint32_t now, mono; const char *what; } mono[] = {
	{ 0x1005bd1c4ULL, 0x52800228, 0x52800308, "configuration byte, 48 kHz" },           /* mov w8, #0x11 -> #0x18 */
	{ 0x1005bd1c8ULL, 0x52800429, 0x52800509, "configuration byte, 44.1 kHz" },         /* mov w9, #0x21 -> #0x28 */
	{ 0x1005bebf8ULL, 0x52800228, 0x52800308, "configuration byte, 48 kHz (again)" },
	{ 0x1005bebfcULL, 0x52800429, 0x52800509, "configuration byte, 44.1 kHz (again)" },
	{ 0x1005bf2acULL, 0x11003514, 0x11002114, "frame length" },                         /* add w20, w8, #0xd -> #8 */
};
#define MONO_WORDS      (sizeof(mono) / sizeof(mono[0]))

/* BTAudioHALPlugin, 24A437 (offsets in its image and in its file: __TEXT is at 0 in both) */
#define HAL_FILE        "/System/Library/Audio/Plug-Ins/HAL/BTAudioHALPlugin.driver/BTAudioHALPlugin"
#define HAL_CHANNELS    0x86804u
#define HAL_FORMAT      0x86810u
#define HAL_SBC         0x73626320u             /* 'sbc ' */

static void
say(const char *format, ...)
{
	char line[300];
	int n = snprintf(line, sizeof(line), "hakios-bt: %s[%d]: ", getprogname(), getpid()), fd;
	va_list ap;

	va_start(ap, format);
	n += vsnprintf(line + n, sizeof(line) - (size_t)n, format, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 2) {
		n = sizeof(line) - 2;
	}
	line[n++] = '\n';
	if ((fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK)) >= 0) {
		(void)write(fd, line, (size_t)n);
		close(fd);
	}
	(void)write(2, line, (size_t)n);        /* (12-09) a launchd job's stderr is the log */
}

/* SIZE bytes at ADDRESS (within a page) replaced */
static bool
put(uintptr_t address, const void *bytes, size_t size, bool text, const char *what)
{
	vm_address_t page = (vm_address_t)address & ~(vm_address_t)(vm_page_size - 1);
	kern_return_t kr = vm_protect(mach_task_self(), page, vm_page_size, false, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);

	if (kr != KERN_SUCCESS) {
		say("%s: the page could not be made writable (%d): left alone", what, kr);
		return false;
	}
	memcpy((void *)address, bytes, size);
	kr = vm_protect(mach_task_self(), page, vm_page_size, false, VM_PROT_READ | (text ? VM_PROT_EXECUTE : 0));
	if (text) {
		sys_icache_invalidate((void *)address, size);
	}
	if (kr != KERN_SUCCESS) {
		say("%s: the page's protection could not be put back (%d)", what, kr);
	}
	return true;
}

/* ---- no controller ------------------------------------------------------------------------------------------------ */

/* (theos' SDK has no <xpc/xpc.h>: the few functions used here, as libxpc in libSystem exports them) */
typedef void *bt_xpc_t;
#if !defined(__XPC_H__)
extern const struct _xpc_type_s _xpc_type_dictionary, _xpc_type_connection;
extern const struct _xpc_type_s *xpc_get_type(bt_xpc_t object);
extern bt_xpc_t xpc_dictionary_create_reply(bt_xpc_t original);
extern bt_xpc_t xpc_dictionary_get_remote_connection(bt_xpc_t dictionary);
extern void xpc_dictionary_set_uint64(bt_xpc_t dictionary, const char *key, uint64_t value);
extern void xpc_connection_send_message(bt_xpc_t connection, bt_xpc_t message);
extern void xpc_connection_set_event_handler(bt_xpc_t connection, void (^handler)(bt_xpc_t object));
extern void xpc_connection_resume(bt_xpc_t connection);
extern bt_xpc_t xpc_retain(bt_xpc_t object);
extern void xpc_release(bt_xpc_t object);
#endif
extern bt_xpc_t bt_mach_service(const char *name, dispatch_queue_t queue, uint64_t flags)
    __asm__("_xpc_connection_create_mach_service");
#define BT_LISTENER     (1ull << 0)     /* XPC_CONNECTION_MACH_SERVICE_LISTENER */
#define BT_ANSWER_MS    20

/* com.apple.bluetoothd's MachServices, 24A437 */
static const char *const bt_services[] = {
	"com.apple.server.bluetooth", "com.apple.server.bluetooth.le.att.xpc", "com.apple.server.bluetooth.le.pipe.xpc",
	"com.apple.server.bluetooth.classic.xpc", "com.apple.server.bluetooth.general.xpc",
	"com.apple.server.bluetooth.bbprovider.xpc", "com.apple.bluetooth.xpc", "com.apple.bluetooth.cloudkit.xpc",
	"com.apple.BTAudioHALPlugin.xpc", "com.apple.wirelessproxd", "com.apple.ExposureNotification",
	"com.apple.ULLAConcierge.xpc.diagnostics", "com.apple.bluetooth.BTPacketLogger", "com.apple.bluetooth.BTPacketLogger.ios",
	"com.apple.usernotifications.delegate.com.apple.ExposureNotification.UserNotification",
};

/* the kernel's service "bluetooth" (board_bt_publish): true when it is there, or when that cannot be told. (IOKit by name: audiomxd
 * has this library too, and bluetoothd has IOKit itself.) */
static bool
controller_there(void)
{
	static CFMutableDictionaryRef (*named)(const char *);
	static mach_port_t (*matching)(mach_port_t, CFDictionaryRef);
	mach_port_t service;

	if (matching == NULL) {
		named = (CFMutableDictionaryRef (*)(const char *))dlsym(RTLD_DEFAULT, "IOServiceNameMatching");
		matching = (mach_port_t (*)(mach_port_t, CFDictionaryRef))dlsym(RTLD_DEFAULT, "IOServiceGetMatchingService");
	}
	if (named == NULL || matching == NULL) {
		return true;
	}
	service = matching(MACH_PORT_NULL, named("bluetooth"));
	if (service == MACH_PORT_NULL) {
		return false;
	}
	mach_port_deallocate(mach_task_self(), service);
	return true;
}

static void
answer_without_controller(bt_xpc_t message, dispatch_queue_t queue)
{
	bt_xpc_t peer = xpc_dictionary_get_remote_connection(message), reply;

	if (peer == NULL || (reply = xpc_dictionary_create_reply(message)) == NULL) {
		return;                         /* (it wants no answer) */
	}
	xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 1);         /* (MobileBluetooth's: failed; the others read nothing) */
	xpc_retain(peer);
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, BT_ANSWER_MS * (int64_t)NSEC_PER_MSEC), queue, ^{
		xpc_connection_send_message(peer, reply);
		xpc_release(reply);
		xpc_release(peer);
	});
}

/*
 * bluetoothd has begun with a controller more than five times within three minutes: it fails on it (launchd begins it again every ten
 * seconds, all day: heat, and Settings waiting for it). The times are kept beside its debug settings, with the boot they are of.
 */
static bool
too_many_starts(void)
{
	CFStringRef domain = CFSTR("com.apple.MobileBluetooth.debug"), key = CFSTR("HakiosStarts");
	char boot[64] = "";
	size_t size = sizeof(boot);
	NSNumber *now = @(clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) / NSEC_PER_SEC);
	NSMutableArray *times = [NSMutableArray array];
	NSDictionary *kept;

	if (sysctlbyname("kern.bootsessionuuid", boot, &size, NULL, 0) != 0 || boot[0] == 0) {
		return false;                   /* (the times could be another boot's) */
	}
	boot[sizeof(boot) - 1] = 0;
	kept = CFBridgingRelease(CFPreferencesCopyAppValue(key, domain));
	if ([kept isKindOfClass:[NSDictionary class]] && [kept[@"boot"] isEqual:@(boot)] && [kept[@"at"] isKindOfClass:[NSArray class]]) {
		for (NSNumber *then in kept[@"at"]) {
			if ([then isKindOfClass:[NSNumber class]] && now.unsignedLongLongValue < then.unsignedLongLongValue + 180) {
				[times addObject:then];
			}
		}
	}
	[times addObject:now];
	CFPreferencesSetAppValue(key, (__bridge CFPropertyListRef)@{ @"boot": @(boot), @"at": times }, domain);
	(void)CFPreferencesAppSynchronize(domain);
	say("start %u with a controller within three minutes", (unsigned)times.count);
	return times.count > 5;
}

/* in bluetoothd before its main(): comes back only when there is a controller, and bluetoothd has not failed on it again and again */
static void
without_controller(void)
{
	dispatch_queue_t queue;
	bool failing = false;

	if (controller_there() && !(failing = too_many_starts())) {
		return;
	}
	queue = dispatch_queue_create("hakios-bt.none", DISPATCH_QUEUE_SERIAL);
	for (unsigned i = 0; i < sizeof(bt_services) / sizeof(bt_services[0]); i++) {
		bt_xpc_t listener = bt_mach_service(bt_services[i], queue, BT_LISTENER);

		if (listener == NULL) {
			continue;
		}
		xpc_connection_set_event_handler(listener, ^(bt_xpc_t peer) {
			if (xpc_get_type(peer) != &_xpc_type_connection) {
				return;
			}
			xpc_connection_set_event_handler(peer, ^(bt_xpc_t message) {
				if (xpc_get_type(message) == &_xpc_type_dictionary) {
					answer_without_controller(message, queue);
				}
			});
			xpc_connection_resume(peer);
		});
		xpc_connection_resume(listener);
	}
	if (failing) {
		say("bluetoothd FAILED on the controller five times in three minutes: its %u Mach services are answered with nothing, and it is "
		    "tried again in ten minutes", (unsigned)(sizeof(bt_services) / sizeof(bt_services[0])));
		sleep(600);
	} else {
		say("no controller (no service \"bluetooth\"): its %u Mach services are answered with nothing until there is one",
		    (unsigned)(sizeof(bt_services) / sizeof(bt_services[0])));
		while (!controller_there()) {
			sleep(2);
		}
	}
	say("the controller is there: bluetoothd begins anew");
	_exit(1);                               /* (launchd's KeepAlive: SuccessfulExit false) */
}

static int
debug_settings_allowed(void *settings)
{
	(void)settings;
	return 1;
}

/* the plug-in's file holds what audiomxd's half of this library will look for */
static bool
plugin_as_expected(void)
{
	uint32_t channels = 0, format = 0;
	int fd = open(HAL_FILE, O_RDONLY);
	bool good = fd >= 0 && pread(fd, &channels, 4, HAL_CHANNELS) == 4 && pread(fd, &format, 4, HAL_FORMAT) == 4 &&
	    channels == 2 && format == HAL_SBC;

	if (fd >= 0) {
		close(fd);
	}
	return good;
}

/* the settings, written when they are not there as wanted (cfprefsd keeps them in /private/var/mobile) */
static void
settings(unsigned bitpool)
{
	CFStringRef domain = CFSTR("com.apple.MobileBluetooth.debug");
	NSDictionary *a2dp = @{ @"DisableAAC": @"TRUE", @"DisableAACELD": @"TRUE", @"SBCBitpool": @(bitpool) };
	NSDictionary *scan = @{ @"DisableLowPowerCoreScan": @"TRUE" };
	NSDictionary *wanted = @{ @"A2DP": a2dp, @"LowPowerCoreScan": scan };
	bool changed = false;

	for (NSString *section in wanted) {
		id now = CFBridgingRelease(CFPreferencesCopyAppValue((__bridge CFStringRef)section, domain));

		if (![now isEqual:wanted[section]]) {
			CFPreferencesSetAppValue((__bridge CFStringRef)section, (__bridge CFPropertyListRef)wanted[section], domain);
			changed = true;
		}
	}
	if (changed) {
		say("settings written (SBC, bitpool %u): %s", bitpool, CFPreferencesAppSynchronize(domain) ? "kept" : "NOT KEPT");
	} else {
		say("settings as wanted already (SBC, bitpool %u)", bitpool);
	}
}

/*
 * (12-09) bluetoothd's HCI transport records: the stack's shutdown (Bluetooth turned off, "Terminating stack...") calls the
 * record's +0x60 without a check. H4BC's sets a "terminating" byte and returns; H4's -- the transport our kernel names
 * (transport-encoding 1) -- is 0: pc 0, bluetoothd crashed at every off and Bluetooth did not come back. One that returns.
 */
#define H4_RECORD       0x100c1c460ULL  /* 24A437 */
#define H4_TERMINATING  0x60

static void
h4_terminating(void)
{
}

static void
h4_fix(intptr_t slide)
{
	uint64_t *record = (uint64_t *)(uintptr_t)(H4_RECORD + (uint64_t)slide);
	uint64_t *slot = (uint64_t *)((uintptr_t)record + H4_TERMINATING);
	const char *name = (const char *)(uintptr_t)record[1];
	uintptr_t fn = (uintptr_t)&h4_terminating;

#if __has_feature(ptrauth_calls)
	fn = (uintptr_t)__builtin_ptrauth_strip((void *)fn, 0);  /* bluetoothd branches to it with a plain br */
#endif
	say("H4 transport: record %p, name %s, entry %#llx", (void *)record, name != NULL ? name : "-", (unsigned long long)*slot);
	if (name == NULL || strcmp(name, "H4") != 0 || *slot != 0) {
		say("H4 transport: not as expected: nothing changed");
		return;
	}
	vm_address_t page = (vm_address_t)slot & ~(vm_address_t)(vm_page_size - 1);
	kern_return_t kr = vm_protect(mach_task_self(), page, vm_page_size, false, VM_PROT_READ | VM_PROT_WRITE);

	if (kr != KERN_SUCCESS) {
		say("H4 transport: the page could not be made writable (%d): nothing changed", kr);
		return;
	}
	*slot = (uint64_t)fn;
	say("H4 transport: h4 slot written (%#llx): Bluetooth off no longer crashes bluetoothd", (unsigned long long)*slot);
}

static void
in_bluetoothd(void)
{
	intptr_t slide = 0;
	bool found = false, mono_done = false;

	/* the program's own image, by its name: image 0 may be an inserted library */
	for (uint32_t i = 0; i < _dyld_image_count() && !found; i++) {
		const char *name = _dyld_get_image_name(i);
		size_t n = name != NULL ? strlen(name) : 0;

		if (n >= 11 && strcmp(name + n - 11, "/bluetoothd") == 0) {
			slide = _dyld_get_image_vmaddr_slide(i);
			found = true;
		}
	}
	if (!found) {
		say("the program's image was not found: nothing changed");
		return;
	}
	h4_fix(slide);
	uintptr_t *entry = (uintptr_t *)(uintptr_t)(VTABLE_ENTRY + (uint64_t)slide);
	uintptr_t expected = (uintptr_t)(ENTRY_NOW + (uint64_t)slide), yes = (uintptr_t)&debug_settings_allowed;

	if (*entry != expected) {
		say("another bluetoothd (the entry holds %#lx, not %#lx): nothing changed", (unsigned long)*entry, (unsigned long)expected);
		return;
	}
	if (!put((uintptr_t)entry, &yes, sizeof(yes), false, "the settings' table")) {
		return;
	}
	say("debug settings allowed: the A2DP section of com.apple.MobileBluetooth.debug is read now");

	unsigned good = 0;

	for (unsigned i = 0; i < MONO_WORDS; i++) {
		good += *(uint32_t *)(uintptr_t)(mono[i].address + (uint64_t)slide) == mono[i].now;
	}
	if (good != MONO_WORDS || !plugin_as_expected()) {
		say("mono: %u of %u words as expected, the plug-in %s: stereo stays", good, (unsigned)MONO_WORDS,
		    plugin_as_expected() ? "too" : "not");
	} else {
		mono_done = true;
		for (unsigned i = 0; i < MONO_WORDS && mono_done; i++) {
			mono_done = put((uintptr_t)(mono[i].address + (uint64_t)slide), &mono[i].mono, 4, true, mono[i].what);
		}
		say("mono: %s", mono_done ? "SBC is configured as mono (frame length 2 * bitpool + 8)" : "NOT ALL WORDS REPLACED");
	}
	/* mono, bitpool 8: 9700 bytes/s at 48 kHz (and the AirPods Pro's own minimum). Joint stereo fits with 6 only (10100). */
	settings(mono_done ? 8 : 6);
}

/* audiomxd: the plug-in is loaded some time after us */
static void
image_added(const struct mach_header *header, intptr_t slide)
{
	Dl_info info;
	uintptr_t base = (uintptr_t)header;
	uint32_t one = 1;
	size_t n;

	(void)slide;
	if (dladdr(header, &info) == 0 || info.dli_fname == NULL) {
		return;
	}
	n = strlen(info.dli_fname);
	if (n < 17 || strcmp(info.dli_fname + n - 17, "/BTAudioHALPlugin") != 0) {
		return;
	}
	if (*(uint32_t *)(base + HAL_FORMAT) != HAL_SBC || *(uint32_t *)(base + HAL_CHANNELS) != 2) {
		say("mono: another BTAudioHALPlugin (%#x %#x): its encoder stays stereo", *(uint32_t *)(base + HAL_FORMAT),
		    *(uint32_t *)(base + HAL_CHANNELS));
		return;
	}
	if (put(base + HAL_CHANNELS, &one, 4, true, "mono, the encoder's channel count")) {
		say("mono: the SBC encoder's output format has 1 channel");
	}
}

#ifdef HAKIOS_BT_OSLOG
/*
 * (diagnostic builds only, -DHAKIOS_BT_OSLOG) bluetoothd's own os_log on /dev/console without a new system image: its job's
 * environment is in the system image's jobs26 (mkjobs.py OSLOG). libsystem_trace reads the variables while libSystem starts,
 * before this constructor, so the program begins again (execv: the same process, launchd sees nothing) with them set.
 */
static void
relaunch_with_log(void)
{
	char path[1024];
	uint32_t size = sizeof(path);

	if (getenv("HAKIOS_BT_OSLOG") != NULL || _NSGetExecutablePath(path, &size) != 0) {
		return;
	}
	setenv("OS_ACTIVITY_DT_MODE", "YES", 1);
	setenv("ACTIVITY_LOG_STDERR", "1", 1);
	setenv("CFLOG_FORCE_STDERR", "1", 1);
	setenv("HAKIOS_BT_OSLOG", "1", 1);
	say("diagnostic: bluetoothd begins again with its os_log on the console");
	execv(path, *_NSGetArgv());
	say("diagnostic: execv %s: %s", path, strerror(errno));
}
#endif

__attribute__((constructor))
static void
hakios_bt_init(void)
{
	const char *name = getprogname();

	if (name != NULL && strcmp(name, "bluetoothd") == 0) {
		say("loaded");
#ifdef HAKIOS_BT_OSLOG
		relaunch_with_log();
#endif
		@autoreleasepool {
			without_controller();
			in_bluetoothd();
		}
	} else if (name != NULL && strcmp(name, "audiomxd") == 0) {
		_dyld_register_func_for_add_image(image_added);         /* (called for the images already there, too) */
	}
}
