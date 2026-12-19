/*
 * libhakios-motion.dylib (2026-12-08, owner item F: compass + CoreMotion for apps). Copied to
 * hakios27/components/sensors/motion.m by build-all243.sh; etc/inject.conf names the apps.
 *
 * iOS 27's locationd reads the phone's gyroscope, magnetometer and barometer only through the motion processor's SPU
 * "fastpath" driver (AppleSPUFastpathDriverUserClient), which this phone has not got (todo.txt 12-03 ~04:40). The
 * kernel has every value already (sensor hub, ssc=3): hw.sensors.sample "NUMBER TIME X Y Z [GX GY GZ]" (milli-g,
 * milli-rad/s, Darwin's axes), hw.sensors.mag "X Y Z STATUS" (thousandths of uT, bias removed once STATUS >= 1),
 * hw.sensors.pressure (Pa). So inside the app:
 *   - CMMotionManager answers by itself: accelerometer, gyroscope, magnetometer, device motion (attitude from a Madgwick
 *     filter over accel + gyro [+ mag], gravity, user acceleration, calibrated field, heading), pull and push forms.
 *     Its -init no longer goes to locationd at all (12-08: Genshin's main thread waited in CoreMotion behind a held /
 *     crashed locationd for good).
 *   - CMAltimeter: relative altitude + pressure from the barometer.
 *   - CLLocationManager heading: +headingAvailable, -startUpdatingHeading / -stopUpdatingHeading / -heading, the
 *     delegate's locationManager:didUpdateHeading: (tilt-compensated magnetic heading of the device's top; trueHeading =
 *     magnetic: no declination here).
 * Nothing is done when the kernel has no samples (hw.sensors.sample missing or "0 0 0 0 0" for 3 s): Apple's code stays.
 * Lines: "hakios-motion: NAME[PID]: ...".
 */
#import <CoreLocation/CoreLocation.h>
#import <CoreMotion/CoreMotion.h>
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <mach/mach_time.h>
#include <math.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

extern int proc_name(int pid, void *buf, uint32_t size);

static int console = -1;
static char me[64];

static void say(const char *fmt, ...)
{
	char line[400];
	int n = snprintf(line, sizeof(line), "hakios-motion: %s[%d]: ", me, getpid());
	va_list ap;
	va_start(ap, fmt);
	n += vsnprintf(line + n, sizeof(line) - (size_t)n - 1, fmt, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 2) n = (int)sizeof(line) - 2;
	line[n++] = '\n';
	if (console < 0) console = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
	if (console >= 0) (void)write(console, line, (size_t)n);
}

/* ------------------------------------------------------------------ the kernel's values + the fusion */

typedef struct {
	double t;               /* seconds since boot (CMLogItem's clock: mach_absolute_time) */
	double a[3];            /* g, Apple's sign: flat face up = (0, 0, -1) */
	double w[3];            /* rad/s */
	bool has_w;
	double m[3];            /* uT */
	int m_status;           /* -1 none, 0 unreliable .. 3 high */
	double q[4];            /* w x y z: device attitude */
	double heading;         /* degrees from magnetic north of the device's top, -1 unknown */
	double pressure_kpa;    /* -1 unknown */
} state_t;

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static state_t now_state = { .m_status = -1, .q = { 1, 0, 0, 0 }, .heading = -1, .pressure_kpa = -1 };
static double ticks_to_s;
static unsigned users;                  /* consumers that want the sampler running */
static pthread_t sampler_thread;
static bool sampler_started;
static double sample_interval = 0.01;   /* the fastest any consumer asked for (s) */
static uint32_t last_number;
static double fusion_t;

static bool read_text(const char *name, char *buf, size_t size)
{
	size_t len = size - 1;
	if (sysctlbyname(name, buf, &len, NULL, 0) != 0) return false;
	buf[len < size ? len : size - 1] = 0;
	return true;
}

static void madgwick(double q[4], const double g_up[3], const double w[3], const double *m, double dt)
{
	double q0 = q[0], q1 = q[1], q2 = q[2], q3 = q[3];
	double gx = w[0], gy = w[1], gz = w[2];
	double ax = g_up[0], ay = g_up[1], az = g_up[2];
	const double beta = 0.08;
	double qd0 = 0.5 * (-q1 * gx - q2 * gy - q3 * gz);
	double qd1 = 0.5 * (q0 * gx + q2 * gz - q3 * gy);
	double qd2 = 0.5 * (q0 * gy - q1 * gz + q3 * gx);
	double qd3 = 0.5 * (q0 * gz + q1 * gy - q2 * gx);
	double an = sqrt(ax * ax + ay * ay + az * az);
	if (an > 1e-6) {
		ax /= an; ay /= an; az /= an;
		double s0, s1, s2, s3;
		if (m != NULL) {
			double mx = m[0], my = m[1], mz = m[2];
			double mn = sqrt(mx * mx + my * my + mz * mz);
			if (mn < 1e-6) goto imu_only;
			mx /= mn; my /= mn; mz /= mn;
			double hx = 2 * mx * (0.5 - q2 * q2 - q3 * q3) + 2 * my * (q1 * q2 - q0 * q3) + 2 * mz * (q1 * q3 + q0 * q2);
			double hy = 2 * mx * (q1 * q2 + q0 * q3) + 2 * my * (0.5 - q1 * q1 - q3 * q3) + 2 * mz * (q2 * q3 - q0 * q1);
			double bx = sqrt(hx * hx + hy * hy);
			double bz = 2 * mx * (q1 * q3 - q0 * q2) + 2 * my * (q2 * q3 + q0 * q1) + 2 * mz * (0.5 - q1 * q1 - q2 * q2);
			double f1 = 2 * (q1 * q3 - q0 * q2) - ax, f2 = 2 * (q0 * q1 + q2 * q3) - ay, f3 = 2 * (0.5 - q1 * q1 - q2 * q2) - az;
			double f4 = 2 * bx * (0.5 - q2 * q2 - q3 * q3) + 2 * bz * (q1 * q3 - q0 * q2) - mx;
			double f5 = 2 * bx * (q1 * q2 - q0 * q3) + 2 * bz * (q0 * q1 + q2 * q3) - my;
			double f6 = 2 * bx * (q0 * q2 + q1 * q3) + 2 * bz * (0.5 - q1 * q1 - q2 * q2) - mz;
			s0 = -2 * q2 * f1 + 2 * q1 * f2 - 2 * bz * q2 * f4 + (-2 * bx * q3 + 2 * bz * q1) * f5 + 2 * bx * q2 * f6;
			s1 = 2 * q3 * f1 + 2 * q0 * f2 - 4 * q1 * f3 + 2 * bz * q3 * f4 + (2 * bx * q2 + 2 * bz * q0) * f5 +
			    (2 * bx * q3 - 4 * bz * q1) * f6;
			s2 = -2 * q0 * f1 + 2 * q3 * f2 - 4 * q2 * f3 + (-4 * bx * q2 - 2 * bz * q0) * f4 + (2 * bx * q1 + 2 * bz * q3) * f5 +
			    (2 * bx * q0 - 4 * bz * q2) * f6;
			s3 = 2 * q1 * f1 + 2 * q2 * f2 + (-4 * bx * q3 + 2 * bz * q1) * f4 + (-2 * bx * q0 + 2 * bz * q2) * f5 + 2 * bx * q1 * f6;
		} else {
imu_only:
			s0 = 4 * q0 * q2 * q2 + 2 * q2 * ax + 4 * q0 * q1 * q1 - 2 * q1 * ay;
			s1 = 4 * q1 * q3 * q3 - 2 * q3 * ax + 4 * q0 * q0 * q1 - 2 * q0 * ay - 4 * q1 + 8 * q1 * q1 * q1 + 8 * q1 * q2 * q2 + 4 * q1 * az;
			s2 = 4 * q0 * q0 * q2 + 2 * q0 * ax + 4 * q2 * q3 * q3 - 2 * q3 * ay - 4 * q2 + 8 * q2 * q1 * q1 + 8 * q2 * q2 * q2 + 4 * q2 * az;
			s3 = 4 * q1 * q1 * q3 - 2 * q1 * ax + 4 * q2 * q2 * q3 - 2 * q2 * ay;
		}
		double sn = sqrt(s0 * s0 + s1 * s1 + s2 * s2 + s3 * s3);
		if (sn > 1e-9) {
			qd0 -= beta * s0 / sn; qd1 -= beta * s1 / sn; qd2 -= beta * s2 / sn; qd3 -= beta * s3 / sn;
		}
	}
	q0 += qd0 * dt; q1 += qd1 * dt; q2 += qd2 * dt; q3 += qd3 * dt;
	double n = sqrt(q0 * q0 + q1 * q1 + q2 * q2 + q3 * q3);
	q[0] = q0 / n; q[1] = q1 / n; q[2] = q2 / n; q[3] = q3 / n;
}

