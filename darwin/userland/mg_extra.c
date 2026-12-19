/*
 * (iOS 27 copy: ~/port/hakios27/darwin/userland/mg_extra.c, made by work mg27.py from 16.5's userland/src/mg_extra.c)
 *
 * mg_extra (2026-11-15): one answer of MobileGestalt's changed in its cache's "CacheExtra", the dictionary libMobileGestalt
 * looks in before its own cached answers -- what Nugget / MisakaX / DynamicCowTS do on a real iPhone.
 *
 * The Dynamic Island: CacheExtra["oPeik/9e8lQWMszEjbPzng"] is a DICTIONARY (the artwork traits: subtype, idiom, scale ...),
 * and only its "ArtworkDeviceSubType" is changed -- 2556 the iPhone 14 Pro's, 2796 the 14 Pro Max's -- as DynamicCowTS does
 * (github matteozappia/DynamicCowTS, ContentView.swift replacePlistData). The first version of this program replaced the whole
 * dictionary with a bare number, and backboardd, left with no artwork traits, aborted every 10 s (2026-11-15 22:20).
 *
 *   mg_extra [-w SECONDS] KEY VALUE            CacheExtra[KEY] = VALUE (an integer), "-" takes KEY out
 *   mg_extra [-w SECONDS] KEY SUBKEY VALUE     CacheExtra[KEY][SUBKEY] = VALUE in the dictionary that is there (never made)
 *   mg_extra [-w SECONDS] island PREFS         the island as Enable Dynamic Island's settings say (PREFS: its plist; keys
 *                                              enabled = bool, default YES; model = 2556 or 2796, default 2796); the subtype
 *                                              there before is kept in /var/tmp/mg_extra.island.orig
 *   mg_extra island-undo                       that subtype back
 * -w: waits up to SECONDS for MobileGestaltHelper's cache. Exit 0 = written, 1 = nothing to do, 2 = no cache / error.
 * The file keeps its owner and mode and is replaced in one rename (binary plist, as MobileGestaltHelper writes it).
 */
#include <CoreFoundation/CoreFoundation.h>
#include <errno.h>
#include <signal.h>
#include <sys/sysctl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>

#define CACHE "/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobilegestaltcache/Library/Caches/com.apple.MobileGestalt.plist"
#define ISLAND_KEY "oPeik/9e8lQWMszEjbPzng"
#define ISLAND_SUBKEY "ArtworkDeviceSubType"
#define ISLAND_ORIG "/var/tmp/mg_extra.island.orig"
#define HOME_BUTTON_KEY "JwLB44/jEB8aFDpXQ16Tuw"   /* HomeButtonType */
/* (iOS 27) DeviceSupportsDynamicIsland: base64(MD5("MGCopyAnswer" + name))[:22], as oPeik/... is ArtworkTraits' */
#define ISLAND_BOOL_KEY "YlEtTtHlNesRBMal1CqRaA"
/* (iOS 27, Face ID) PearlIDCapability, the same way; only while the Face ID engine is in the system */
#define PEARL_KEY "8olRm6C1xqr7AJGpLRnpSw"
#define FACEID_ENGINE "/hakios/bin/faceunlockd"
extern Boolean MGGetBoolAnswer(CFStringRef question);
extern CFTypeRef MGCopyAnswer(CFStringRef question, CFDictionaryRef options);

static struct stat st;
/* (12-10) the island's own answers changed: only then is SpringBoard ended (island_boot) */
static int island_moved;

static CFPropertyListRef
load_plist(const char *path)
{
	FILE *f = fopen(path, "rb");
	CFPropertyListRef p = NULL;
	unsigned char *buf;
	long size;

	if (f == NULL) {
		return NULL;
	}
	fseek(f, 0, SEEK_END);
	size = ftell(f);
	fseek(f, 0, SEEK_SET);
	buf = size > 0 ? malloc(size) : NULL;
	if (buf != NULL && fread(buf, 1, size, f) == (size_t)size) {
		CFDataRef data = CFDataCreate(NULL, buf, size);
		p = CFPropertyListCreateWithData(NULL, data, kCFPropertyListMutableContainersAndLeaves, NULL, NULL);
		CFRelease(data);
	}
	free(buf);
	fclose(f);
	if (p != NULL && CFGetTypeID(p) != CFDictionaryGetTypeID()) {
		CFRelease(p);
		p = NULL;
	}
	return p;
}

