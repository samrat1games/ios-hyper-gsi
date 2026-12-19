/*
 * What popsicle's battery is shown as, from its voltage and from its charger's USB input (bsd/dev/board/vbat.c): the
 * arithmetic alone, so that the host tests it (workbench/vbat_driver_test.c).
 *
 * (2026-12-14) Until now the voltage alone was looked at, and the rest assumed: a charger always there ("these runs
 * need the USB cable"), charging below 100 % and full at 100, and the voltage's charge with the sag under load
 * (vbat_load_mv) added back whatever the charger did. The phone's own logs say otherwise:
 *
 *   11-26   the cable in, the charger's input current code steady at 0x98a: the cell went from 3717 to 3420 mV
 *           over the run (50 % to 3 %), and iOS was told "charging" all along -- a computer's port gives less than
 *           iOS takes
 *   12-10   the cable in, the code steady at 0x1cbd: the cell rose from 4126 to 4206 mV -- it charged
 *   12-14   ten runs started by the charger, the cable in: the code 0 to 5 (0xfffc, 0xffff: a little below 0), the
 *           system supply below the cell (4381 against 4387 mV): nothing came in from the cable, the phone ran on its
 *           battery, and iOS was told "charging" or "full"
 *   and     the phone runs without the cable since 12-12 (untethered, the boot menu): still "on a charger"
 *
 * So now: whether the cable is in is read from the charger itself (its USB input's real-time status, as the loader's
 * menu reads it: autoboot.c cable_in()), and charge is taken to go in only while the input current's code is at least
 * vbat_iin_charging (VBAT_IIN_CHARGING), which parts the runs above: 0x98a and below the battery gave charge, 0x1cbd
 * it took it. A charging state is believed once two looks in a row say it (the code swings while the cell is full:
 * 0x784 to 0x1cbc in one run), except that the cable out is believed at once. The sag under load is added back only
 * while the battery gives charge: while it takes it, the cell reads above its resting voltage, not below. What is
 * shown moves as battery_core.h has it -- up only while charging, down only while not -- so that a burst of work
 * (some tens of mV, and 20 mV is 5 % in the middle of the curve) no longer moves the percentage up and down; and up
 * at most VBAT_CHARGE_STEP_TENTHS a look, for the voltage while charging says more than the charge is.
 */
#ifndef HAKIOS_VBAT_CORE_H
#define HAKIOS_VBAT_CORE_H

#include <stdint.h>

#include "battery_core.h"

#define VBAT_IIN_CHARGING       0x1000  /* the input current's code from which charge goes in (boot-arg vbat_iin_charging) */
#define VBAT_CHARGE_LOOKS       2       /* looks in a row that say charging (or not) before it is believed */
#define VBAT_CHARGE_STEP_TENTHS 1       /* how far what is shown goes up at a look while charging (every 10 s: 0.6 % a minute) */

/* charge from voltage, tenths of a percent: a lithium-ion polymer cell of 4.45 V full (the device tree's max_vbat 4455 mV) */
static inline int
vbat_tenths_at(int mv)
{
	static const int16_t curve[][2] = {
		{ 4400, 100 }, { 4330, 95 }, { 4260, 90 }, { 4190, 85 }, { 4120, 80 }, { 4060, 75 }, { 4000, 70 },
		{ 3950, 65 }, { 3900, 60 }, { 3860, 55 }, { 3820, 50 }, { 3795, 45 }, { 3775, 40 }, { 3755, 35 },
		{ 3735, 30 }, { 3715, 25 }, { 3695, 20 }, { 3665, 15 }, { 3625, 10 }, { 3575, 5 }, { 3400, 0 },
	};

	if (mv >= curve[0][0]) {
		return 1000;
	}
	for (unsigned i = 1; i < sizeof(curve) / sizeof(curve[0]); i++) {
		if (mv >= curve[i][0]) {
			return curve[i][1] * 10 + (curve[i - 1][1] - curve[i][1]) * 10 * (mv - curve[i][0]) / (curve[i - 1][0] - curve[i][0]);
		}
	}
	return 0;
}

/*
 * Whether charge goes in by this look: CABLE 1 in, 0 out, -1 not known (as before: in); IIN_CODE the input current's
 * code as the ADC gives it (16 bits, signed: 0xfffc is a little below 0), -1 for no reading; THRESHOLD 0 for "on the
 * cable is charging", as before this.
 */
static inline int
vbat_charging_now(int cable, int iin_code, unsigned threshold)
{
	if (cable == 0) {
		return 0;
	}
	if (threshold == 0 || iin_code < 0) {
		return 1;
	}
	return (int16_t)(uint16_t)iin_code >= (int)threshold;
}

struct vbat_charge {
	int charging;                   /* what is believed: 1 charging, 0 not, -1 nothing yet */
	unsigned against;               /* looks in a row that said otherwise */
};

/* A look said NOW (vbat_charging_now()) with the cable CABLE: what is believed after it. */
static inline int
vbat_charge_look(struct vbat_charge *c, int now, int cable)
{
	if (c->charging < 0 || cable == 0 || now == c->charging) {
		c->charging = now;
		c->against = 0;
	} else if (++c->against >= VBAT_CHARGE_LOOKS) {
		c->charging = now;
		c->against = 0;
	}
	return c->charging;
}

/* the charge at SMOOTHED_MV, tenths of a percent: the sag under load (LOAD_MV) added back while the battery gives charge */
static inline int
vbat_estimate_tenths(int smoothed_mv, int load_mv, int charging)
{
	return vbat_tenths_at(smoothed_mv + (charging ? 0 : load_mv));
}

/* What is shown after a look: battery_core.h's way (SHOWN < 0: nothing yet), up at most VBAT_CHARGE_STEP_TENTHS. */
static inline int
vbat_shown_tenths(int shown, int estimate, int charging)
{
	int next = bat_shown_tenths(shown, estimate, charging);

	if (shown >= 0 && next > shown + VBAT_CHARGE_STEP_TENTHS && charging) {
		next = shown + VBAT_CHARGE_STEP_TENTHS;
	}
	return next;
}

/* POWER_SUPPLY_STATUS_* for iOS's power source: 1 charging, 2 discharging (no charger), 3 on a charger and not charging, 4 full */
static inline int
vbat_status(int external, int charging, int shown_tenths)
{
	return !external ? 2 : shown_tenths >= 1000 ? 4 : charging ? 1 : 3;
}

#endif /* HAKIOS_VBAT_CORE_H */