/* tilt-compensated heading of the device's top (+Y), degrees 0..360 from magnetic north (Android's getRotationMatrix) */
static double heading_of(const double a[3], const double m[3])
{
	double up[3] = { -a[0], -a[1], -a[2] };
	double e[3] = { m[1] * up[2] - m[2] * up[1], m[2] * up[0] - m[0] * up[2], m[0] * up[1] - m[1] * up[0] };
	double en = sqrt(e[0] * e[0] + e[1] * e[1] + e[2] * e[2]), un = sqrt(up[0] * up[0] + up[1] * up[1] + up[2] * up[2]);
	if (en < 1e-6 || un < 1e-6) return -1;
	for (int i = 0; i < 3; i++) { e[i] /= en; up[i] /= un; }
	double n[3] = { up[1] * e[2] - up[2] * e[1], up[2] * e[0] - up[0] * e[2], up[0] * e[1] - up[1] * e[0] };
	double h = atan2(e[1], n[1]) * 180.0 / M_PI;
	return h < 0 ? h + 360 : h;
}

/*
 * (12-09, owner on all258: "the compass moves super quickly when I move the phone slightly; at times accurate when flat,
 * at others completely off") The heading was the raw tilt-compensated angle of ONE accel + ONE mag sample, 50 times a
 * second: hand shake in the accelerometer tilts the "horizontal" plane, and with this place's steep field (dip ~63 deg,
 * the vertical part twice the horizontal) each degree of tilt error turns into ~2 degrees of heading. Now as Apple does it:
 *   - gravity and field low-passed (0.2 s / 0.12 s) before the tilt compensation;
 *   - the heading follows the GYROSCOPE's turn about the vertical (smooth, no lag) and is pulled towards the magnetic
 *     heading with a 0.8 s time constant (0.15 s when they differ by more than 45 deg: start, re-calibration);
 *   - a field whose strength is not the Earth's (outside 15..90 uT: a magnet nearby, calibration not ready) does not pull.
 * One line every 10 s while it runs: "compass: heading H (magnetic M) field F uT dip D status S" -- the field strength and
 * dip show whether the hub's calibration is right (here ~47 uT, ~63 deg).
 */
static double g_lp[3], m_lp[3], fused_h = -1, said_t;
static bool lp_ok;

/*
 * (12-09, 2nd look: owner's iPhone next to it said 334 NW, this phone 108 E, then 195 S, then 200 S for 359 N) The log's
 * "compass:" lines: field 35..67 uT (Earth here ~47), dip NEGATIVE -12..-77 (Earth here +63), and 416 uT when the hub's
 * status fell to 0. The phone's own magnets add ~430 uT (raw "392 -87 179" uT at rest); the hub's calibration ("mag_cal")
 * starts from 0 at every boot (Android keeps it in its registry, we do not) and stays at quality 1, drifting ~25 uT.
 * So we calibrate ourselves, on the RAW field (kernel.magraw-1209: hw.sensors.mag "x y z status rx ry rz"):
 *   - the latest raw sample of each of 26 directions (seen from the current centre) is kept;
 *   - with 9+ directions spread over all three axes, a least-squares sphere |raw - b| = R: b = the phone's own field,
 *     R = the Earth's; taken if R is 25..75 uT and the samples lie within 8% of it (quality 1..3 by count and fit);
 *   - kept in the app's Library/Caches/hakios-compass.txt, so the next launch starts calibrated (dropped if the field it
 *     gives is not R +-25% on the first second's samples: a case magnet, another phone).
 * Without the raw field (older kernel) or before a fit: the hub's own (as before).
 */
#define CAL_BINS 26
static double cal_dir[CAL_BINS][3], cal_raw[CAL_BINS][3], cal_b[3], cal_r, cal_rms;
static bool cal_have[CAL_BINS];
static int cal_q = -1, cal_check_n, cal_check_bad;
static double cal_fit_t, cal_last_raw[3];
static char cal_path[1024];

static void cal_save(void)
{
	if (!cal_path[0]) return;
	FILE *f = fopen(cal_path, "w");
	if (f == NULL) return;
	fprintf(f, "%.3f %.3f %.3f %.3f %d\n", cal_b[0], cal_b[1], cal_b[2], cal_r, cal_q);
	fclose(f);
}

static void cal_start(void)
{
	int n = 0;
	for (int i = -1; i <= 1; i++)
		for (int j = -1; j <= 1; j++)
			for (int k = -1; k <= 1; k++) {
				if (!i && !j && !k) continue;
				double l = sqrt((double)(i * i + j * j + k * k));
				cal_dir[n][0] = i / l; cal_dir[n][1] = j / l; cal_dir[n][2] = k / l;
				n++;
			}
	NSString *home = NSHomeDirectory();
	if (home == nil) return;
	snprintf(cal_path, sizeof(cal_path), "%s/Library/Caches/hakios-compass.txt", home.fileSystemRepresentation);
	FILE *f = fopen(cal_path, "r");
	if (f == NULL) return;
	double b0, b1, b2, r;
	int q;
	if (fscanf(f, "%lf %lf %lf %lf %d", &b0, &b1, &b2, &r, &q) == 5 && r > 25 && r < 75 && q >= 1 && q <= 3) {
		cal_b[0] = b0; cal_b[1] = b1; cal_b[2] = b2; cal_r = r; cal_q = q;
		say("compass: calibration from the last time: centre %.1f %.1f %.1f uT, field %.1f uT, quality %d", b0, b1, b2, r, q);
	}
	fclose(f);
}

/* 4x4 linear system, partial pivoting; false when singular */
static bool solve4(double a[4][5])
{
	for (int c = 0; c < 4; c++) {
		int p = c;
		for (int r = c + 1; r < 4; r++) if (fabs(a[r][c]) > fabs(a[p][c])) p = r;
		if (fabs(a[p][c]) < 1e-9) return false;
		if (p != c) for (int k = 0; k < 5; k++) { double t = a[c][k]; a[c][k] = a[p][k]; a[p][k] = t; }
		for (int r = 0; r < 4; r++) {
			if (r == c) continue;
			double f = a[r][c] / a[c][c];
			for (int k = c; k < 5; k++) a[r][k] -= f * a[c][k];
		}
	}
	for (int r = 0; r < 4; r++) a[r][4] /= a[r][r];
	return true;
}

