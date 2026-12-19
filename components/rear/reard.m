/*
 * (iOS 27 port, draft 2026-11-24) components/rear/reard.m -> /hakios/bin/reard, launchd job com.ioshyper.reard (root26-darwin.sh,
 * $IOS/jobs26). Same as 16.5's userland/src/reard.m but: the kernel side is drivers/board/rear.c (same device and sysctl
 * names); reard exits 0 when the kernel has no rear screen (rear=0 / a board without "rear-display") so launchd's
 * KeepAlive { SuccessfulExit = false } does not restart it; /private/var persists on 27 (var_flash), so the button's
 * settings file is simply there at boot.
 * (2026-11-24, rear-fix) music: reard.entitlements now holds com.apple.mediaremote.(full-)now-playing-read-access, without
 * which mediaremoted 27 answers every now-playing request empty; a "music: status at 90 s" line. apply_prefs applies only
 * the keys of the settings file that changed (it reset the brightness to the old value in the middle of a slider drag).
 *
 * reard (2026-11-16): the painter of the rear screen. The rear panel (596 x 976, mounted turned: 976 x 596 as seen, its left
 * third under the cameras) shows whatever picture /dev/hakios-rear was last given (bsd/dev/hakios.dsi.c); this program paints
 * one from iOS's own data and hands it over whenever something on it changes. The look is the user's choice of mockups
 * (Desktop\XiaomiOS\work\rear-mockups.py, rear\mockups\): which screen, by priority --
 *   1. music playing     the cover (450 x 450) on black, title and artist, the bar with the times (no buttons: user, 14:55)
 *   2. a timer           the Clock app's (running or paused): the ring, the countdown, "Ends at", the time top right
 *   3. just plugged in   the big battery with the bolt, the level, "Charging" -- for 5 s
 *   4. otherwise         the clock: time, date, battery (shifted a few pixels every minute against burn-in)
 * Control Center's Rear Display button (src/rear_module.m) switches the panel on and off and sets its brightness; nothing is
 * painted while it is off.
 * Data: the battery from powerd's power sources (IOKit IOPS...), the music from MediaRemote (MRMediaRemoteGetNowPlayingInfo).
 * Turning: the panel's own row y runs left to right as seen (the 14:05 test: its top band showed on the left); its x runs
 * bottom to top -- or top to bottom with /var/mobile/Library/Preferences/com.ioshyper.rear.flip present. The panel is switched on
 * (sysctl kern.hakios.rear_power) once the first picture is in. Lines on /dev/console: "rear: ...".
 */
#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <mach/mach_time.h>
#include <math.h>
#include <objc/message.h>
#include <stdarg.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <unistd.h>

#define SEEN_W          976
#define SEEN_H          596
#define PANEL_W         596
#define PANEL_H         976
#define CAMERA_W        (SEEN_W / 3)
#define USE_X0          (CAMERA_W + 24)
#define USE_X1          (SEEN_W - 24)
#define USE_CX          ((USE_X0 + USE_X1) / 2)
#define FLIP_FILE       "/var/mobile/Library/Preferences/com.ioshyper.rear.flip"
#define PREFS           @"/var/mobile/Library/Preferences/com.ioshyper.rear.plist"   /* the Control Center button's */

static void say(const char *format, ...) __printflike(1, 2);
static void
say(const char *format, ...)
{
	char line[512];
	va_list ap;
	int n;

	va_start(ap, format);
	n = vsnprintf(line, sizeof(line) - 1, format, ap);
	va_end(ap);
	if (n < 0) {
		return;
	}
	if (n > (int)sizeof(line) - 2) {
		n = (int)sizeof(line) - 2;
	}
	line[n++] = '\n';
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK);
	if (fd >= 0) {
		write(fd, "rear: ", 6);
		write(fd, line, (size_t)n);
		close(fd);
	}
}

/* ---- data ---- */

typedef struct {
	int level;              /* 0..100, -1 unknown */
	bool charging;
} Battery;

static Battery
battery_now(void)
{
	static CFTypeRef (*copy_info)(void);
	static CFArrayRef (*copy_list)(CFTypeRef);
	static CFDictionaryRef (*description)(CFTypeRef, CFTypeRef);
	static bool looked;
	Battery b = { -1, false };

	if (!looked) {
		void *iokit = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_NOW);
		looked = true;
		if (iokit != NULL) {
			copy_info = dlsym(iokit, "IOPSCopyPowerSourcesInfo");
			copy_list = dlsym(iokit, "IOPSCopyPowerSourcesList");
			description = dlsym(iokit, "IOPSGetPowerSourceDescription");
		}
	}
	if (copy_info != NULL && copy_list != NULL && description != NULL) {
		CFTypeRef info = copy_info();
		CFArrayRef list = info != NULL ? copy_list(info) : NULL;

		for (CFIndex i = 0; list != NULL && i < CFArrayGetCount(list); i++) {
			NSDictionary *d = (__bridge NSDictionary *)description(info, CFArrayGetValueAtIndex(list, i));
			NSNumber *now = d[@"Current Capacity"], *max = d[@"Max Capacity"];

			if (now != nil) {
				b.level = max != nil && max.intValue > 0 ? now.intValue * 100 / max.intValue : now.intValue;
				b.charging = [d[@"Is Charging"] boolValue] || [d[@"Power Source State"] isEqual:@"AC Power"];
				break;
			}
		}
		if (list != NULL) CFRelease(list);
		if (info != NULL) CFRelease(info);
	}
	if (b.level < 0) {
		int v = -1;
		size_t size = sizeof(v);
		if (sysctlbyname("kern.hakios.battery_soc", &v, &size, NULL, 0) == 0 && v >= 0) {
			b.level = v;
			size = sizeof(v);
			b.charging = sysctlbyname("kern.hakios.battery_charging", &v, &size, NULL, 0) == 0 && v > 0;
		}
	}
	return b;
}

/* the music: MediaRemote's now-playing info, asked for every second (its answers come on our queue) */
typedef void (*GetInfoFn)(dispatch_queue_t, void (^)(CFDictionaryRef));
typedef void (*GetPlayingFn)(dispatch_queue_t, void (^)(Boolean));
static GetInfoFn get_info;
static GetPlayingFn get_playing;
static NSDictionary *now_playing;               /* the last answer */
static bool playing;
static NSDate *answered_at;

