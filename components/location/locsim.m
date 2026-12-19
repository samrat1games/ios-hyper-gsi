/*
 * (iOS 27 port, 2026-11-24) components/location/locsim.m -> /hakios/bin/locsim, launchd job com.ioshyper.locsim
 * (root26-darwin.sh, $IOS/jobs26; components/location/com.ioshyper.locsim.plist) running "locsim gps" as root. Same as
 * 16.5's userland/src/locsim.m (where jb-persist.sh started it 20 s into the boot) but: the kernel side is
 * drivers/board/mpss.c "GNSS (QMI LOC)", which keeps the same sysctl names (kern.hakios.gnss_fix, gnss_fixes); locationd
 * runs on 27 only with its job let through mkjobs.py (root26-darwin.sh: ALLOW=... locationd) and the master switch baked
 * (userland/userland/var/mobile/Library/Preferences/com.apple.locationd.plist: LocationServicesEnabledIn8.0). Every class
 * and selector used below was checked in 27.2's CoreLocation (24B119, ipsw class-dump of CLSimulationManager), and 27.2's
 * locationd still names the entitlement com.apple.locationd.simulation. Started by launchd at boot, it may talk to locationd
 * before locationd is up: NSXPCConnection starts locationd on demand, and each new fix sends the whole state again.
 *
 * locsim (2026-11-16, user: "Sion, Switzerland"): iOS's position -- a fixed one until the phone's GPS gives its own, then the
 * GPS's (2026-11-17, todo #9), for "My Location": the Weather widget, Maps and the rest.
 *
 * iOS's own location simulation, the one Xcode drives (CoreLocation's CLSimulationManager -> locationd's simulated location
 * provider), allowed by the entitlement com.apple.locationd.simulation (locsim.entitlements).
 *
 * (2026-11-17) The phone's GNSS: the kernel's QMI LOC client (mpss.c "GNSS") keeps its last fix in
 * kern.hakios.gnss_fix -- "<latitude> <longitude> <uncertainty> <altitude>" as raw IEEE bits in hex (double, double, float,
 * float), then the fix's UTC in ms and the kernel's seconds since boot -- and counts them in kern.hakios.gnss_fixes. Every
 * 2 s: a new fix (the count went up) is sent as it is (its uncertainty and altitude, its time). Until the first one, and
 * while none comes (indoors), the last position -- the fixed one, or the GPS's last -- is sent again every 5 minutes with a
 * fresh time stamp. No coordinates are ever printed (the console goes to the PC's logs).
 *
 *   locsim gps                     the GPS's fixes only, nothing before the first (the launchd job, as 16.5 since 2026-11-18)
 *   locsim LATITUDE LONGITUDE      e.g. locsim 46.2331 7.3606: that position until the GPS has one
 *   locsim stop
 */
#import <CoreLocation/CoreLocation.h>
#import <Foundation/Foundation.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>

@interface CLSimulationManager : NSObject
@property (nonatomic) unsigned char locationDeliveryBehavior;
@property (nonatomic) unsigned char locationRepeatBehavior;
- (void)clearSimulatedLocations;
- (void)appendSimulatedLocation:(CLLocation *)location;
- (void)startLocationSimulation;
- (void)stopLocationSimulation;
- (void)flush;
@end

static CLSimulationManager *manager;
static double latitude, longitude, altitude = 512, accuracy = 10;
static BOOL from_gps;

static void
send(NSDate *when)
{
	CLLocation *here = [[CLLocation alloc] initWithCoordinate:CLLocationCoordinate2DMake(latitude, longitude) altitude:altitude
	    horizontalAccuracy:accuracy verticalAccuracy:from_gps ? accuracy * 1.5 : 10 course:-1 speed:-1 timestamp:when];

	[manager stopLocationSimulation];
	[manager clearSimulatedLocations];
	[manager appendSimulatedLocation:here];
	[manager flush];
	[manager startLocationSimulation];
}