/* MobileGestaltHelper writes it soon after launchd starts it: a cache with its answers in it */
static CFMutableDictionaryRef
load_cache(int wait)
{
	for (int t = 0;; t++) {
		CFMutableDictionaryRef cache = stat(CACHE, &st) == 0 && st.st_size > 0 ? (CFMutableDictionaryRef)load_plist(CACHE) : NULL;
		if (cache != NULL && CFDictionaryGetValue(cache, CFSTR("CacheData")) != NULL) {
			return cache;
		}
		if (cache != NULL) {
			CFRelease(cache);
		}
		if (t >= wait) {
			printf("mg_extra: no MobileGestalt cache (with CacheData) at %s after %d s\n", CACHE, wait);
			return NULL;
		}
		sleep(1);
	}
}

static int
save_cache(CFMutableDictionaryRef cache)
{
	CFDataRef out = CFPropertyListCreateData(NULL, cache, kCFPropertyListBinaryFormat_v1_0, 0, NULL);
	char tmp[sizeof(CACHE) + 16];
	FILE *f;

	snprintf(tmp, sizeof(tmp), "%s.mg_extra", CACHE);
	f = out != NULL ? fopen(tmp, "wb") : NULL;
	if (f == NULL || fwrite(CFDataGetBytePtr(out), 1, CFDataGetLength(out), f) != (size_t)CFDataGetLength(out) ||
	    fclose(f) != 0) {
		printf("mg_extra: could not write %s: %s\n", tmp, strerror(errno));
		unlink(tmp);
		return 2;
	}
	chown(tmp, st.st_uid, st.st_gid);
	chmod(tmp, st.st_mode & 07777);
	if (rename(tmp, CACHE) != 0) {
		printf("mg_extra: could not replace the cache: %s\n", strerror(errno));
		unlink(tmp);
		return 2;
	}
	return 0;
}

static CFMutableDictionaryRef
extra_of(CFMutableDictionaryRef cache)
{
	CFMutableDictionaryRef extra = (CFMutableDictionaryRef)CFDictionaryGetValue(cache, CFSTR("CacheExtra"));

	if (extra == NULL || CFGetTypeID(extra) != CFDictionaryGetTypeID()) {
		extra = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
		CFDictionarySetValue(cache, CFSTR("CacheExtra"), extra);
		CFRelease(extra);
	}
	return extra;
}

static CFStringRef
str(const char *s)
{
	return CFStringCreateWithCString(NULL, s, kCFStringEncodingUTF8);
}

static long long
number_of(CFTypeRef v, long long otherwise)
{
	long long n = otherwise;

	if (v != NULL && CFGetTypeID(v) == CFNumberGetTypeID()) {
		CFNumberGetValue(v, kCFNumberLongLongType, &n);
	} else if (v != NULL && CFGetTypeID(v) == CFBooleanGetTypeID()) {
		n = CFBooleanGetValue(v);
	}
	return n;
}

/* CacheExtra[key][subkey] = value ("-": taken out) in the dictionary already there. *old: what it was (-1: none). */
static int
set_sub(CFMutableDictionaryRef cache, const char *key, const char *subkey, const char *value, long long *old)
{
	CFStringRef k = str(key), sk = str(subkey);
	CFMutableDictionaryRef d = (CFMutableDictionaryRef)CFDictionaryGetValue(extra_of(cache), k);
	long long v = atoll(value);

	*old = -1;
	if (d == NULL || CFGetTypeID(d) != CFDictionaryGetTypeID()) {
		printf("mg_extra: CacheExtra has no dictionary %s: left alone\n", key);
		return 2;
	}
	*old = number_of(CFDictionaryGetValue(d, sk), -1);
	if (strcmp(value, "-") == 0) {
		if (CFDictionaryGetValue(d, sk) == NULL) {
			return 1;
		}
		CFDictionaryRemoveValue(d, sk);
	} else {
		if (*old == v) {
			return 1;
		}
		CFNumberRef n = CFNumberCreate(NULL, kCFNumberLongLongType, &v);
		CFDictionarySetValue(d, sk, n);
		CFRelease(n);
	}
	return 0;
}