static void
music_ask(void)
{
	static bool looked;

	if (!looked) {
		void *mr = dlopen("/System/Library/PrivateFrameworks/MediaRemote.framework/MediaRemote", RTLD_NOW);
		looked = true;
		if (mr != NULL) {
			get_info = (GetInfoFn)dlsym(mr, "MRMediaRemoteGetNowPlayingInfo");
			get_playing = (GetPlayingFn)dlsym(mr, "MRMediaRemoteGetNowPlayingApplicationIsPlaying");
		}
		say("MediaRemote %s", get_info != NULL && get_playing != NULL ? "found" : "NOT found: no music screen");
	}
	if (get_info == NULL || get_playing == NULL) {
		return;
	}
	/*
	 * (iOS 27, 2026-11-24) mediaremoted 27 answers these only for a client with now-playing read access
	 * (reard.entitlements: com.apple.mediaremote.now-playing-read-access / full-now-playing-read-access); without it
	 * every answer was empty and the music screen never came. How the answers stand is said once, 90 s in.
	 */
	static long asked, empty, playing_yes;
	if (++asked == 90 || asked % 600 == 0) {    /* (and every 10 min: music is mostly played later) */
		say("music: status: %ld info answers, %ld empty; 'is playing' yes %ld times%s", asked - 1, empty, playing_yes,
		    empty >= asked - 1 ? " (all empty: no now-playing access, or nothing played yet)" : "");
	}
	get_info(dispatch_get_main_queue(), ^(CFDictionaryRef info) {
		static int said;
		now_playing = info != NULL ? [(__bridge NSDictionary *)info copy] : nil;
		answered_at = [NSDate date];
		if (now_playing == nil || now_playing.count == 0) {
			empty++;
		}
		if (said < 3 && now_playing != nil) {
			said++;
			say("now playing: %lu keys (%s)", (unsigned long)now_playing.count,
			    [[now_playing.allKeys componentsJoinedByString:@" "] UTF8String]);
		}
	});
	get_playing(dispatch_get_main_queue(), ^(Boolean is) {
		if ((bool)is != playing) {
			say("music: %s", is ? "playing" : "not playing");
		}
		playing = is;
		if (is) {
			playing_yes++;
		}
	});
}

/*
 * (2026-11-16) the Clock app's timer: mobiletimerd's current timer (MobileTimer.framework MTTimerManager -getCurrentTimerSync,
 * reard signed with com.apple.mobiletimerd: src/reard.entitlements), asked every second off the main queue.
 * MTTimer state: 1 stopped, 2 paused, 3 running (+[MTTimer descriptionForState:]).
 */
static int timer_state;                 /* 0: none (or no answer) */
static double timer_remaining, timer_duration;
static NSDate *timer_fire;
static id timer_manager, timer_obj;     /* (12-06) the manager, and the MTTimer shown: what a tap pauses or resumes */

/* (2026-11-24) iOS 17 and later have several timers: -currentTimer is only the default one (27: always "state 1, 900 s"); the
 * one to show is the running one that ends first, else a paused one. A single MTTimer passes through. */
static id
timer_pick(id answer)
{
	if (![answer isKindOfClass:[NSArray class]]) {
		return answer;
	}
	id best = nil;
	double best_left = 0;
	unsigned long long best_state = 0;

	for (id t in (NSArray *)answer) {
		if (![t respondsToSelector:@selector(state)] || ![t respondsToSelector:@selector(remainingTime)]) {
			continue;
		}
		unsigned long long state = ((unsigned long long (*)(id, SEL))objc_msgSend)(t, @selector(state));
		double left = ((double (*)(id, SEL))objc_msgSend)(t, @selector(remainingTime));

		if (best == nil || (state == 3 && best_state != 3) || (state == 2 && best_state < 2) ||
		    (state == best_state && left < best_left)) {
			best = t;
			best_left = left;
			best_state = state;
		}
	}
	return best;
}

static void
timer_ask(void)
{
	static id manager;
	static bool looked, busy;
	static dispatch_queue_t queue;

	if (!looked) {
		looked = true;
		dlopen("/System/Library/PrivateFrameworks/MobileTimer.framework/MobileTimer", RTLD_NOW);
		Class cls = NSClassFromString(@"MTTimerManager");
		manager = [cls new];
		timer_manager = manager;
		queue = dispatch_queue_create("rear timer", DISPATCH_QUEUE_SERIAL);
		say("MobileTimer %s", manager != nil ? "found" : "NOT found: no timer screen");
	}
	static NSDate *asked_at;
	static long answers, empty, calls;
	/* (18:40: still not a single timer line in the log) how it stands, once, 90 s in -- whatever that is */
	if (++calls == 90) {
		say("timer: status at 90 s: MTTimerManager %s, %ld answers (%ld empty), %s, state %d",
		    manager != nil ? "made" : (NSClassFromString(@"MTTimerManager") != Nil ? "class there, init gave nil" : "class NOT found"),
		    answers, empty, busy ? "waiting for one" : "not waiting", timer_state);
	}
	if (manager == nil) {
		return;
	}
	if (busy) {
		/* (an answer that never comes: said, and asked again) */
		if ([[NSDate date] timeIntervalSinceDate:asked_at] > 15) {
			say("timer: mobiletimerd has not answered in 15 s (%ld answers so far)", answers);
			busy = false;
		}
		return;
	}
	busy = true;
	asked_at = [NSDate date];
	/* (18:00: -getCurrentTimerSync gave nothing in the first test, not a line) the future of -currentTimer, which also
	   says what went wrong */
	id future = [manager respondsToSelector:@selector(timers)] ? [manager performSelector:@selector(timers)] :
	    [manager respondsToSelector:@selector(currentTimer)] ? [manager performSelector:@selector(currentTimer)] : nil;
	void (^done)(id, NSError *) = ^(id answer, NSError *error) {
		id t = timer_pick(answer);
		long count = [answer isKindOfClass:[NSArray class]] ? (long)[(NSArray *)answer count] : -1;
		int state = t != nil && [t respondsToSelector:@selector(state)] ? (int)((unsigned long long (*)(id, SEL))objc_msgSend)(t, @selector(state)) : 0;
		double remaining = state ? ((double (*)(id, SEL))objc_msgSend)(t, @selector(remainingTime)) : 0;
		double duration = state ? ((double (*)(id, SEL))objc_msgSend)(t, @selector(duration)) : 0;
		NSDate *fire = state && [t respondsToSelector:@selector(fireDate)] ? [t performSelector:@selector(fireDate)] : nil;
		dispatch_async(dispatch_get_main_queue(), ^{
			static int said;
			answers++;
			if (t == nil) {
				empty++;
			}
			/* after a minute and a half, once (boot's lines get lost), then at every change */
			if ((answers == 90 || (state != timer_state && answers > 90)) && said < 30) {
				said++;
				say("timer: state %d, %.0f of %.0f s left (%ld timers; %ld answers, %ld empty%s%s)", state, remaining, duration, count, answers, empty,
				    error ? ", error " : "", error ? error.description.UTF8String : "");
			}
			timer_state = state;
			timer_remaining = remaining;
			timer_duration = duration;
			timer_fire = [fire isKindOfClass:[NSDate class]] ? fire : nil;
			timer_obj = state ? t : nil;
			busy = false;
		});
	};
	if ([future respondsToSelector:@selector(addCompletionBlock:)]) {
		((void (*)(id, SEL, id))objc_msgSend)(future, @selector(addCompletionBlock:), done);
	} else {
		dispatch_async(queue, ^{
			@autoreleasepool {
				id t = [manager respondsToSelector:@selector(getCurrentTimerSync)] ? [manager performSelector:@selector(getCurrentTimerSync)] : nil;
				done(t, nil);
			}
		});
	}
}