/* a new fix from the kernel: YES (and the position set) if the count went up and the fix reads well */
static BOOL
new_fix(NSDate **when)
{
	static unsigned seen;
	unsigned fixes = 0;
	size_t n = sizeof(fixes);
	char text[160] = "";
	unsigned long long lat_bits, lon_bits, unc_bits, alt_bits, utc_ms, booted_s;
	double lat, lon;
	float unc, alt;

	if (sysctlbyname("kern.hakios.gnss_fixes", &fixes, &n, NULL, 0) != 0 || fixes == seen) {
		return NO;
	}
	n = sizeof(text) - 1;
	if (sysctlbyname("kern.hakios.gnss_fix", text, &n, NULL, 0) != 0 ||
	    sscanf(text, "%llx %llx %llx %llx %llu %llu", &lat_bits, &lon_bits, &unc_bits, &alt_bits, &utc_ms, &booted_s) != 6) {
		return NO;
	}
	seen = fixes;
	uint32_t unc32 = (uint32_t)unc_bits, alt32 = (uint32_t)alt_bits;
	memcpy(&lat, &lat_bits, 8);
	memcpy(&lon, &lon_bits, 8);
	memcpy(&unc, &unc32, 4);
	memcpy(&alt, &alt32, 4);
	if (!isfinite(lat) || !isfinite(lon) || fabs(lat) > 90 || fabs(lon) > 180 || (lat == 0 && lon == 0)) {
		/* (popsicle 2026-11-30) diagnostic: the kernel logs "A POSITION" for any lat/lon present, but the
		 * modem may report a placeholder (0,0) with no real satellite lock -- which we reject here, so iOS
		 * never gets a position. Say why (dev console only) so the real cause is visible. */
		static unsigned rejected;
		if (rejected++ < 20 || rejected % 300 == 0) {
			printf("locsim: fix #%u REJECTED lat=%.6f lon=%.6f unc=%.0f (invalid or 0,0 -- no real GPS lock?)\n",
			    fixes, lat, lon, (double)unc);
			fflush(stdout);
		}
		return NO;
	}
	latitude = lat;
	longitude = lon;
	accuracy = isfinite(unc) && unc > 0 && unc < 100000 ? unc : 50;
	altitude = isfinite(alt) && fabs(alt) < 20000 ? alt : 0;
	*when = utc_ms > 1600000000000ull && utc_ms < 4100000000000ull ? [NSDate dateWithTimeIntervalSince1970:utc_ms / 1000.0] :
	    [NSDate date];
	if (!from_gps || fixes % 300 == 0) {
		/* (the position itself is not printed: the console goes to the PC's logs) */
		printf("locsim: %s the phone's GPS (fix #%u, accuracy %.0f m)\n", from_gps ? "still" : "from now on:", fixes, accuracy);
		fflush(stdout);
	}
	from_gps = YES;
	return YES;
}

int
main(int argc, char **argv)
{
	@autoreleasepool {
		Class cls = NSClassFromString(@"CLSimulationManager");

		if (cls == Nil) {
			fprintf(stderr, "locsim: no CLSimulationManager\n");
			return 1;
		}
		manager = [cls new];
		if (argc == 2 && strcmp(argv[1], "stop") == 0) {
			[manager stopLocationSimulation];
			[manager clearSimulatedLocations];
			[manager flush];
			printf("locsim: simulation stopped\n");
			return 0;
		}
		/* (2026-11-18) "locsim gps": the GPS's fixes only, nothing before the first one (what the launchd job runs) */
		BOOL gps_only = argc == 2 && strcmp(argv[1], "gps") == 0;
		if (argc != 3 && !gps_only) {
			fprintf(stderr, "usage: locsim gps | locsim LATITUDE LONGITUDE | locsim stop\n");
			return 2;
		}
		if ([manager respondsToSelector:@selector(setLocationRepeatBehavior:)]) {
			manager.locationRepeatBehavior = 1;     /* the one point, over and over */
		}
		static NSDate *last_send;
		if (gps_only) {
			[manager stopLocationSimulation];
			[manager clearSimulatedLocations];
			[manager flush];
			printf("locsim: iOS's position comes from the GPS (none until its first fix)\n");
			last_send = nil;
		} else {
			latitude = atof(argv[1]);
			longitude = atof(argv[2]);
			send([NSDate date]);
			printf("locsim: iOS's position is the fixed one (%.4f, %.4f) until the GPS has a fix\n", latitude, longitude);
			last_send = [NSDate date];
		}
		fflush(stdout);
		dispatch_source_t tick = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
		dispatch_source_set_timer(tick, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC), 2 * NSEC_PER_SEC, NSEC_PER_SEC / 2);
		dispatch_source_set_event_handler(tick, ^{
			NSDate *when = nil;

			if (new_fix(&when)) {
				send(when);
				last_send = [NSDate date];
			} else if (last_send != nil && -[last_send timeIntervalSinceNow] >= 300) {
				send([NSDate date]);    /* (the last position again, a fresh time stamp) */
				last_send = [NSDate date];
			}
		});
		dispatch_resume(tick);
		dispatch_main();
	}
}