static int boot_arg_is(const char *name, const char *value);   /* (further down) */

static int
island(int wait, const char *prefs)
{
	CFDictionaryRef p = prefs != NULL ? load_plist(prefs) : NULL;
	int enabled = p != NULL ? (int)number_of(CFDictionaryGetValue(p, CFSTR("enabled")), 1) : 1;
	long long model = p != NULL ? number_of(CFDictionaryGetValue(p, CFSTR("model")), 2796) : 2796;
	char value[24];
	long long old;

	if (!enabled) {
		printf("mg_extra: island: off in Enable Dynamic Island's settings\n");
		return 1;
	}
	if (model != 2556 && model != 2796) {
		model = 2796;
	}
	/* (11-23) boot-arg island=2622|2868 (the loader's iPhone 18 Pro / Pro Max screen): that subtype, whatever the settings say --
	 * the artwork must be the screen's */
	if (boot_arg_is("island", "2868")) {
		model = 2868;
	} else if (boot_arg_is("island", "2622")) {
		model = 2622;
	}
	CFMutableDictionaryRef cache = load_cache(wait);
	if (cache == NULL) {
		return 2;
	}
	printf("mg_extra: island: cache inode %llu, %lld bytes, changed %ld s ago, %ld keys in CacheExtra\n",
	    (unsigned long long)st.st_ino, (long long)st.st_size, (long)(time(NULL) - st.st_mtime),
	    (long)CFDictionaryGetCount(extra_of(cache)));
	snprintf(value, sizeof(value), "%lld", model);
	int r = set_sub(cache, ISLAND_KEY, ISLAND_SUBKEY, value, &old);
	if (r == 2) {
		return 2;
	}
	/*
	 * (2026-11-16) NOT the home button here: HomeButtonType put into CacheExtra (JwLB44/jEB8aFDpXQ16Tuw = 2) made MobileGestalt
	 * throw the whole cache away (every answer worked out afresh: subtype 2436 again, no island -- aperture_probe, 09:43). The
	 * home button comes from the device tree now (the loader's /buttons home-button-type = 2, as on the iPhone X); an
	 * entry left by an earlier version is taken out.
	 */
	int stale = CFDictionaryGetValue(extra_of(cache), CFSTR(HOME_BUTTON_KEY)) != NULL;
	if (stale) {
		CFDictionaryRemoveValue(extra_of(cache), CFSTR(HOME_BUTTON_KEY));
	}
	/* (iOS 27) what SpringBoardServices asks: MGGetBoolAnswer("DeviceSupportsDynamicIsland") */
	int had_bool = CFDictionaryGetValue(extra_of(cache), CFSTR(ISLAND_BOOL_KEY)) == kCFBooleanTrue;
	if (!had_bool) {
		CFDictionarySetValue(extra_of(cache), CFSTR(ISLAND_BOOL_KEY), kCFBooleanTrue);
	}
	/*
	 * (2026-11-23, popsicle, cellular) iOS 27 rebuilt Settings: its root asks MobileGestalt itself whether the phone has
	 * cellular data and a hotspot (no PSCapabilityManager any more, so Enable Cellular's hook is never asked), as Control
	 * Center's cellular module does. Without a baseband MobileGestalt says no. With the modem up (boot-arg cell=1 or mpss=1)
	 * both are answered true here: CacheExtra[base64(MD5("MGCopyAnswer" + name))[:22]].
	 */
	int cell_changed = 0;
	if (boot_arg_is("cell", "1") || boot_arg_is("mpss", "1")) {
		static const char *const cell_keys[][2] = {
			{ "L5al7b+7JATD/izSJeH0aQ", "cellular-data" }, { "wlxZYdEZITDTzgs/OnnV+Q", "personal-hotspot" },
		};
		for (unsigned i = 0; i < sizeof(cell_keys) / sizeof(cell_keys[0]); i++) {
			CFStringRef k = str(cell_keys[i][0]);
			if (CFDictionaryGetValue(extra_of(cache), k) != kCFBooleanTrue) {
				CFDictionarySetValue(extra_of(cache), k, kCFBooleanTrue);
				printf("mg_extra: cellular: %s -> true in the MobileGestalt cache\n", cell_keys[i][1]);
				cell_changed = 1;
			}
			CFRelease(k);
		}
	}
	/*
	 * (2026-11-26, popsicle, Face ID) iOS 27's Settings chooses its passcode pane by MobileGestalt alone, not by BiometricKit
	 * (16.5's way, which components/faceid answers): PasscodeAndBiometricsSettings (24A437) sub_296ac4e6c takes
	 * PABSTouchIDPasscodeController if MobileGestalt_get_touchIDCapability, PABSPearlPasscodeController if
	 * MobileGestalt_get_pearlIDCapability (= MGGetBoolAnswer("PearlIDCapability")), else PABSPasscodeLockController; the title
	 * is BiometricType.current.title ("Passcode" / "Face ID & Passcode") from the same two answers. Without a TrueDepth camera
	 * MobileGestalt says no: the pane was "Passcode" with the passcode rows only. Answered true here while the Face ID engine
	 * (faceunlockd) is in the system, taken out again when it is not. (The iPhone 11 / 14 Pro Max the system takes itself for
	 * have Face ID.) It changes no passcode rule: the passcode stays libhakios-passcode's.
	 */
	int pearl_changed = 0;
	{
		CFStringRef k = CFSTR(PEARL_KEY);
		int want = access(FACEID_ENGINE, X_OK) == 0;
		CFTypeRef have = CFDictionaryGetValue(extra_of(cache), k);
		if (want && have != kCFBooleanTrue) {
			CFDictionarySetValue(extra_of(cache), k, kCFBooleanTrue);
			printf("mg_extra: faceid: PearlIDCapability -> true in the MobileGestalt cache (Settings: Face ID & Passcode)\n");
			pearl_changed = 1;
		} else if (!want && have != NULL) {
			CFDictionaryRemoveValue(extra_of(cache), k);
			printf("mg_extra: faceid: no %s: PearlIDCapability taken out of the MobileGestalt cache\n", FACEID_ENGINE);
			pearl_changed = 1;
		}
	}
	/*
	 * (2026-12-02, popsicle, sensors) Settings shows Auto-Brightness (Accessibility > Display & Text Size) only when
	 * MobileGestalt says the phone has an ambient light sensor (+[PSBrightnessSettingsDetail deviceSupportsAutoBrightness]
	 * = MGGetBoolAnswer("ambient-light-sensor"), 24A437). With the sensor hub giving iOS its light (boot-arg ssc=3:
	 * drivers/board/ssc_sm8850.h, backboardd's hid_hub.h) it is answered true; taken out again without it.
	 */
	int als_changed = 0;
	{
		CFStringRef k = CFSTR("lo3szoQ4sLy7o3+ZD0GcAQ");        /* base64(MD5("MGCopyAnswerambient-light-sensor"))[:22] */
		int want = boot_arg_is("ssc", "3");
		CFTypeRef have = CFDictionaryGetValue(extra_of(cache), k);

		if (want && have != kCFBooleanTrue) {
			CFDictionarySetValue(extra_of(cache), k, kCFBooleanTrue);
			printf("mg_extra: sensors: ambient-light-sensor -> true in the MobileGestalt cache (Settings: Auto-Brightness)\n");
			als_changed = 1;
		} else if (!want && have != NULL) {
			CFDictionaryRemoveValue(extra_of(cache), k);
			printf("mg_extra: sensors: no ssc=3: ambient-light-sensor taken out of the MobileGestalt cache\n");
			als_changed = 1;
		}
	}
	/*
	 * (2026-12-08, popsicle, games) Control Ultimate Edition and other console ports declare UIRequiredDeviceCapabilities
	 * iphone-performance-gaming-tier (iPhone 15 Pro and later); the App Store calls them "not compatible" while
	 * MobileGestalt says no, as the iPhone 11 its system files are. Answered true unless boot-arg gametier=0.
	 */
	/*
	 * (2026-12-09) and iphone-ipad-minimum-performance-a12: Warframe, Rainbow Six Mobile ("Requires ... a device with A12
	 * Bionic chip or later") were "not compatible" the same way. Both keys follow gametier.
	 */
	int tier_changed = 0;
	{
		static const char *const names[] = { "iphone-performance-gaming-tier", "iphone-ipad-minimum-performance-a12" };
		/* base64(MD5("MGCopyAnswer" + name))[:22] */
		CFStringRef keys[] = { CFSTR("sI1x188eYDcARhSzXxk3Cg"), CFSTR("Mi/ME+v1wZqkvXFU3xX3KA") };
		int want = !boot_arg_is("gametier", "0");

		for (int g = 0; g < 2; g++) {
			CFStringRef k = keys[g];
			CFTypeRef have = CFDictionaryGetValue(extra_of(cache), k);

			if (want && have != kCFBooleanTrue) {
				CFDictionarySetValue(extra_of(cache), k, kCFBooleanTrue);
				printf("mg_extra: games: %s -> true in the MobileGestalt cache\n", names[g]);
				tier_changed = 1;
			} else if (!want && have != NULL) {
				CFDictionaryRemoveValue(extra_of(cache), k);
				printf("mg_extra: games: gametier=0: %s taken out of the MobileGestalt cache\n", names[g]);
				tier_changed = 1;
			}
		}
	}
	island_moved = r == 0 || stale || !had_bool;
	if (r == 1 && !stale && had_bool && !cell_changed && !pearl_changed && !als_changed && !tier_changed) {
		printf("mg_extra: island: %s is already %lld, DeviceSupportsDynamicIsland already true\n", ISLAND_SUBKEY, model);
		return 1;
	}
	if (save_cache(cache) != 0) {
		return 2;
	}
	FILE *f = fopen(ISLAND_ORIG, "w");
	if (f != NULL) {
		fprintf(f, "%lld\n", old);
		fclose(f);
	}
	printf("mg_extra: island: %s %lld -> %lld (iPhone 14 Pro%s), DeviceSupportsDynamicIsland %s -> true, in the MobileGestalt cache"
	    " (island %s; cellular %d, Face ID %d, light %d, games %d)\n",
	    ISLAND_SUBKEY, old, model, model == 2796 ? " Max" : "", had_bool ? "true" : "unset",
	    island_moved ? "changed" : "as it was", cell_changed, pearl_changed, als_changed, tier_changed);
	return 0;
}