static NSString *
info_string(NSString *suffix)
{
	id v = now_playing[[@"kMRMediaRemoteNowPlayingInfo" stringByAppendingString:suffix]];
	return [v isKindOfClass:[NSString class]] ? v : nil;
}

static double
info_number(NSString *suffix)
{
	id v = now_playing[[@"kMRMediaRemoteNowPlayingInfo" stringByAppendingString:suffix]];
	return [v respondsToSelector:@selector(doubleValue)] ? [v doubleValue] : 0;
}

/* ---- drawing (in the seen orientation, 976 x 596, top left origin) ---- */

static UIColor *WHITE, *GREY, *GREEN, *RED;

static UIFont *
fit_font(NSString *s, CGFloat size, UIFontWeight weight, CGFloat width)
{
	UIFont *f;

	for (;; size -= 2) {
		f = [UIFont systemFontOfSize:size weight:weight];
		if (size <= 10 || [s sizeWithAttributes:@{ NSFontAttributeName: f }].width <= width) {
			return f;
		}
	}
}

/* text centred on (cx, cy) */
static void
centred(NSString *s, UIFont *f, UIColor *c, CGFloat cx, CGFloat cy)
{
	NSDictionary *a = @{ NSFontAttributeName: f, NSForegroundColorAttributeName: c };
	CGSize size = [s sizeWithAttributes:a];

	[s drawAtPoint:CGPointMake(cx - size.width / 2, cy - size.height / 2) withAttributes:a];
}

static void
battery_icon(CGFloat x, CGFloat y, int level, bool charging, CGFloat scale)
{
	CGFloat w = 46 * scale, h = 22 * scale;
	UIBezierPath *body = [UIBezierPath bezierPathWithRoundedRect:CGRectMake(x, y, w, h) cornerRadius:6 * scale];
	UIColor *fill = charging ? GREEN : (level <= 20 ? RED : WHITE);

	[[UIColor colorWithWhite:1 alpha:0.55] setStroke];
	body.lineWidth = MAX(2, 2 * scale);
	[body stroke];
	[[UIColor colorWithWhite:1 alpha:0.55] setFill];
	[[UIBezierPath bezierPathWithRoundedRect:CGRectMake(x + w + 2, y + h * 0.33, 3 * scale, h * 0.34) cornerRadius:2] fill];
	[fill setFill];
	[[UIBezierPath bezierPathWithRoundedRect:CGRectMake(x + 3 * scale, y + 3 * scale, (w - 6 * scale) * MAX(level, 0) / 100.0,
	    h - 6 * scale) cornerRadius:3 * scale] fill];
	if (charging) {
		CGFloat cx = x + w / 2, cy = y + h / 2, s = 7 * scale;
		UIBezierPath *bolt = [UIBezierPath bezierPath];
		[bolt moveToPoint:CGPointMake(cx + s / 7, cy - s)];
		[bolt addLineToPoint:CGPointMake(cx - 4 * s / 7, cy + s / 7)];
		[bolt addLineToPoint:CGPointMake(cx, cy + s / 7)];
		[bolt addLineToPoint:CGPointMake(cx - s / 7, cy + s)];
		[bolt addLineToPoint:CGPointMake(cx + 4 * s / 7, cy - s / 7)];
		[bolt addLineToPoint:CGPointMake(cx, cy - s / 7)];
		[bolt closePath];
		[[UIColor blackColor] setFill];
		[bolt fill];
	}
}

static NSString *
clock_text(NSDate *now)
{
	static NSDateFormatter *f;

	if (f == nil) {
		NSString *hours = [NSDateFormatter dateFormatFromTemplate:@"j" options:0 locale:[NSLocale currentLocale]];
		f = [NSDateFormatter new];
		f.dateFormat = [hours containsString:@"a"] ? @"h:mm" : @"HH:mm";       /* (12 or 24 hours, as the phone; no AM/PM) */
	}
	return [f stringFromDate:now];
}

static void
draw_clock(Battery b, int shift)
{
	NSDate *now = [NSDate date];
	static NSDateFormatter *df;
	CGFloat dx = (shift % 5 - 2) * 3, dy = (shift / 5 % 5 - 2) * 3;       /* a few pixels each minute, against burn-in */

	if (df == nil) {
		df = [NSDateFormatter new];
		df.dateFormat = [NSDateFormatter dateFormatFromTemplate:@"EEEEMMMMd" options:0 locale:[NSLocale currentLocale]];
	}
	NSString *t = clock_text(now), *date = [df stringFromDate:now];
	/* (18:40, user: the numbers too thin) bold */
	centred(t, fit_font(t, 230, UIFontWeightBold, USE_X1 - USE_X0), WHITE, USE_CX + dx, 250 + dy);
	centred(date, fit_font(date, 42, UIFontWeightMedium, USE_X1 - USE_X0), GREY, USE_CX + dx, 420 + dy);
	if (b.level >= 0) {
		NSString *pct = [NSString stringWithFormat:@"%d%%", b.level];
		UIFont *f = [UIFont systemFontOfSize:30 weight:UIFontWeightMedium];
		CGSize s = [pct sizeWithAttributes:@{ NSFontAttributeName: f }];
		CGFloat total = s.width + 12 + 51, x = USE_CX + dx - total / 2;
		[pct drawAtPoint:CGPointMake(x, 495 + dy - s.height / 2) withAttributes:@{ NSFontAttributeName: f, NSForegroundColorAttributeName: WHITE }];
		battery_icon(x + s.width + 12, 484 + dy, b.level, b.charging, 1);
	}
}