static void cal_fit(double t)
{
	int n = 0;
	double lo[3] = { 1e9, 1e9, 1e9 }, hi[3] = { -1e9, -1e9, -1e9 };
	double a[4][5] = { { 0 } };
	for (int i = 0; i < CAL_BINS; i++) {
		if (!cal_have[i]) continue;
		const double *x = cal_raw[i];
		double row[4] = { 2 * x[0], 2 * x[1], 2 * x[2], 1 }, y = x[0] * x[0] + x[1] * x[1] + x[2] * x[2];
		for (int r = 0; r < 4; r++) {
			for (int c = 0; c < 4; c++) a[r][c] += row[r] * row[c];
			a[r][4] += row[r] * y;
		}
		for (int k = 0; k < 3; k++) { lo[k] = fmin(lo[k], x[k]); hi[k] = fmax(hi[k], x[k]); }
		n++;
	}
	if (n < 9 || !solve4(a)) return;
	double b[3] = { a[0][4], a[1][4], a[2][4] };
	double r2 = a[3][4] + b[0] * b[0] + b[1] * b[1] + b[2] * b[2];
	if (r2 <= 0) return;
	double r = sqrt(r2), e2 = 0;
	for (int k = 0; k < 3; k++) if (hi[k] - lo[k] < 0.7 * r) return;     /* not turned enough about every axis yet */
	for (int i = 0; i < CAL_BINS; i++) {
		if (!cal_have[i]) continue;
		double d[3] = { cal_raw[i][0] - b[0], cal_raw[i][1] - b[1], cal_raw[i][2] - b[2] };
		double e = sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]) - r;
		e2 += e * e;
	}
	double rms = sqrt(e2 / n);
	if (r < 25 || r > 75 || rms > 0.08 * r) return;
	int q = n >= 14 && rms < 0.04 * r ? 3 : n >= 11 && rms < 0.06 * r ? 2 : 1;
	if (q < cal_q && t - cal_fit_t < 60) return;    /* (a worse fit does not replace a recent better one) */
	bool told = cal_q != q || fabs(b[0] - cal_b[0]) + fabs(b[1] - cal_b[1]) + fabs(b[2] - cal_b[2]) > 3;
	memcpy(cal_b, b, sizeof(b));
	cal_r = r; cal_rms = rms; cal_q = q; cal_fit_t = t;
	cal_check_n = 30;       /* (a fresh fit needs no check) */
	if (told) {
		say("compass: calibrated from %d directions: centre %.1f %.1f %.1f uT, field %.1f uT, fit +-%.1f, quality %d",
		    n, b[0], b[1], b[2], r, rms, q);
		if (q >= 2) cal_save();
	}
}

/* a raw sample (uT): kept by direction, refitted; true when *m (out) is the field by our calibration, *q its quality */
static bool cal_sample(const double raw[3], const double hub_m[3], int hub_status, double t, double m[3], int *q)
{
	if (raw[0] == cal_last_raw[0] && raw[1] == cal_last_raw[1] && raw[2] == cal_last_raw[2]) goto out;
	memcpy(cal_last_raw, raw, sizeof(cal_last_raw));
	double c[3];
	if (cal_q >= 1) memcpy(c, cal_b, sizeof(c));
	else if (hub_status >= 1) for (int k = 0; k < 3; k++) c[k] = raw[k] - hub_m[k];   /* the hub's centre, for the bins */
	else goto out;
	double d[3] = { raw[0] - c[0], raw[1] - c[1], raw[2] - c[2] };
	double dn = sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
	if (dn > 10 && dn < 150) {
		int best = 0;
		double bd = -2;
		for (int i = 0; i < CAL_BINS; i++) {
			double v = (d[0] * cal_dir[i][0] + d[1] * cal_dir[i][1] + d[2] * cal_dir[i][2]) / dn;
			if (v > bd) { bd = v; best = i; }
		}
		bool fresh = !cal_have[best];
		memcpy(cal_raw[best], raw, sizeof(cal_raw[best]));
		cal_have[best] = true;
		if (fresh || t - cal_fit_t > 5) cal_fit(t);
	}
	/* a calibration from the last time: checked on its first 30 samples */
	if (cal_q >= 1 && cal_check_n < 30) {
		double e[3] = { raw[0] - cal_b[0], raw[1] - cal_b[1], raw[2] - cal_b[2] };
		double en = sqrt(e[0] * e[0] + e[1] * e[1] + e[2] * e[2]);
		if (fabs(en - cal_r) > 0.25 * cal_r) cal_check_bad++;
		if (++cal_check_n == 30 && cal_check_bad > 10) {
			say("compass: the saved calibration does not fit (%d of 30 samples off): dropped", cal_check_bad);
			cal_q = -1;
		}
	}
out:
	if (cal_q < 1) return false;
	for (int k = 0; k < 3; k++) m[k] = raw[k] - cal_b[k];
	*q = cal_q;
	return true;
}

static double wrap180(double d)
{
	d = fmod(d + 540.0, 360.0);
	return d - 180.0;
}

static void update_heading(state_t *s, double dt, int ms)
{
	if (!lp_ok) dt = 0;
	double ka = dt > 0 ? dt / (0.20 + dt) : 1, km = dt > 0 ? dt / (0.12 + dt) : 1;
	for (int i = 0; i < 3; i++) {
		g_lp[i] += ka * (s->a[i] - g_lp[i]);
		if (ms >= 0) m_lp[i] += km * (s->m[i] - m_lp[i]);
	}
	lp_ok = true;
	if (ms < 0) { fused_h = -1; s->heading = -1; return; }
	double raw = heading_of(g_lp, m_lp);
	double mn = sqrt(m_lp[0] * m_lp[0] + m_lp[1] * m_lp[1] + m_lp[2] * m_lp[2]);
	double gn = sqrt(g_lp[0] * g_lp[0] + g_lp[1] * g_lp[1] + g_lp[2] * g_lp[2]);
	bool trust = raw >= 0 && mn > 15 && mn < 90;
	if (fused_h < 0) {
		if (trust) fused_h = raw;
	} else {
		if (s->has_w && dt > 0 && gn > 1e-3) {
			/* the turn about "up" (= -gravity), right-handed: counter-clockwise seen from above lowers the heading */
			double up_rate = -(s->w[0] * g_lp[0] + s->w[1] * g_lp[1] + s->w[2] * g_lp[2]) / gn;
			fused_h -= up_rate * dt * 180.0 / M_PI;
		}
		if (trust && dt > 0) {
			double e = wrap180(raw - fused_h);
			double tau = fabs(e) > 45 ? 0.15 : s->has_w ? 0.8 : 0.25;
			fused_h += e * dt / (tau + dt);
		}
		fused_h = fmod(fused_h + 720.0, 360.0);
	}
	/* (12-09: "108 E held for a while" = the gyroscope alone for a minute, the field 416 uT) no field to trust for 10 s:
	 * no heading rather than a stale one */
	static double trust_t;
	if (trust) trust_t = s->t;
	s->heading = fused_h >= 0 && s->t - trust_t <= 10 ? fused_h : -1;
	if (s->t - said_t >= 10 && mn > 0 && gn > 0) {
		said_t = s->t;
		double dip = asin(fmax(-1, fmin(1, (m_lp[0] * g_lp[0] + m_lp[1] * g_lp[1] + m_lp[2] * g_lp[2]) / (mn * gn)))) * 180 / M_PI;
		say("compass: heading %.0f (magnetic %.0f) field %.1f uT dip %.0f status %d%s", fused_h, raw, mn, dip, ms,
		    s->has_w ? "" : " (no gyroscope)");
	}
}