static int
island_undo(void)
{
	FILE *f = fopen(ISLAND_ORIG, "r");
	char value[24] = "";
	long long old;

	if (f == NULL || fgets(value, sizeof(value), f) == NULL) {
		printf("mg_extra: island-undo: nothing kept in %s\n", ISLAND_ORIG);
		if (f != NULL) {
			fclose(f);
		}
		return 1;
	}
	fclose(f);
	value[strcspn(value, "\n")] = 0;
	if (atoll(value) < 0) {
		strcpy(value, "-");
	}
	CFMutableDictionaryRef cache = load_cache(0);
	if (cache == NULL) {
		return 2;
	}
	int r = set_sub(cache, ISLAND_KEY, ISLAND_SUBKEY, value, &old);
	if (CFDictionaryGetValue(extra_of(cache), CFSTR(ISLAND_BOOL_KEY)) != NULL) {
		CFDictionaryRemoveValue(extra_of(cache), CFSTR(ISLAND_BOOL_KEY));
		r = r == 2 ? 2 : 0;
	}
	if (CFDictionaryGetValue(extra_of(cache), CFSTR(HOME_BUTTON_KEY)) != NULL) {
		CFDictionaryRemoveValue(extra_of(cache), CFSTR(HOME_BUTTON_KEY));
		r = r == 2 ? 2 : 0;
	}
	if (r == 0 && save_cache(cache) == 0) {
		printf("mg_extra: island-undo: %s %lld -> %s\n", ISLAND_SUBKEY, old, value);
		return 0;
	}
	return r;
}