static void
draw_charging(Battery b)
{
	CGFloat scale = 7, bw = 46 * scale + 5 * scale + 2;

	battery_icon(USE_CX - bw / 2, 150, b.level, true, scale);
	centred([NSString stringWithFormat:@"%d%%", MAX(b.level, 0)], [UIFont systemFontOfSize:104 weight:UIFontWeightLight], WHITE, USE_CX, 400);
	centred(@"Charging", [UIFont systemFontOfSize:34 weight:UIFontWeightMedium], GREEN, USE_CX, 478);
}

/* the timer, as the mockup (rear\mockups\3-timer.png): the ring, the countdown in it, "Ends at" under it, the time top right */
static double
timer_left(void)
{
	/* running: from the fire date, so the seconds tick without asking the daemon; paused: what it said */
	if (timer_state == 3 && timer_fire != nil) {
		return MAX(0, [timer_fire timeIntervalSinceNow]);
	}
	return MAX(0, timer_remaining);
}

static void
draw_timer(CGContextRef ctx)
{
	UIColor *orange = [UIColor colorWithRed:1 green:159 / 255.0 blue:10 / 255.0 alpha:1];
	double left = timer_left(), fraction = timer_duration > 0 ? left / timer_duration : 0;
	int s = (int)ceil(left);
	NSString *count = s >= 3600 ? [NSString stringWithFormat:@"%d:%02d:%02d", s / 3600, s / 60 % 60, s % 60] :
	    [NSString stringWithFormat:@"%02d:%02d", s / 60, s % 60];
	CGFloat r = 200 - 8, cy = 255;

	UIBezierPath *track = [UIBezierPath bezierPathWithArcCenter:CGPointMake(USE_CX, cy) radius:r startAngle:0 endAngle:2 * M_PI
	    clockwise:YES];
	track.lineWidth = 16;
	[[orange colorWithAlphaComponent:0.24] setStroke];
	[track stroke];
	if (fraction > 0) {
		UIBezierPath *arc = [UIBezierPath bezierPathWithArcCenter:CGPointMake(USE_CX, cy) radius:r startAngle:-M_PI_2
		    endAngle:-M_PI_2 + 2 * M_PI * MIN(fraction, 1) clockwise:YES];
		arc.lineWidth = 16;
		arc.lineCapStyle = kCGLineCapRound;
		[orange setStroke];
		[arc stroke];
	}
	centred(count, fit_font(count, 112, UIFontWeightLight, 2 * r - 60), WHITE, USE_CX, cy - 10);
	centred(timer_state == 2 ? @"Paused" : @"Timer", [UIFont systemFontOfSize:32 weight:UIFontWeightMedium], orange, USE_CX, cy + 74);
	if (timer_state == 3 && timer_fire != nil) {
		centred([@"Ends at " stringByAppendingString:clock_text(timer_fire)], [UIFont systemFontOfSize:34 weight:UIFontWeightRegular],
		    GREY, USE_CX, 520);
	}
	NSString *now = clock_text([NSDate date]);
	NSDictionary *a = @{ NSFontAttributeName: [UIFont systemFontOfSize:28 weight:UIFontWeightSemibold], NSForegroundColorAttributeName: WHITE };
	CGSize size = [now sizeWithAttributes:a];
	/* (19:15, user: it bit into the curved glass at the right) moved left by one digit's width */
	CGFloat digit = [@"0" sizeWithAttributes:a].width;
	[now drawAtPoint:CGPointMake(USE_X1 - size.width - digit, 30 - size.height / 2 + 6) withAttributes:a];
}

static NSString *
mmss(double seconds)
{
	int s = seconds > 0 ? (int)(seconds + 0.5) : 0;
	return [NSString stringWithFormat:@"%d:%02d", s / 60, s % 60];
}