static void sample_once(void)
{
	char text[160];
	unsigned number = 0;
	unsigned long long when = 0;
	int ax, ay, az, gx, gy, gz;
	if (!read_text("hw.sensors.sample", text, sizeof(text))) return;
	int got = sscanf(text, "%u %llu %d %d %d %d %d %d", &number, &when, &ax, &ay, &az, &gx, &gy, &gz);
	if (got < 5 || number == 0) return;
	int mx = 0, my = 0, mz = 0, ms = -1, pa = -1, rx = 0, ry = 0, rz = 0, mgot = 0;
	char mtext[128];
	if (read_text("hw.sensors.mag", mtext, sizeof(mtext)))
		mgot = sscanf(mtext, "%d %d %d %d %d %d %d", &mx, &my, &mz, &ms, &rx, &ry, &rz);
	size_t plen = sizeof(pa);
	if (sysctlbyname("hw.sensors.pressure", &pa, &plen, NULL, 0) != 0) pa = -1;

	pthread_mutex_lock(&lock);
	state_t *s = &now_state;
	s->a[0] = ax / 1000.0; s->a[1] = ay / 1000.0; s->a[2] = az / 1000.0;
	s->has_w = got >= 8;
	if (s->has_w) { s->w[0] = gx / 1000.0; s->w[1] = gy / 1000.0; s->w[2] = gz / 1000.0; }
	if (ms >= 0) { s->m[0] = mx / 1000.0; s->m[1] = my / 1000.0; s->m[2] = mz / 1000.0; }
	if (mgot == 7 && (rx | ry | rz) != 0) {
		/* (12-09) our own calibration of the raw field, where it has one (else the hub's, as above) */
		double raw[3] = { rx / 1000.0, ry / 1000.0, rz / 1000.0 }, own[3];
		int q;
		if (cal_sample(raw, s->m, ms, when * ticks_to_s, own, &q)) {
			memcpy(s->m, own, sizeof(own));
			ms = q;
		}
	}
	s->m_status = ms;
	s->pressure_kpa = pa > 0 ? pa / 1000.0 : -1;
	double t = when * ticks_to_s;
	if (number != last_number) {
		double dt = fusion_t > 0 ? t - fusion_t : 0;
		if (dt > 0 && dt < 0.5) {
			double up[3] = { -s->a[0], -s->a[1], -s->a[2] };
			double zero[3] = { 0, 0, 0 };
			madgwick(s->q, up, s->has_w ? s->w : zero, ms >= 1 ? s->m : NULL, dt);
		} else {
			lp_ok = false;          /* (a pause: start the heading again from the field) */
			fused_h = -1;
		}
		fusion_t = t;
		last_number = number;
		s->t = t;
		update_heading(s, dt > 0 && dt < 0.5 ? dt : 0, ms);
	}
	if (ms < 0) s->heading = -1;
	pthread_mutex_unlock(&lock);
}

static void *sampler(void *arg)
{
	(void)arg;
	pthread_setname_np("hakios-motion");
	for (;;) {
		bool run;
		double every;
		pthread_mutex_lock(&lock);
		run = users > 0;
		every = sample_interval;
		pthread_mutex_unlock(&lock);
		if (run) sample_once();
		usleep(run ? (useconds_t)(fmax(every, 0.005) * 1e6) : 200000);
	}
	return NULL;
}

static void want(double interval)
{
	pthread_mutex_lock(&lock);
	users++;
	if (interval > 0 && interval < sample_interval) sample_interval = interval;
	if (!sampler_started) {
		sampler_started = true;
		pthread_create(&sampler_thread, NULL, sampler, NULL);
	}
	pthread_mutex_unlock(&lock);
	sample_once();
}

static void unwant(void)
{
	pthread_mutex_lock(&lock);
	if (users > 0 && --users == 0) sample_interval = 0.01;
	pthread_mutex_unlock(&lock);
}

static state_t snapshot(void)
{
	pthread_mutex_lock(&lock);
	state_t s = now_state;
	pthread_mutex_unlock(&lock);
	return s;
}

/* ------------------------------------------------------------------ CoreMotion's data objects, answered here */

@interface HKAccelData : CMAccelerometerData { @public CMAcceleration acc; NSTimeInterval ts; } @end
@implementation HKAccelData
- (id)copyWithZone:(NSZone *)zone { (void)zone; return self; }   /* (immutable; Apple's copy reads internals never made) */
- (CMAcceleration)acceleration { return acc; }
- (NSTimeInterval)timestamp { return ts; }
@end

@interface HKGyroData : CMGyroData { @public CMRotationRate rate; NSTimeInterval ts; } @end
@implementation HKGyroData
- (id)copyWithZone:(NSZone *)zone { (void)zone; return self; }   /* (immutable; Apple's copy reads internals never made) */
- (CMRotationRate)rotationRate { return rate; }
- (NSTimeInterval)timestamp { return ts; }
@end

@interface HKMagData : CMMagnetometerData { @public CMMagneticField field; NSTimeInterval ts; } @end
@implementation HKMagData
- (id)copyWithZone:(NSZone *)zone { (void)zone; return self; }   /* (immutable; Apple's copy reads internals never made) */
- (CMMagneticField)magneticField { return field; }
- (NSTimeInterval)timestamp { return ts; }
@end

@interface HKAttitude : CMAttitude { @public double q[4]; } @end
@implementation HKAttitude
- (CMQuaternion)quaternion { CMQuaternion r = { q[1], q[2], q[3], q[0] }; return r; }
- (double)roll { return atan2(2 * (q[0] * q[2] - q[3] * q[1]), 1 - 2 * (q[1] * q[1] + q[2] * q[2])); }
- (double)pitch { double v = 2 * (q[0] * q[1] + q[2] * q[3]); return asin(fmax(-1, fmin(1, v))); }
- (double)yaw { return atan2(2 * (q[0] * q[3] + q[1] * q[2]), 1 - 2 * (q[1] * q[1] + q[3] * q[3])); }
- (CMRotationMatrix)rotationMatrix
{
	double w = q[0], x = q[1], y = q[2], z = q[3];
	CMRotationMatrix m = {
		1 - 2 * (y * y + z * z), 2 * (x * y + w * z), 2 * (x * z - w * y),
		2 * (x * y - w * z), 1 - 2 * (x * x + z * z), 2 * (y * z + w * x),
		2 * (x * z + w * y), 2 * (y * z - w * x), 1 - 2 * (x * x + y * y),
	};
	return m;
}
- (void)multiplyByInverseOfAttitude:(CMAttitude *)other
{
	CMQuaternion o = other.quaternion;      /* this = inverse(other) * this */
	double ow = o.w, ox = -o.x, oy = -o.y, oz = -o.z;
	double w = q[0], x = q[1], y = q[2], z = q[3];
	q[0] = ow * w - ox * x - oy * y - oz * z;
	q[1] = ow * x + ox * w + oy * z - oz * y;
	q[2] = ow * y - ox * z + oy * w + oz * x;
	q[3] = ow * z + ox * y - oy * x + oz * w;
}
- (id)copyWithZone:(NSZone *)zone
{
	HKAttitude *c = [HKAttitude allocWithZone:zone];
	memcpy(c->q, q, sizeof(q));
	return c;
}
@end

@interface HKDeviceMotion : CMDeviceMotion
{
@public
	HKAttitude *att; CMRotationRate rate; CMAcceleration grav, user; CMCalibratedMagneticField cal; double head; NSTimeInterval ts;
}
@end
@implementation HKDeviceMotion
- (id)copyWithZone:(NSZone *)zone { (void)zone; return self; }   /* (immutable; Apple's copy reads internals never made) */
- (CMAttitude *)attitude { return att; }
- (CMRotationRate)rotationRate { return rate; }
- (CMAcceleration)gravity { return grav; }
- (CMAcceleration)userAcceleration { return user; }
- (CMCalibratedMagneticField)magneticField { return cal; }
- (double)heading { return head; }
/* (12-09) Compass reads it on every update (CoreMotion's CLMotionTypeCompassCalibrationLevel, the same numbers as
 * CMMagneticFieldCalibrationAccuracy: -1 uncalibrated .. 2 high); the stub's 0 = "low" */