/*
 * (iOS 27, 2026-11-23) island-boot: the job list's line at every boot (root26-darwin.sh). Boot-arg island=0: the subtype that was
 * there before back (island-undo). Otherwise the island as on 16.5 (subtype 2796 in the cache, waiting for MobileGestaltHelper's
 * cache up to WAIT s); when that changed the cache, SpringBoard is ended once so that it starts again with the island (a
 * respring). /private/var is kept on the phone's storage, so the next boots start with the cache as this one left it.
 */
static int
boot_arg_is(const char *name, const char *value)
{
	char args[1024] = "", want[96];
	size_t size = sizeof(args) - 1;

	snprintf(want, sizeof(want), "%s=%s", name, value);
	if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) != 0) {
		return 0;
	}
	for (char *p = args; (p = strstr(p, want)) != NULL; p++) {
		char end = p[strlen(want)];

		if ((p == args || p[-1] == ' ') && (end == 0 || end == ' ')) {
			return 1;
		}
	}
	return 0;
}

static void
respring(void)
{
	int mib[3] = { CTL_KERN, KERN_PROC, KERN_PROC_ALL };
	size_t size = 0;
	struct kinfo_proc *procs;

	if (sysctl(mib, 3, NULL, &size, NULL, 0) != 0 || (procs = malloc(size + 64 * sizeof(*procs))) == NULL) {
		return;
	}
	size += 64 * sizeof(*procs);
	if (sysctl(mib, 3, procs, &size, NULL, 0) == 0) {
		for (size_t k = 0; k < size / sizeof(*procs); k++) {
			if (strcmp(procs[k].kp_proc.p_comm, "SpringBoard") == 0) {
				/*
				 * (11-23) a restart on purpose, not a failed start: the tweak loader's safe-mode mark goes first
				 * (components/tweaks/inject_tweaks.c TWEAKS_STARTING; it would otherwise open no tweaks next start,
				 * and with /private/var kept on the flash the mark outlives the boot)
				 */
				unlink("/var/mobile/tmp/tweaks-starting");
				printf("mg_extra: island-boot: SpringBoard[%d] ended, to start again with the island\n", procs[k].kp_proc.p_pid);
				kill(procs[k].kp_proc.p_pid, SIGTERM);
			}
		}
	}
	free(procs);
}