static void
draw_music(CGContextRef ctx)
{
	NSString *title = info_string(@"Title") ?: @"", *artist = info_string(@"Artist") ?: @"";
	NSData *artData = now_playing[@"kMRMediaRemoteNowPlayingInfoArtworkData"];
	/*
	 * (2026-12-06 23:2x, owner: after a pause or a track change the cover went to the grey placeholder for 1-2 s until
	 * MediaRemote sent the artwork again) the last cover is kept: for the same song always, for a new song until its own
	 * cover comes (at most 6 s, then the placeholder -- a song may have none). Decoded once per new artwork, not every second.
	 */
	static UIImage *kept_art;
	static NSData *kept_data;
	static NSString *art_song;              /* the song kept_art belongs to */
	static NSString *last_song;
	static NSDate *song_since;              /* when the song shown last changed */
	NSString *song = [NSString stringWithFormat:@"%@\n%@\n%@", title, artist, info_string(@"Album") ?: @""];
	if (![song isEqualToString:last_song]) {
		last_song = song;
		song_since = [NSDate date];
	}
	UIImage *art = nil;
	if ([artData isKindOfClass:[NSData class]] && artData.length > 0) {
		if (![artData isEqualToData:kept_data]) {
			UIImage *decoded = [UIImage imageWithData:artData];
			if (decoded != nil) {
				kept_art = decoded;
				kept_data = artData;
			}
		}
		if (kept_data == artData || [artData isEqualToData:kept_data]) {
			art_song = song;
		}
		art = kept_art;
	} else if (kept_art != nil) {
		/* no artwork in this answer: the same song's cover, or the last one while a new song's is on its way */
		art = [art_song isEqualToString:song] || [song_since timeIntervalSinceNow] > -6 ? kept_art : nil;
	}
	double duration = info_number(@"Duration"), elapsed = info_number(@"ElapsedTime"), rate = info_number(@"PlaybackRate");
	NSDate *stamp = now_playing[@"kMRMediaRemoteNowPlayingInfoTimestamp"];

	if ([stamp isKindOfClass:[NSDate class]] && playing) {
		elapsed += (rate > 0 ? rate : 1) * [[NSDate date] timeIntervalSinceDate:stamp];
	}
	if (duration > 0 && elapsed > duration) {
		elapsed = duration;
	}
	/*
	 * (2026-11-16 14:55, user: a black background, not the cover's blurred colours; no previous / pause / next -- the bar only;
	 * the cover bigger again) the cover 450 x 450, rounded, on black; title, artist, the bar under it
	 */
	CGRect r = CGRectMake(USE_CX - 225, 12, 450, 450);
	if (art != nil) {
		CGContextSetInterpolationQuality(ctx, kCGInterpolationHigh);
		CGContextSaveGState(ctx);
		[[UIBezierPath bezierPathWithRoundedRect:r cornerRadius:26] addClip];
		[art drawInRect:r];
		CGContextRestoreGState(ctx);
	} else {
		[[UIColor colorWithWhite:0.18 alpha:1] setFill];
		[[UIBezierPath bezierPathWithRoundedRect:r cornerRadius:26] fill];
		/* (12-06 23:2x, owner: the "♪" glyph sat left of the middle -- the font's measured width is not its drawn one) a
		   drawn pair of notes, centred on the square: two heads, two stems, the beam */
		CGFloat cx = CGRectGetMidX(r), cy = CGRectGetMidY(r);
		UIBezierPath *note = [UIBezierPath bezierPath];
		[note appendPath:[UIBezierPath bezierPathWithOvalInRect:CGRectMake(cx - 70, cy + 28, 52, 40)]];
		[note appendPath:[UIBezierPath bezierPathWithOvalInRect:CGRectMake(cx + 18, cy + 10, 52, 40)]];
		[note appendPath:[UIBezierPath bezierPathWithRect:CGRectMake(cx - 30, cy - 70, 12, 120)]];
		[note appendPath:[UIBezierPath bezierPathWithRect:CGRectMake(cx + 58, cy - 88, 12, 120)]];
		UIBezierPath *beam = [UIBezierPath bezierPath];
		[beam moveToPoint:CGPointMake(cx - 30, cy - 70)];
		[beam addLineToPoint:CGPointMake(cx + 70, cy - 88)];
		[beam addLineToPoint:CGPointMake(cx + 70, cy - 62)];
		[beam addLineToPoint:CGPointMake(cx - 30, cy - 44)];
		[beam closePath];
		[note appendPath:beam];
		[note applyTransform:CGAffineTransformMakeTranslation(0, 10)];     /* (its box: cy-88..cy+68 -> centred) */
		[GREY setFill];
		[note fill];
	}
	centred(title, fit_font(title, 30, UIFontWeightBold, USE_X1 - USE_X0), WHITE, USE_CX, 490);
	centred(artist, fit_font(artist, 22, UIFontWeightRegular, USE_X1 - USE_X0), [UIColor colorWithWhite:0.92 alpha:0.75], USE_CX, 522);
	/* the bar between the two times */
	UIFont *tf = [UIFont systemFontOfSize:20 weight:UIFontWeightMedium];
	NSDictionary *ta = @{ NSFontAttributeName: tf, NSForegroundColorAttributeName: [UIColor colorWithWhite:0.92 alpha:0.63] };
	NSString *left = mmss(elapsed), *right = [@"-" stringByAppendingString:mmss(duration - elapsed)];
	CGFloat room = [@"-00:00" sizeWithAttributes:ta].width;
	CGFloat bx0 = USE_X0 + 8 + room + 14, bx1 = USE_X1 - 8 - room - 14;
	CGFloat trim = (bx1 - bx0) * 0.05 / 2;          /* (user, 15:00: the bar 5% shorter, centred; the times stay at its ends) */
	bx0 += trim;
	bx1 -= trim;
	CGSize ls = [left sizeWithAttributes:ta], rs = [right sizeWithAttributes:ta];
	CGFloat by = 562;
	[left drawAtPoint:CGPointMake(bx0 - 14 - ls.width, by - ls.height / 2) withAttributes:ta];
	[right drawAtPoint:CGPointMake(bx1 + 14, by - rs.height / 2) withAttributes:ta];
	[[UIColor colorWithWhite:1 alpha:0.27] setFill];
	[[UIBezierPath bezierPathWithRoundedRect:CGRectMake(bx0, by - 3, bx1 - bx0, 6) cornerRadius:3] fill];
	[WHITE setFill];
	if (duration > 0) {
		[[UIBezierPath bezierPathWithRoundedRect:CGRectMake(bx0, by - 3, (bx1 - bx0) * elapsed / duration, 6) cornerRadius:3] fill];
	}
	/* (12-06) paused (the screen stays after a tap on the back paused it, or was picked with a double tap): a play sign on the cover */
	if (!playing) {
		CGFloat cx = CGRectGetMidX(r), cy = CGRectGetMidY(r), d = 130;
		[[UIColor colorWithWhite:0 alpha:0.5] setFill];
		[[UIBezierPath bezierPathWithOvalInRect:CGRectMake(cx - d / 2, cy - d / 2, d, d)] fill];
		UIBezierPath *tri = [UIBezierPath bezierPath];
		[tri moveToPoint:CGPointMake(cx - 20, cy - 32)];
		[tri addLineToPoint:CGPointMake(cx + 34, cy)];
		[tri addLineToPoint:CGPointMake(cx - 20, cy + 32)];
		[tri closePath];
		[WHITE setFill];
		[tri fill];
	}
}

/* ---- the panel ---- */

static int rear_fd = -1;
static uint32_t *seen_px, *panel_px;
static CGContextRef seen_ctx;

static void
present(void)
{
	bool flip = access(FLIP_FILE, F_OK) == 0;

	/* seen (x, y) -> the panel's (x', y'): y' = x; x' = 595 - y (or y with the flip file) */
	for (int y = 0; y < SEEN_H; y++) {
		const uint32_t *row = seen_px + (size_t)y * SEEN_W;
		int px = flip ? y : PANEL_W - 1 - y;

		for (int x = 0; x < SEEN_W; x++) {
			panel_px[(size_t)x * PANEL_W + px] = row[x];
		}
	}
	if (pwrite(rear_fd, panel_px, (size_t)PANEL_W * PANEL_H * 4, 0) != (ssize_t)PANEL_W * PANEL_H * 4) {
		say("write: %s", strerror(errno));
	}
}