- (int)magneticFieldCalibrationLevel { return (int)cal.accuracy; }
- (CMDeviceMotionSensorLocation)sensorLocation { return CMDeviceMotionSensorLocationDefault; }
- (NSTimeInterval)timestamp { return ts; }
@end

@interface HKAltitudeData : CMAltitudeData { @public NSNumber *alt, *press; NSTimeInterval ts; } @end
@implementation HKAltitudeData
- (id)copyWithZone:(NSZone *)zone { (void)zone; return self; }   /* (immutable; Apple's copy reads internals never made) */
- (NSNumber *)relativeAltitude { return alt; }
- (NSNumber *)pressure { return press; }
- (NSTimeInterval)timestamp { return ts; }
@end

static HKAccelData *accel_data(const state_t *s)
{
	HKAccelData *d = [HKAccelData alloc];
	d->acc = (CMAcceleration){ s->a[0], s->a[1], s->a[2] };
	d->ts = s->t;
	return d;
}

static HKGyroData *gyro_data(const state_t *s)
{
	HKGyroData *d = [HKGyroData alloc];
	d->rate = s->has_w ? (CMRotationRate){ s->w[0], s->w[1], s->w[2] } : (CMRotationRate){ 0, 0, 0 };
	d->ts = s->t;
	return d;
}

static HKMagData *mag_data(const state_t *s)
{
	HKMagData *d = [HKMagData alloc];
	d->field = (CMMagneticField){ s->m[0], s->m[1], s->m[2] };
	d->ts = s->t;
	return d;
}

static HKDeviceMotion *motion_data(const state_t *s)
{
	HKDeviceMotion *d = [HKDeviceMotion alloc];
	d->att = [HKAttitude alloc];
	memcpy(d->att->q, s->q, sizeof(s->q));
	d->rate = s->has_w ? (CMRotationRate){ s->w[0], s->w[1], s->w[2] } : (CMRotationRate){ 0, 0, 0 };
	/* gravity in the device's frame from the attitude: the world's down (0, 0, -1), Apple's sign */
	double w = s->q[0], x = s->q[1], y = s->q[2], z = s->q[3];
	double gxv = 2 * (x * z - w * y), gyv = 2 * (w * x + y * z), gzv = w * w - x * x - y * y + z * z;
	d->grav = (CMAcceleration){ -gxv, -gyv, -gzv };
	d->user = (CMAcceleration){ s->a[0] - d->grav.x, s->a[1] - d->grav.y, s->a[2] - d->grav.z };
	CMMagneticFieldCalibrationAccuracy acc = s->m_status >= 3 ? CMMagneticFieldCalibrationAccuracyHigh :
	    s->m_status == 2 ? CMMagneticFieldCalibrationAccuracyMedium : s->m_status == 1 ? CMMagneticFieldCalibrationAccuracyLow :
	    CMMagneticFieldCalibrationAccuracyUncalibrated;
	d->cal = (CMCalibratedMagneticField){ { s->m[0], s->m[1], s->m[2] }, acc };
	d->head = s->heading;
	d->ts = s->t;
	return d;
}

/* ------------------------------------------------------------------ CMMotionManager */

enum { K_ACC, K_GYRO, K_MAG, K_DM, K_N };

static const void *mm_key = &mm_key;

@interface HKMMBox : NSObject
{
@public
	double interval[K_N];
	bool active[K_N];
	dispatch_source_t timer[K_N];
	CMAttitudeReferenceFrame frame;
	bool shows_display;
}
@end
@implementation HKMMBox
- (void)dealloc
{
	for (int k = 0; k < K_N; k++) {
		if (timer[k]) { dispatch_source_cancel(timer[k]); timer[k] = nil; }
		if (active[k]) unwant();
	}
}
@end

static HKMMBox *mm_of(id self)
{
	HKMMBox *box = objc_getAssociatedObject(self, mm_key);
	if (box == nil) {
		box = [[HKMMBox alloc] init];
		for (int k = 0; k < K_N; k++) box->interval[k] = 0.01;
		box->frame = CMAttitudeReferenceFrameXArbitraryZVertical;
		objc_setAssociatedObject(self, mm_key, box, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
	}
	return box;
}

static id data_of(int k)
{
	state_t s = snapshot();
	switch (k) {
	case K_ACC: return accel_data(&s);
	case K_GYRO: return gyro_data(&s);
	case K_MAG: return mag_data(&s);
	default: return motion_data(&s);
	}
}

static void mm_start(id self, int k, NSOperationQueue *queue, id handler)
{
	HKMMBox *mm = mm_of(self);
	if (!mm->active[k]) want(mm->interval[k]);
	mm->active[k] = true;
	if (mm->timer[k]) { dispatch_source_cancel(mm->timer[k]); mm->timer[k] = nil; }
	if (queue == nil || handler == nil) return;     /* pull form: the property answers */
	dispatch_source_t t = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0,
	    dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0));
	uint64_t ns = (uint64_t)(fmax(mm->interval[k], 0.005) * 1e9);
	dispatch_source_set_timer(t, dispatch_time(DISPATCH_TIME_NOW, (int64_t)ns), ns, ns / 10);
	id h = [handler copy];
	dispatch_source_set_event_handler(t, ^{
		id d = data_of(k);
		[queue addOperationWithBlock:^{ ((void (^)(id, NSError *))h)(d, nil); }];
	});
	mm->timer[k] = t;
	dispatch_resume(t);
}

static void mm_stop(id self, int k)
{
	HKMMBox *mm = mm_of(self);
	if (mm->timer[k]) { dispatch_source_cancel(mm->timer[k]); mm->timer[k] = nil; }
	if (mm->active[k]) unwant();
	mm->active[k] = false;
}

/* every (class, selector) given our own code: the rest of such a class is stubbed (stub_rest) */
#define PUT_MAX 160
static struct { Class c; SEL s; } puts_done[PUT_MAX];
static int puts_n;

static void put(Class c, const char *sel, id block, const char *types)
{
	SEL s = sel_registerName(sel);
	IMP imp = imp_implementationWithBlock(block);
	if (puts_n < PUT_MAX) { puts_done[puts_n].c = c; puts_done[puts_n].s = s; puts_n++; }
	Method m = class_getInstanceMethod(c, s);
	if (m) method_setImplementation(m, imp);
	else class_addMethod(c, s, imp, types);
}

static void put_class(Class c, const char *sel, id block, const char *types)
{
	put(object_getClass(c), sel, block, types);
}

/* Apple's -dealloc would tear down the internals its -init made, which ours never made: NSObject's alone (it also
 * releases the associated state) */
static void plain_dealloc(Class c)
{
	SEL s = sel_registerName("dealloc");
	Method m = class_getInstanceMethod(c, s);
	IMP imp = imp_implementationWithBlock(^void(__unsafe_unretained id self) {
		struct objc_super sup = { self, [NSObject class] };
		((void (*)(struct objc_super *, SEL))objc_msgSendSuper)(&sup, s);
	});
	if (m) method_setImplementation(m, imp);
}

/*
 * (12-09, Compass: "hakios: crash Compass signal 11 ... far 108", every launch since 12-08) Our -init never makes Apple's
 * internals (self+8 stays nil), so an Apple method of the class that we did not replace reads nil+0x108: CoreMotion
 * 24A437 0x1a84282b4, a setter ("internal->field != new value"), called straight from Compass. Every instance method of
 * such a class that is not ours answers zero / nil / nothing instead; its first call is named on the console. Methods
 * that return a structure are left as they are (said once at start).
 */
/* (12-09, 2nd Compass crash: a CoreMotion getter at 0x1a8438c5c read nil+0x70) its address in this boot, to name it */
static IMP crash_getter;
static bool same_imp(IMP a, IMP b);