static int
island_boot(int wait)
{
	int r;

	if (boot_arg_is("island", "0")) {
		return island_undo();
	}
	r = island(wait, NULL);
	if (r == 0 && island_moved) {
		sleep(2);
		respring();
	} else if (r == 0) {
		printf("mg_extra: island-boot: the island was already so: SpringBoard left running (the other answers are read live)\n");
	}
	{
		/* what MobileGestalt itself answers now (its cache as this process reads it): the island's two questions */
		CFTypeRef sub = MGCopyAnswer(CFSTR("ArtworkDeviceSubType"), NULL);
		long long n = number_of(sub, -1);

		printf("mg_extra: island-boot: MobileGestalt answers DeviceSupportsDynamicIsland %s, ArtworkDeviceSubType %lld\n",
		    MGGetBoolAnswer(CFSTR("DeviceSupportsDynamicIsland")) ? "TRUE" : "false", n);
		if (sub != NULL) {
			CFRelease(sub);
		}
		printf("mg_extra: island-boot: MobileGestalt answers PearlIDCapability %s\n",
		    MGGetBoolAnswer(CFSTR("PearlIDCapability")) ? "TRUE" : "false");
		/* (12-08) the App Store's compatibility inputs: the gaming tier (Control) and the product type */
		CFTypeRef pt = MGCopyAnswer(CFSTR("ProductType"), NULL);
		char ptb[32] = "?";
		if (pt != NULL && CFGetTypeID(pt) == CFStringGetTypeID()) CFStringGetCString(pt, ptb, sizeof(ptb), kCFStringEncodingUTF8);
		printf("mg_extra: island-boot: MobileGestalt answers iphone-performance-gaming-tier %s, ProductType %s\n",
		    MGGetBoolAnswer(CFSTR("iphone-performance-gaming-tier")) ? "TRUE" : "false", ptb);
		if (pt != NULL) CFRelease(pt);
	}
	return r;
}