static int
sysctl_get(const char *name, int fallback)
{
	int v = fallback;
	size_t n = sizeof(v);

	return sysctlbyname(name, &v, &n, NULL, 0) == 0 ? v : fallback;
}

static void
set_sysctl(const char *name, int value)
{
	if (sysctlbyname(name, NULL, NULL, &value, sizeof(value)) != 0) {
		say("sysctl %s = %d: %s", name, value, strerror(errno));
	}
}

/*
 * The Rear Display button's settings (src/rear_module.m writes them, and sets the panel itself at once): applied with the
 * first picture, and again whenever the file changes under us -- the package keeper puts it back from the computer some
 * seconds after boot. On at 0x300 when never set.
 */
static void
apply_prefs(bool first)
{
	static struct timespec seen;
	struct stat st;
	bool have = stat(PREFS.UTF8String, &st) == 0;

	if (!first && (!have || (st.st_mtimespec.tv_sec == seen.tv_sec && st.st_mtimespec.tv_nsec == seen.tv_nsec))) {
		return;
	}
	if (have) {
		seen = st.st_mtimespec;
	}
	NSDictionary *p = have ? [NSDictionary dictionaryWithContentsOfFile:PREFS] : nil;
	NSNumber *on = p[@"power"], *v = p[@"brightness"];
	int level = [v isKindOfClass:[NSNumber class]] ? 8 + (int)lroundf(4087.0f * v.floatValue * v.floatValue) : 0x300;
	bool want = !([on isKindOfClass:[NSNumber class]] && !on.boolValue);
	/*
	 * (iOS 27, 2026-11-24 boot log: "brightness 2798 sent", then ours "brightness 768, its settings changed", then 3075...)
	 * The button sets the kernel itself and writes this file; the slider saves "brightness" only once the finger rests,
	 * but a drag that starts with the screen off writes "power" at once -- and this used to put the brightness back to the
	 * file's old value (0x300 when never saved) in the middle of the drag. After the first time, only what CHANGED in the
	 * file is applied (each key against what it said last time), so a write of one key never undoes the other.
	 */
	static int last_level = -1, last_want = -1;
	bool level_changed = first || level != last_level, want_changed = first || (int)want != last_want;

	last_level = level;
	last_want = want;
	if (!level_changed && !want_changed) {
		return;                 /* (rewritten with the same values, e.g. sb_rear's "ccAdded") */
	}
	if (level_changed) {
		set_sysctl("kern.hakios.rear_brightness", level);
	}
	if (want_changed) {
		set_sysctl("kern.hakios.rear_power", want);
	}
	say("the rear screen %s (brightness %d%s%s%s)", want ? "on" : "off", level, first ? "" : ", its settings changed:",
	    !first && want_changed ? " power" : "", !first && level_changed ? " brightness" : "");
}

/*
 * ---- touch (2026-12-06) ----
 * The rear screen's fingers come from /dev/hakios-rear-touch (the kernel's board/goodix.c in rear mode, board/input.c): the
 * main screen's records (sys/board/input.h), x and y 0..65535 across the 976 x 596 as seen (x as drawn: the owner's taps
 * landed at 330..940, right of the cameras). One finger only; a second one down = a hand, not a gesture.
 *   tap               music: play / pause (the music screen then stays, paused, with a play sign); timer: pause / resume
 *   swipe left/right  music: next / previous track
 *   double tap        the next screen: music (also a paused song) -> timer (if any) -> clock -> ...
 * Not while the main screen is on (hw.backlight.power 1: the phone is in a hand, its fingers on the back) -- unless
 * com.ioshyper.rear.touch-always exists -- nor while the rear screen is off, nor starting under the cameras.
 */
#define TOUCH_ALWAYS    "/var/mobile/Library/Preferences/com.ioshyper.rear.touch-always"

/* the hakios_touch record (sys/board/input.h, 24 bytes) */
struct rear_touch {
	uint64_t time;
	uint32_t type, finger, x, y;
};

typedef Boolean (*SendCommandFn)(int command, CFDictionaryRef options);
static SendCommandFn send_command;
static NSString *shown_screen;          /* what the panel shows now (the tick's choice) */
static NSString *chosen_screen;         /* picked with a double tap: shown while it exists and the automatic one stays */
static NSString *chosen_over;           /* ... the automatic screen when it was picked */
static NSDate *paused_here;             /* a tap paused the music: its screen stays for 10 min */
static void (^refresh)(void);           /* the tick: draws at once if something changed */

static void
music_command(int command, const char *what)
{
	static bool looked;

	if (!looked) {
		void *mr = dlopen("/System/Library/PrivateFrameworks/MediaRemote.framework/MediaRemote", RTLD_NOW);
		looked = true;
		send_command = mr != NULL ? (SendCommandFn)dlsym(mr, "MRMediaRemoteSendCommand") : NULL;
	}
	Boolean ok = send_command != NULL && send_command(command, NULL);
	say("touch: %s (MediaRemote command %d: %s)", what, command, ok ? "sent" : send_command ? "refused" : "no MRMediaRemoteSendCommand");
}

static void
timer_toggle(void)
{
	SEL by = NSSelectorFromString(@"timerByUpdatingWithState:"), update = NSSelectorFromString(@"updateTimer:");
	unsigned long long to = timer_state == 3 ? 2 : 3;      /* running -> paused, paused -> running */

	if (timer_obj == nil || timer_manager == nil || ![timer_obj respondsToSelector:by] || ![timer_manager respondsToSelector:update]) {
		say("touch: timer %s: cannot (timer %s, manager %s)", to == 2 ? "pause" : "resume", timer_obj ? "there" : "none",
		    timer_manager && [timer_manager respondsToSelector:update] ? "ok" : "without updateTimer:");
		return;
	}
	id changed = ((id (*)(id, SEL, unsigned long long))objc_msgSend)(timer_obj, by, to);
	if (changed == nil) {
		say("touch: timer: timerByUpdatingWithState:%llu gave nothing", to);
		return;
	}
	((id (*)(id, SEL, id))objc_msgSend)(timer_manager, update, changed);
	say("touch: timer %s", to == 2 ? "paused" : "resumed");
	/* shown at once; mobiletimerd's next answer confirms it */
	if (to == 2) {
		timer_remaining = timer_left();
	} else {
		timer_fire = [NSDate dateWithTimeIntervalSinceNow:timer_remaining];
	}
	timer_state = (int)to;
	timer_obj = changed;
}