/* a stub for one method of `cls` named `name` of type `types`: zero / nil / nothing; an init* answers [self init] (ours);
 * nil when the return type is a structure (left alone) */
static IMP make_stub(const char *cls, const char *name, const char *types, bool data)
{
	while (*types && strchr("rnNoORV", *types)) types++;
	char kind = *types;
	__block bool told = false;
	void (^tell)(void) = ^{ if (!told) { told = true; say("%s: -%s answered by a stub (Apple's internals not made)", cls, name); } };
	id block;
	if (kind == '@' && strncmp(name, "init", 4) == 0) {
		block = data ? ^id(id self) { tell(); return self; } :
		    ^id(id self) { tell(); return ((id (*)(id, SEL))objc_msgSend)(self, @selector(init)); };
	} else if (kind == 'v') block = ^void(id self) { (void)self; tell(); };
	else if (kind == 'd') block = ^double(id self) { (void)self; tell(); return 0; };
	else if (kind == 'f') block = ^float(id self) { (void)self; tell(); return 0; };
	else if (kind && strchr("BcCsSiIlLqQ@#:*^", kind)) block = ^long(id self) { (void)self; tell(); return 0; };
	else return NULL;
	return imp_implementationWithBlock(block);
}

static bool skipped(const char *name)
{
	return strcmp(name, ".cxx_destruct") == 0 || strcmp(name, "dealloc") == 0 || strcmp(name, "copyWithZone:") == 0 ||
	    strcmp(name, "class") == 0 || strcmp(name, "retain") == 0 || strcmp(name, "release") == 0 ||
	    strcmp(name, "autorelease") == 0;
}

static void stub_rest(Class c)
{
	unsigned n = 0, stubbed = 0;
	Method *list = class_copyMethodList(c, &n);
	for (unsigned i = 0; i < n; i++) {
		SEL s = method_getName(list[i]);
		const char *types = method_getTypeEncoding(list[i]), *name = sel_getName(s);
		bool ours = false;
		for (int j = 0; j < puts_n && !ours; j++) ours = puts_done[j].c == c && puts_done[j].s == s;
		if (ours || types == NULL || skipped(name)) continue;
		if (crash_getter != NULL && same_imp(method_getImplementation(list[i]), crash_getter))
			say("%s: -%s is the getter of the 2nd Compass crash", class_getName(c), name);
		IMP stub = make_stub(class_getName(c), name, types, false);
		if (stub == NULL) { say("%s: -%s (returns a structure) left as Apple's", class_getName(c), name); continue; }
		method_setImplementation(list[i], stub);
		stubbed++;
	}
	free(list);
	say("%s: %u of its %u methods stubbed", class_getName(c), stubbed, n);
}

/*
 * (12-09, the 2nd Compass crash: "far 70", a CoreMotion data getter reading its _internal, nil in our objects made with
 * +alloc only) Our data objects (HKDeviceMotion, HKAttitude, ...): every instance method of their Apple superclasses up to
 * NSObject that the HK class does not implement itself is added TO THE HK CLASS as a stub -- Apple's classes keep theirs,
 * so the real objects CoreMotion makes elsewhere are not touched.
 */
static void stub_data(Class ours)
{
	unsigned added = 0;
	for (Class sup = class_getSuperclass(ours); sup != Nil && sup != [NSObject class]; sup = class_getSuperclass(sup)) {
		unsigned n = 0;
		Method *list = class_copyMethodList(sup, &n);
		for (unsigned i = 0; i < n; i++) {
			const char *name = sel_getName(method_getName(list[i])), *types = method_getTypeEncoding(list[i]);
			if (types == NULL || skipped(name)) continue;
			if (crash_getter != NULL && same_imp(method_getImplementation(list[i]), crash_getter))
				say("%s: -%s (of %s) is the getter of the 2nd Compass crash", class_getName(ours), name, class_getName(sup));
			IMP stub = make_stub(class_getName(ours), name, types, true);
			if (stub == NULL) continue;
			/* class_addMethod: only where the HK class has no method of its own (it overrides the superclass) */
			if (class_addMethod(ours, method_getName(list[i]), stub, types)) added++;
			else imp_removeBlock(stub);
		}
		free(list);
	}
	say("%s: %u of its Apple methods stubbed", class_getName(ours), added);
}

static void find_crash_getter(void)
{
	Dl_info info;
	Class c = objc_getClass("CMMotionManager");
	/* 24A437: CoreMotion at 0x1a8404000 in the shared cache, the getter at 0x1a8438c5c (the class object lies in CoreMotion) */
	if (c != Nil && dladdr((__bridge const void *)c, &info) && info.dli_fbase != NULL)
		crash_getter = (IMP)((uintptr_t)info.dli_fbase + (0x1a8438c5cul - 0x1a8404000ul));
}

/* an IMP as an address (arm64e signs them) */
static bool same_imp(IMP a, IMP b)
{
	return ((uintptr_t)a & 0x0000000fffffffffull) == ((uintptr_t)b & 0x0000000fffffffffull);
}

static void hook_motion_manager(void)
{
	Class c = objc_getClass("CMMotionManager");
	if (c == Nil) return;
	/* -init without Apple's connection to locationd: our state lives in an associated object */
	put(c, "init", ^id(id self) {
		struct objc_super sup = { self, [NSObject class] };
		id r = ((id (*)(struct objc_super *, SEL))objc_msgSendSuper)(&sup, @selector(init));
		if (r) mm_of(r);
		return r;
	}, "@@:");
	plain_dealloc(c);
	const char *avail[] = { "isAccelerometerAvailable", "isGyroAvailable", "isMagnetometerAvailable", "isDeviceMotionAvailable" };
	for (int k = 0; k < K_N; k++) {
		put(c, avail[k], ^BOOL(id self) { (void)self; return YES; }, "B@:");
	}
	const char *active[] = { "isAccelerometerActive", "isGyroActive", "isMagnetometerActive", "isDeviceMotionActive" };
	const char *getI[] = { "accelerometerUpdateInterval", "gyroUpdateInterval", "magnetometerUpdateInterval", "deviceMotionUpdateInterval" };
	const char *setI[] = { "setAccelerometerUpdateInterval:", "setGyroUpdateInterval:", "setMagnetometerUpdateInterval:",
		"setDeviceMotionUpdateInterval:" };
	const char *data[] = { "accelerometerData", "gyroData", "magnetometerData", "deviceMotion" };
	const char *start[] = { "startAccelerometerUpdates", "startGyroUpdates", "startMagnetometerUpdates", "startDeviceMotionUpdates" };
	const char *startQ[] = { "startAccelerometerUpdatesToQueue:withHandler:", "startGyroUpdatesToQueue:withHandler:",
		"startMagnetometerUpdatesToQueue:withHandler:", "startDeviceMotionUpdatesToQueue:withHandler:" };
	const char *stop[] = { "stopAccelerometerUpdates", "stopGyroUpdates", "stopMagnetometerUpdates", "stopDeviceMotionUpdates" };
	for (int i = 0; i < K_N; i++) {
		const int k = i;
		put(c, active[k], ^BOOL(id self) { return mm_of(self)->active[k]; }, "B@:");
		put(c, getI[k], ^double(id self) { return mm_of(self)->interval[k]; }, "d@:");
		put(c, setI[k], ^void(id self, double v) {
			mm_of(self)->interval[k] = v > 0 ? v : 0.01;
			if (mm_of(self)->active[k]) {           /* (a faster rate takes effect at once) */
				want(v);
				unwant();
			}
		}, "v@:d");
		put(c, data[k], ^id(id self) { return mm_of(self)->active[k] ? data_of(k) : nil; }, "@@:");
		put(c, start[k], ^void(id self) { mm_start(self, k, nil, nil); }, "v@:");
		put(c, startQ[k], ^void(id self, NSOperationQueue *q, id h) { mm_start(self, k, q, h); }, "v@:@@?");
		put(c, stop[k], ^void(id self) { mm_stop(self, k); }, "v@:");
	}
	put(c, "startDeviceMotionUpdatesUsingReferenceFrame:", ^void(id self, NSUInteger f) {
		mm_of(self)->frame = f;
		mm_start(self, K_DM, nil, nil);
	}, "v@:Q");
	put(c, "startDeviceMotionUpdatesUsingReferenceFrame:toQueue:withHandler:", ^void(id self, NSUInteger f, NSOperationQueue *q, id h) {
		mm_of(self)->frame = f;
		mm_start(self, K_DM, q, h);
	}, "v@:Q@@?");
	put(c, "attitudeReferenceFrame", ^NSUInteger(id self) { return mm_of(self)->frame; }, "Q@:");
	put(c, "showsDeviceMovementDisplay", ^BOOL(id self) { return mm_of(self)->shows_display; }, "B@:");
	put(c, "setShowsDeviceMovementDisplay:", ^void(id self, BOOL v) { mm_of(self)->shows_display = v; }, "v@:B");
	put_class(c, "availableAttitudeReferenceFrames", ^NSUInteger(id self) {
		(void)self;
		return CMAttitudeReferenceFrameXArbitraryZVertical | CMAttitudeReferenceFrameXArbitraryCorrectedZVertical |
		    CMAttitudeReferenceFrameXMagneticNorthZVertical | CMAttitudeReferenceFrameXTrueNorthZVertical;
	}, "Q@:");
	stub_rest(c);
}