int
main(int argc, char **argv)
{
	int wait = 0, i = 1;

	if (argc > 2 && strcmp(argv[1], "-w") == 0) {
		wait = atoi(argv[2]);
		i = 3;
	}
	if (argc - i >= 1 && strcmp(argv[i], "island-boot") == 0) {
		/* (12-10) to the console, the kernel's log: an "&" job's own output was never seen there */
		{
			int console = open("/dev/console", O_WRONLY | O_APPEND | O_NOCTTY | O_NONBLOCK);

			if (console >= 0) {
				dup2(console, 1);
				close(console);
			}
		}
		setvbuf(stdout, NULL, _IOLBF, 0);       /* (into the run's log as it goes) */
		return island_boot(wait ? wait : 300);
	}
	if (argc - i >= 1 && strcmp(argv[i], "island-undo") == 0) {
		return island_undo();
	}
	if (argc - i >= 1 && strcmp(argv[i], "show") == 0) {
		/* what the cache file holds now: the island's two answers, the file's time and the cache's version */
		CFMutableDictionaryRef cache = load_cache(0);
		char text[4096] = "(none)";
		if (cache == NULL) {
			return 2;
		}
		CFMutableDictionaryRef extra = extra_of(cache);
		CFTypeRef things[] = { CFDictionaryGetValue(extra, CFSTR(ISLAND_KEY)), CFDictionaryGetValue(extra, CFSTR(HOME_BUTTON_KEY)),
		    CFDictionaryGetValue(cache, CFSTR("CacheVersion")) };
		const char *names[] = { "CacheExtra[" ISLAND_KEY "]", "CacheExtra[" HOME_BUTTON_KEY "] (HomeButtonType)", "CacheVersion" };
		for (int k = 0; k < 3; k++) {
			strcpy(text, "(none)");
			if (things[k] != NULL) {
				CFStringRef d = CFCopyDescription(things[k]);
				CFStringGetCString(d, text, sizeof(text), kCFStringEncodingUTF8);
				CFRelease(d);
			}
			printf("mg_extra: show: %s = %s\n", names[k], text);
		}
		printf("mg_extra: show: cache file %lld bytes, modified %ld (now %ld), CacheExtra has %ld keys\n", (long long)st.st_size,
		    (long)st.st_mtime, (long)time(NULL), (long)CFDictionaryGetCount(extra));
		return 0;
	}
	if (argc - i >= 1 && strcmp(argv[i], "island") == 0) {
		return island(wait, argc - i >= 2 ? argv[i + 1] : NULL);
	}
	if (argc - i != 2 && argc - i != 3) {
		fprintf(stderr, "usage: mg_extra [-w SECONDS] KEY [SUBKEY] VALUE | island [PREFS] | island-undo\n");
		return 2;
	}
	CFMutableDictionaryRef cache = load_cache(wait);
	if (cache == NULL) {
		return 2;
	}
	if (argc - i == 3) {
		long long old;
		int r = set_sub(cache, argv[i], argv[i + 1], argv[i + 2], &old);
		if (r != 0) {
			printf("mg_extra: %s/%s: %s\n", argv[i], argv[i + 1], r == 1 ? "already so" : "not changed");
			return r;
		}
		if (save_cache(cache) != 0) {
			return 2;
		}
		printf("mg_extra: CacheExtra %s %s %lld -> %s\n", argv[i], argv[i + 1], old, argv[i + 2]);
		return 0;
	}
	/* KEY VALUE: a plain value of CacheExtra's own */
	CFStringRef key = str(argv[i]);
	CFMutableDictionaryRef extra = extra_of(cache);
	CFTypeRef old = CFDictionaryGetValue(extra, key);
	if (strcmp(argv[i + 1], "-") == 0) {
		if (old == NULL) {
			printf("mg_extra: %s is not in the cache's CacheExtra\n", argv[i]);
			return 1;
		}
		CFDictionaryRemoveValue(extra, key);
	} else {
		if (old != NULL && CFGetTypeID(old) == CFDictionaryGetTypeID()) {
			printf("mg_extra: CacheExtra's %s is a dictionary: give a SUBKEY (not replaced)\n", argv[i]);
			return 2;
		}
		long long v = atoll(argv[i + 1]);
		CFNumberRef n = CFNumberCreate(NULL, kCFNumberLongLongType, &v);
		CFDictionarySetValue(extra, key, n);
		CFRelease(n);
	}
	if (save_cache(cache) != 0) {
		return 2;
	}
	printf("mg_extra: CacheExtra %s = %s\n", argv[i], argv[i + 1]);
	return 0;
}