static bool
has_song(void)
{
	return now_playing != nil && info_string(@"Title").length > 0;
}

static NSArray<NSString *> *
screens_there(void)
{
	NSMutableArray *a = [NSMutableArray array];

	if (has_song()) {
		[a addObject:@"music"];
	}
	if (timer_state == 2 || (timer_state == 3 && timer_left() > 0)) {
		[a addObject:@"timer"];
	}
	[a addObject:@"clock"];
	return a;
}

static void
on_tap(int x, int y)
{
	if ([shown_screen isEqualToString:@"music"]) {
		bool was = playing;
		music_command(2, was ? "tap: pause" : "tap: play");     /* kMRMediaRemoteCommandTogglePlayPause */
		playing = !was;                                         /* (shown at once; the next answer confirms it) */
		paused_here = was ? [NSDate date] : nil;        /* (the tick keeps the music screen up while it is recent) */
	} else if ([shown_screen isEqualToString:@"timer"]) {
		timer_toggle();
	} else {
		say("touch: tap at %d, %d on the %s screen: nothing to do", x, y, shown_screen.UTF8String ?: "?");
	}
}

static void
on_double_tap(void)
{
	NSArray<NSString *> *there = screens_there();
	NSUInteger i = shown_screen ? [there indexOfObject:shown_screen] : NSNotFound;
	NSString *next = there[i == NSNotFound ? 0 : (i + 1) % there.count];

	chosen_screen = next;
	chosen_over = nil;              /* (set by the tick: the automatic screen it is picked over) */
	say("touch: double tap: %s -> %s (of %s)", shown_screen.UTF8String ?: "?", next.UTF8String,
	    [[there componentsJoinedByString:@" "] UTF8String]);
}

static void
on_swipe(bool left)
{
	if ([shown_screen isEqualToString:@"music"]) {
		music_command(left ? 4 : 5, left ? "swipe left: next track" : "swipe right: previous track");
	} else {
		say("touch: swipe %s on the %s screen: nothing to do", left ? "left" : "right", shown_screen.UTF8String ?: "?");
	}
}

static bool
touch_allowed(void)
{
	if (sysctl_get("kern.hakios.rear_power", 1) == 0) {
		return false;
	}
	return access(TOUCH_ALWAYS, F_OK) == 0 || sysctl_get("hw.backlight.power", 0) != 1;
}

/* one record, on the main queue */
static void
touch_record(struct rear_touch t)
{
	static mach_timebase_info_data_t tb;
	static uint32_t down_mask;
	static bool tracking, spoilt;
	static uint32_t finger;
	static double sx, sy, lx, ly;
	static uint64_t t0;
	static uint64_t last_tap_ms;
	static unsigned tap_generation;
	static int said;

	if (tb.denom == 0) {
		mach_timebase_info(&tb);
	}
	uint64_t ms = t.time * tb.numer / tb.denom / 1000000;
	double x = t.x * (double)SEEN_W / 65535, y = t.y * (double)SEEN_H / 65535;

	if (t.type == 1) {                      /* down */
		if (t.finger < 32) {
			down_mask |= 1u << t.finger;
		}
		if (tracking) {
			spoilt = true;          /* a second finger: a hand */
			return;
		}
		tracking = true;
		spoilt = !touch_allowed() || x < CAMERA_W;
		finger = t.finger;
		sx = lx = x;
		sy = ly = y;
		t0 = ms;
		return;
	}
	if (t.type == 2) {                      /* move */
		if (tracking && t.finger == finger) {
			lx = x;
			ly = y;
		}
		return;
	}
	if (t.type != 3) {
		return;
	}
	if (t.finger < 32) {
		down_mask &= ~(1u << t.finger);
	}
	if (!tracking || t.finger != finger) {
		return;
	}
	lx = x;
	ly = y;
	if (down_mask != 0) {
		spoilt = true;
	}
	tracking = false;
	double dx = lx - sx, dy = ly - sy;
	uint64_t held = ms - t0;
	if (said < 200) {
		said++;
		say("touch: %s %.0f,%.0f -> %.0f,%.0f in %llu ms", spoilt ? "ignored" : "finger", sx, sy, lx, ly, (unsigned long long)held);
	}
	if (spoilt) {
		return;
	}
	if (fabs(dx) >= 110 && fabs(dx) > 1.5 * fabs(dy) && held <= 900) {
		tap_generation++;
		on_swipe(dx < 0);
		refresh();
		return;
	}
	if (fabs(dx) > 45 || fabs(dy) > 45 || held > 500) {
		return;                 /* a drag or a hold: nothing (yet) */
	}
	/* a tap: the second within 350 ms is a double tap; a single one acts once that time is over */
	if (last_tap_ms != 0 && ms - last_tap_ms <= 350) {
		last_tap_ms = 0;
		tap_generation++;
		on_double_tap();
		refresh();
		return;
	}
	last_tap_ms = ms;
	unsigned mine = ++tap_generation;
	int tx = (int)sx, ty = (int)sy;
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 330 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
		if (mine == tap_generation) {
			on_tap(tx, ty);
			refresh();
		}
	});
}

static void
touch_start(void)
{
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), ^{
		int fd = -1;

		for (int tries = 0; (fd = open("/dev/hakios-rear-touch", O_RDONLY)) < 0; tries++) {
			if (tries == 30) {
				say("touch: no /dev/hakios-rear-touch (%s): no touch on the rear screen this boot", strerror(errno));
				return;
			}
			sleep(2);
		}
		say("touch: reading the rear screen's fingers");
		for (;;) {
			struct rear_touch buf[32];
			ssize_t n = read(fd, buf, sizeof(buf));

			if (n < 0) {
				if (errno == EINTR) {
					continue;
				}
				say("touch: read: %s", strerror(errno));
				return;
			}
			for (ssize_t i = 0; i < n / (ssize_t)sizeof(buf[0]); i++) {
				struct rear_touch t = buf[i];
				dispatch_async(dispatch_get_main_queue(), ^{
					touch_record(t);
				});
			}
		}
	});
}