/* ------------------------------------------------------------------ CMAltimeter */

static const void *alt_key = &alt_key;

@interface HKAltBox : NSObject { @public dispatch_source_t timer; double p0; bool on; } @end
@implementation HKAltBox
- (void)dealloc { if (timer) dispatch_source_cancel(timer); if (on) unwant(); }
@end

/*
 * (12-09, owner: Compass shows coordinates + city now, "still no elevation") Compass's elevation is CMAltimeter's ABSOLUTE
 * altitude (iOS 15+), Apple's +isAbsoluteAltitudeAvailable said no here. Answered: the GPS's altitude (the kernel's last fix,
 * kern.hakios.gnss_fix, as locsim reads it) steadied by the barometer -- the offset GPS - barometric altitude low-passed
 * (30 s), the barometer giving the quick changes. Nothing before the GPS has had a fix.
 */
@interface HKAbsAltData : CMAbsoluteAltitudeData { @public double alt, acc, prec; NSTimeInterval ts; } @end
@implementation HKAbsAltData
- (id)copyWithZone:(NSZone *)zone { (void)zone; return self; }
- (double)altitude { return alt; }
- (double)accuracy { return acc; }
- (double)precision { return prec; }
- (NSTimeInterval)timestamp { return ts; }
@end

static bool gps_altitude(double *alt, double *unc)
{
	char text[200];
	unsigned long long lat_bits, lon_bits, unc_bits, alt_bits, utc_ms, booted_s;
	size_t n = sizeof(text) - 1;
	if (sysctlbyname("kern.hakios.gnss_fix", text, &n, NULL, 0) != 0) return false;
	text[n < sizeof(text) ? n : sizeof(text) - 1] = 0;
	if (sscanf(text, "%llx %llx %llx %llx %llu %llu", &lat_bits, &lon_bits, &unc_bits, &alt_bits, &utc_ms, &booted_s) != 6) return false;
	double lat, lon;
	float u, a;
	uint32_t u32 = (uint32_t)unc_bits, a32 = (uint32_t)alt_bits;
	memcpy(&lat, &lat_bits, 8); memcpy(&lon, &lon_bits, 8); memcpy(&u, &u32, 4); memcpy(&a, &a32, 4);
	if (!isfinite(lat) || !isfinite(lon) || (lat == 0 && lon == 0) || !isfinite(a) || fabs(a) > 20000 || a == 0) return false;
	*alt = a;
	*unc = isfinite(u) && u > 0 && u < 1000 ? u * 1.5 : 30;
	return true;
}

static const void *abs_key = &abs_key;

@interface HKAbsBox : NSObject { @public dispatch_source_t timer; double offset; bool have_offset, on, told; } @end
@implementation HKAbsBox
- (void)dealloc { if (timer) dispatch_source_cancel(timer); if (on) unwant(); }
@end

static void hook_absolute_altitude(Class c)
{
	put_class(c, "isAbsoluteAltitudeAvailable", ^BOOL(id self) { (void)self; return YES; }, "B@:");
	put(c, "startAbsoluteAltitudeUpdatesToQueue:withHandler:", ^void(id self, NSOperationQueue *q, id h) {
		HKAbsBox *b = objc_getAssociatedObject(self, abs_key);
		if (b == nil) { b = [[HKAbsBox alloc] init]; objc_setAssociatedObject(self, abs_key, b, OBJC_ASSOCIATION_RETAIN_NONATOMIC); }
		if (b->timer) dispatch_source_cancel(b->timer);
		if (!b->on) want(0.1);
		b->on = true;
		say("CMAltimeter: absolute altitude asked for (GPS + barometer)");
		id handler = [h copy];
		HKAbsBox *box = b;
		dispatch_source_t t = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_global_queue(QOS_CLASS_UTILITY, 0));
		dispatch_source_set_timer(t, DISPATCH_TIME_NOW, 1000000000ull, 100000000ull);
		dispatch_source_set_event_handler(t, ^{
			state_t s = snapshot();
			double gps, unc, baro = s.pressure_kpa > 0 ? 44330.0 * (1 - pow(s.pressure_kpa / 101.325, 0.1903)) : NAN;
			bool fix = gps_altitude(&gps, &unc);
			double alt;
			if (fix && isfinite(baro)) {
				double d = gps - baro;
				box->offset = box->have_offset ? box->offset + (d - box->offset) / 30.0 : d;
				box->have_offset = true;
			}
			if (box->have_offset && isfinite(baro)) alt = baro + box->offset;
			else if (fix) alt = gps;
			else return;
			if (!box->told) { box->told = true; say("CMAltimeter: absolute altitude given (%s)", isfinite(baro) ? "GPS + barometer" : "GPS"); }
			HKAbsAltData *d = [HKAbsAltData alloc];
			d->alt = alt;
			d->acc = fix ? unc : 30;
			d->prec = isfinite(baro) ? 0.5 : unc;
			d->ts = s.t;
			[q addOperationWithBlock:^{ ((void (^)(id, NSError *))handler)(d, nil); }];
		});
		b->timer = t;
		dispatch_resume(t);
	}, "v@:@@?");
	put(c, "stopAbsoluteAltitudeUpdates", ^void(id self) {
		HKAbsBox *b = objc_getAssociatedObject(self, abs_key);
		if (b == nil) return;
		if (b->timer) { dispatch_source_cancel(b->timer); b->timer = nil; }
		if (b->on) unwant();
		b->on = false;
	}, "v@:");
}