int
main(void)
{
	@autoreleasepool {
		WHITE = [UIColor whiteColor];
		GREY = [UIColor colorWithRed:152 / 255.0 green:152 / 255.0 blue:157 / 255.0 alpha:1];
		GREEN = [UIColor colorWithRed:52 / 255.0 green:199 / 255.0 blue:89 / 255.0 alpha:1];
		RED = [UIColor colorWithRed:1 green:69 / 255.0 blue:58 / 255.0 alpha:1];
		/* (27) the kernel makes the device ~3 s after its drivers start, usually before launchd runs us; give it a minute,
		   then stop for good if the kernel has no rear screen this boot (exit 0: the job is not restarted) */
		for (int tries = 0; (rear_fd = open("/dev/hakios-rear", O_WRONLY)) < 0; tries++) {
			if (tries == 0) {
				say("waiting for /dev/hakios-rear (%s)", strerror(errno));
			}
			if (tries >= 30) {
				int v;
				size_t n = sizeof(v);
				say("no /dev/hakios-rear after 60 s (kern.hakios.rear_power %s): the kernel has no rear screen this boot",
				    sysctlbyname("kern.hakios.rear_power", &v, &n, NULL, 0) == 0 ? "exists" : "absent");
				return 0;
			}
			sleep(2);
		}
		seen_px = calloc((size_t)SEEN_W * SEEN_H, 4);
		panel_px = calloc((size_t)PANEL_W * PANEL_H, 4);
		CGColorSpaceRef rgb = CGColorSpaceCreateDeviceRGB();
		/* B G R A in memory = 32-bit little-endian with alpha first: what the panel's memory holds */
		seen_ctx = CGBitmapContextCreate(seen_px, SEEN_W, SEEN_H, 8, SEEN_W * 4, rgb,
		    kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
		CGContextTranslateCTM(seen_ctx, 0, SEEN_H);
		CGContextScaleCTM(seen_ctx, 1, -1);             /* top left origin, as UIKit draws */
		say("ready: %d x %d as seen, the left %d under the cameras", SEEN_W, SEEN_H, CAMERA_W);

		__block NSString *last_key = nil;
		__block bool was_charging = false, powered = false;
		__block NSDate *plugged_at = nil;
		__block int minutes = 0;
		dispatch_source_t tick = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
		dispatch_source_set_timer(tick, dispatch_time(DISPATCH_TIME_NOW, 0), NSEC_PER_SEC, NSEC_PER_SEC / 10);
		/* (12-06) the tick's drawing part on its own: also called right after a gesture on the rear screen */
		refresh = ^{
			@autoreleasepool {
				Battery b = battery_now();
				NSDate *now = [NSDate date];
				NSString *screen, *key;

				if (b.charging && !was_charging) {
					plugged_at = now;
				}
				if (b.charging != was_charging) {
					say("charging: %s (battery %d%%)", b.charging ? "yes" : "no", b.level);
				}
				was_charging = b.charging;
				/* (2026-11-16) switched off with Control Center's Rear Display button: nothing painted until it is on again,
				   and then at once (no last picture to compare with) */
				if (powered) {
					apply_prefs(false);
				}
				if (powered && sysctl_get("kern.hakios.rear_power", 1) == 0) {
					last_key = nil;
					return;
				}
				/* (12-06) a song paused with a tap on the back keeps its screen for 10 min (to be started again the same way) */
				if (playing || (paused_here != nil && [now timeIntervalSinceDate:paused_here] > 600)) {
					paused_here = nil;
				}
				bool music = has_song() && (playing || paused_here != nil);
				bool timer = (timer_state == 3 && timer_left() > 0) || timer_state == 2;
				if (music) {
					screen = @"music";
				} else if (timer) {
					screen = @"timer";
				} else if (plugged_at != nil && [now timeIntervalSinceDate:plugged_at] < 5) {
					screen = @"charging";
				} else {
					screen = @"clock";
				}
				/* (12-06) one picked with a double tap: kept while it is there and the automatic choice stays what it was */
				if (chosen_screen != nil) {
					if (chosen_over == nil) {
						chosen_over = screen;
					}
					if (![chosen_over isEqualToString:screen] || ![screens_there() containsObject:chosen_screen]) {
						say("screen: %s no longer picked (now %s)", chosen_screen.UTF8String, screen.UTF8String);
						chosen_screen = chosen_over = nil;
					} else {
						screen = chosen_screen;
						music = [screen isEqualToString:@"music"];
						timer = [screen isEqualToString:@"timer"];
					}
				}
				shown_screen = screen;
				/* what decides a redraw: the screen, the minute, the battery, and for the music its second and track */
				long minute = (long)([now timeIntervalSince1970] / 60);
				key = [NSString stringWithFormat:@"%@ %ld %d %d %@", screen, minute, b.level, b.charging,
				    music ? [NSString stringWithFormat:@"%@ %ld %d", info_string(@"Title"), (long)[now timeIntervalSince1970], playing] :
				    timer ? [NSString stringWithFormat:@"%d %d", timer_state, (int)ceil(timer_left())] : @""];
				if ([key isEqualToString:last_key]) {
					return;
				}
				if (![screen isEqualToString:[last_key componentsSeparatedByString:@" "].firstObject]) {
					say("screen: %s (battery %d%%%s)", screen.UTF8String, b.level, b.charging ? ", charging" : "");
				}
				minutes = (int)(minute % 25);   /* the clock's shift: one of 25 places, a new one each minute */
				last_key = key;
				memset(seen_px, 0, (size_t)SEEN_W * SEEN_H * 4);
				UIGraphicsPushContext(seen_ctx);
				if ([screen isEqualToString:@"music"]) {
					draw_music(seen_ctx);
				} else if ([screen isEqualToString:@"timer"]) {
					draw_timer(seen_ctx);
				} else if ([screen isEqualToString:@"charging"]) {
					draw_charging(b);
				} else {
					draw_clock(b, minutes);
				}
				UIGraphicsPopContext();
				/* the cameras' third stays black whatever was drawn */
				for (int y = 0; y < SEEN_H; y++) {
					memset(seen_px + (size_t)y * SEEN_W, 0, CAMERA_W * 4);
				}
				present();
				if (!powered) {
					powered = true;
					apply_prefs(true);
				}
			}
		};
		dispatch_source_set_event_handler(tick, ^{
			@autoreleasepool {
				music_ask();
				timer_ask();
				refresh();
			}
		});
		dispatch_resume(tick);
		touch_start();
		dispatch_main();
	}
	return 0;
}