static void hook_altimeter(void)
{
	Class c = objc_getClass("CMAltimeter");
	if (c == Nil) return;
	put_class(c, "isRelativeAltitudeAvailable", ^BOOL(id self) { (void)self; return YES; }, "B@:");
	hook_absolute_altitude(c);
	put(c, "init", ^id(id self) {
		struct objc_super sup = { self, [NSObject class] };
		return ((id (*)(struct objc_super *, SEL))objc_msgSendSuper)(&sup, @selector(init));
	}, "@@:");
	plain_dealloc(c);
	put(c, "startRelativeAltitudeUpdatesToQueue:withHandler:", ^void(id self, NSOperationQueue *q, id h) {
		HKAltBox *b = objc_getAssociatedObject(self, alt_key);
		if (b == nil) { b = [[HKAltBox alloc] init]; objc_setAssociatedObject(self, alt_key, b, OBJC_ASSOCIATION_RETAIN_NONATOMIC); }
		if (b->timer) dispatch_source_cancel(b->timer);
		if (!b->on) want(0.1);
		b->on = true;
		b->p0 = -1;
		id handler = [h copy];
		HKAltBox *box = b;
		dispatch_source_t t = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_global_queue(QOS_CLASS_UTILITY, 0));
		dispatch_source_set_timer(t, DISPATCH_TIME_NOW, 1000000000ull, 100000000ull);
		dispatch_source_set_event_handler(t, ^{
			state_t s = snapshot();
			if (s.pressure_kpa <= 0) return;
			if (box->p0 < 0) box->p0 = s.pressure_kpa;
			HKAltitudeData *d = [HKAltitudeData alloc];
			d->alt = @(44330.0 * (1 - pow(s.pressure_kpa / box->p0, 0.1903)));
			d->press = @(s.pressure_kpa);
			d->ts = s.t;
			[q addOperationWithBlock:^{ ((void (^)(id, NSError *))handler)(d, nil); }];
		});
		b->timer = t;
		dispatch_resume(t);
	}, "v@:@@?");
	put(c, "stopRelativeAltitudeUpdates", ^void(id self) {
		HKAltBox *b = objc_getAssociatedObject(self, alt_key);
		if (b == nil) return;
		if (b->timer) { dispatch_source_cancel(b->timer); b->timer = nil; }
		if (b->on) unwant();
		b->on = false;
	}, "v@:");
	stub_rest(c);
}

/* ------------------------------------------------------------------ CLLocationManager heading */

@interface HKHeading : CLHeading { @public double mag, acc; double xyz[3]; NSDate *when; } @end
@implementation HKHeading
- (id)copyWithZone:(NSZone *)zone { (void)zone; return self; }   /* (immutable; Apple's copy reads internals never made) */
- (CLLocationDirection)magneticHeading { return mag; }
- (CLLocationDirection)trueHeading { return mag; }
- (CLLocationDirectionAccuracy)headingAccuracy { return acc; }
- (CLHeadingComponentValue)x { return xyz[0]; }
- (CLHeadingComponentValue)y { return xyz[1]; }
- (CLHeadingComponentValue)z { return xyz[2]; }
- (NSDate *)timestamp { return when; }
- (NSString *)description { return [NSString stringWithFormat:@"magneticHeading %.1f accuracy %.0f (hakios)", mag, acc]; }
@end

static const void *head_key = &head_key;

@interface HKHeadBox : NSObject { @public dispatch_source_t timer; HKHeading *last; bool on; } @end
@implementation HKHeadBox
- (void)dealloc { if (timer) dispatch_source_cancel(timer); if (on) unwant(); }
@end

static HKHeading *heading_now(CLDeviceOrientation o)
{
	state_t s = snapshot();
	if (s.heading < 0 || s.m_status < 0) return nil;
	HKHeading *h = [HKHeading alloc];
	double v = s.heading;
	if (o == CLDeviceOrientationLandscapeLeft) v += 90;
	else if (o == CLDeviceOrientationLandscapeRight) v -= 90;
	else if (o == CLDeviceOrientationPortraitUpsideDown) v += 180;
	h->mag = fmod(v + 720, 360);
	h->acc = s.m_status >= 3 ? 5 : s.m_status == 2 ? 15 : s.m_status == 1 ? 30 : -1;
	memcpy(h->xyz, s.m, sizeof(h->xyz));
	h->when = [NSDate date];
	return h;
}

static void hook_location_manager(void)
{
	Class c = objc_getClass("CLLocationManager");
	if (c == Nil) return;
	put_class(c, "headingAvailable", ^BOOL(id self) { (void)self; return YES; }, "B@:");
	put(c, "startUpdatingHeading", ^void(CLLocationManager *self) {
		HKHeadBox *b = objc_getAssociatedObject(self, head_key);
		if (b == nil) { b = [[HKHeadBox alloc] init]; objc_setAssociatedObject(self, head_key, b, OBJC_ASSOCIATION_RETAIN_NONATOMIC); }
		if (b->timer) dispatch_source_cancel(b->timer);
		if (!b->on) want(0.02);
		b->on = true;
		__weak CLLocationManager *weak = self;
		HKHeadBox *box = b;
		dispatch_source_t t = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
		dispatch_source_set_timer(t, DISPATCH_TIME_NOW, 50000000ull, 5000000ull);
		dispatch_source_set_event_handler(t, ^{
			CLLocationManager *m = weak;
			if (m == nil) return;
			HKHeading *h = heading_now(m.headingOrientation);
			if (h == nil) return;
			double filter = m.headingFilter;
			if (box->last != nil && filter != kCLHeadingFilterNone) {
				double d = fabs(h->mag - box->last->mag);
				if (d > 180) d = 360 - d;
				if (d < filter) return;
			}
			box->last = h;
			id<CLLocationManagerDelegate> del = m.delegate;
			if ([del respondsToSelector:@selector(locationManager:didUpdateHeading:)]) [del locationManager:m didUpdateHeading:h];
		});
		b->timer = t;
		dispatch_resume(t);
	}, "v@:");
	put(c, "stopUpdatingHeading", ^void(id self) {
		HKHeadBox *b = objc_getAssociatedObject(self, head_key);
		if (b == nil) return;
		if (b->timer) { dispatch_source_cancel(b->timer); b->timer = nil; }
		if (b->on) unwant();
		b->on = false;
	}, "v@:");
	put(c, "heading", ^id(CLLocationManager *self) {
		HKHeadBox *b = objc_getAssociatedObject(self, head_key);
		return b != nil && b->last != nil ? b->last : heading_now(self.headingOrientation);
	}, "@@:");
}

/* ------------------------------------------------------------------ start */

__attribute__((constructor)) static void motion_start(void)
{
	if (proc_name(getpid(), me, sizeof(me)) <= 0) strcpy(me, "?");
	mach_timebase_info_data_t tb;
	mach_timebase_info(&tb);
	ticks_to_s = (double)tb.numer / tb.denom / 1e9;
	char text[160];
	if (!read_text("hw.sensors.sample", text, sizeof(text))) {
		say("no hw.sensors.sample: Apple's CoreMotion stays");
		return;
	}
	/* (no waiting here: this runs on the app's launch path; the hub streams from early in the boot) */
	unsigned number = 0;
	if (sscanf(text, "%u", &number) != 1 || number == 0) {
		say("hw.sensors.sample has no sample (sensor hub off?): Apple's CoreMotion stays");
		return;
	}
	find_crash_getter();
	cal_start();
	hook_motion_manager();
	hook_altimeter();
	hook_location_manager();
	/* (12-09) our data objects answer every Apple getter (stubs where we have no value): Compass's 2nd crash */
	stub_data([HKAccelData class]);
	stub_data([HKGyroData class]);
	stub_data([HKMagData class]);
	stub_data([HKAttitude class]);
	stub_data([HKDeviceMotion class]);
	stub_data([HKAltitudeData class]);
	stub_data([HKAbsAltData class]);
	stub_data([HKHeading class]);
	char mtext[96] = "?";
	read_text("hw.sensors.mag", mtext, sizeof(mtext));
	say("CoreMotion (accel, gyro, mag, device motion), CMAltimeter and CLLocationManager heading answered from the sensor hub "
	    "(sample \"%s\", mag \"%s\")", text, mtext);
}
