/*
 * popsicle's battery level from its voltage (boot-arg vbat=1), ported 2026-11-23 from the 16.5 kernel's hakios.buttons.c
 * (vbat=1 there), on board/spmi.h.
 *
 * The battery's fuel gauge is not this system's: Android reads it on the SoCCP (PMIC_RTR_SOCCP_APPS), and the audio DSP's
 * battery manager (adsp.c / sm8850_dsp.c battmgr) never opens its channel here. What is left to this system is the PMK8850's
 * voltage ADC ("vadc@9000", qcom,spmi-adc5-gen4: slave 0, peripheral 0x90, its interrupts this system's), and on it the
 * charger PMIC's battery sense channel (pmih010x_vbat_sns_qbg: slave 7 on the second bus = 0x27, channel 0x8f). A conversion
 * is asked for as Linux's qcom-spmi-adc5-gen3.c does (registers in qcom-adc5-gen3-common.h): WRITES, but only to that ADC's
 * request registers, and only through a channel the arbiter says is this system's. From the voltage, a charge estimated on
 * a lithium-ion curve (4.45 V full), averaged slowly, handed to iOS's power source every 10 s (hakios_battery_report(),
 * battery.c). Lines on the loader log: "vbat: ...".
 *
 * (2026-12-14) Whether a charger is there, and whether charge goes in, is no longer assumed ("on a charger, charging"
 * below 100 %, as 16.5 showed it): the cable is read from the charger PMIC's USB input (slave 7 on the second bus,
 * peripheral 0x29, its real-time status at 0x10 -- reads only, through the arbiter's observer), looked at every second
 * between two looks at the battery, a change making a look at once (plug_watch_core.h); and charge going in from the
 * charger's input current, on the ADC with the rest. Why, and what is shown from what: vbat_core.h.
 */
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <sys/board/input.h>
#include <sys/systm.h>

#include "kernel.h"
#include "board.h"
#include "log.h"

HAKIOS_DEFINE_SAY(ml_get_interrupts_enabled())

#include "mmio.h"
#include "spmi.h"
#include "plug_watch_core.h"
#include "vbat_core.h"

#define ADC_ID                  0x090           /* slave 0, peripheral 0x90: registers 0x9000 of the PMK8850 */
#define ADC_HS                  0x45            /* handshake: 1 = ready */
#define ADC_STATUS1             0x46            /* [7] conversion fault */
#define ADC_EOC_STS             0x4a            /* [0] result slot 0 converted */
#define ADC_EOC_CLR             0x4b
#define ADC_CONV_ERR_CLR        0x4e
#define ADC_SID                 0x4f            /* then 0x50 channel/request, 0x51 timer, 0x52 digital, 0x53 averaging, 0x54 input, 0x55 settle */
#define ADC_PERPH_CH            0x50
#define ADC_DATA0               0x5c
#define ADC_CONV_REQ            0xe5

#define VBAT_SID                0x27            /* the charger PMIC: slave 7 on the second bus */
#define VBAT_CHANNEL            0x8f
#define IIN_CHANNEL             0x17            /* ... its input current (pmih010x_iin) */
#define VPH_SID                 0x01
#define VPH_CHANNEL             0x8e            /* the PMK8850's system supply */
#define VBAT_SECONDS            10

/* the charger PMIC's USB input (autoboot.c cable_in(): 0x11 with the cable in, 0x04 the moment it comes out) */
#define USBIN_ID                0x729           /* slave 7, peripheral 0x29, on the second bus */
#define USBIN_TYPE              0x04            /* 0x02, a charger's block ... */
#define USBIN_SUBTYPE_WANTED    0xc1            /* ... of this subtype: the USB input */
#define USBIN_INT_RT_STS        0x10
#define USBIN_PLUGIN            0x10
#define CABLE_LOOK_MS           1000            /* how often the cable is looked at between two looks at the battery */

static struct hakios_spmi arb;
static uint32_t load_mv = 105;          /* boot-arg vbat_load_mv: the sag under load added back (see vbat_look) */
static uint32_t iin_charging = VBAT_IIN_CHARGING;  /* boot-arg vbat_iin_charging: the input current's code from which charge goes in; 0 = on the cable is charging */
static uint16_t adc_channel;
static vm_offset_t adc_write;
static struct hakios_spmi usbin_arb;    /* the second bus, for the USB input: read only */
static int usbin_channel = -1;          /* its channel there; -1: none, and the cable is not known */

static const char *
adc_read(uint8_t reg, uint8_t *bytes, uint32_t count)
{
	const char *problem = NULL;

	for (int tries = 0; tries < 3; tries++) {
		hakios_spmi_lock();
		problem = hakios_spmi_read(hakios_spmi_observer(&arb, adc_channel), reg, bytes, count);
		hakios_spmi_unlock();
		if (problem == NULL || strcmp(problem, SPMI_SAYS_DROPPED) != 0) {
			break;
		}
	}
	return problem;
}

/* one byte to one of the ADC's request registers (no others are ever written) */
static const char *
adc_put(uint8_t reg, uint8_t value)
{
	const char *problem = NULL;

	if (!((reg >= ADC_EOC_CLR && reg <= 0x55) || reg == ADC_CONV_REQ) || reg == 0x4c || reg == 0x4d) {
		return "a register that is not to be written";
	}
	for (int tries = 0; tries < 3; tries++) {
		hakios_spmi_lock();
		problem = hakios_spmi_write(adc_write, reg, value);
		hakios_spmi_unlock();
		if (problem == NULL || strcmp(problem, SPMI_SAYS_DROPPED) != 0) {
			break;
		}
	}
	return problem;
}

static uint8_t
adc_byte(uint8_t reg)
{
	uint8_t b = 0xff;

	(void)adc_read(reg, &b, 1);
	return b;
}

static void
adc_wait_ms(unsigned ms)
{
	delay_for_interval(ms, NSEC_PER_MSEC);
}

/* One conversion of a channel of a PMIC: its raw code, or -1. */
static int
adc_convert(uint8_t sid, uint8_t channel)
{
	uint8_t c[7], code[2];
	const char *problem = NULL;
	int i;

	if (adc_byte(ADC_STATUS1) & 0x80) {
		/* a fault left by an earlier request: cleared as Linux clears one */
		(void)adc_put(ADC_CONV_ERR_CLR, 1);
		(void)adc_put(ADC_PERPH_CH, 0);
		(void)adc_put(ADC_CONV_REQ, 1);
	}
	for (i = 0; i < 150 && !(adc_byte(ADC_HS) == 1 && adc_byte(ADC_CONV_REQ) == 0); i++) {
		delay_for_interval(100, NSEC_PER_USEC);
	}
	if (i == 150) {
		say("vbat: the ADC is not ready (handshake %#x)\n", adc_byte(ADC_HS));
		return -1;
	}
	if ((problem = adc_read(ADC_SID, c, 7)) != NULL) {
		say("vbat: ADC setup: %s\n", problem);
		return -1;
	}
	c[0] = sid;                                     /* which PMIC, and on which bus */
	c[1] = 0x80;                                    /* a conversion request, on result slot 0 */
	c[2] = 1;                                       /* at once */
	c[3] = (uint8_t)((c[3] & ~0x3c) | 2 << 4 | 2 << 2);     /* absolute calibration, decimation 1360 */
	c[4] = 0x80;                                    /* averaging on, one sample */
	c[5] = channel;
	c[6] = 0;                                       /* settling 15 us */
	for (i = 0; i < 7 && problem == NULL; i++) {
		problem = adc_put((uint8_t)(ADC_SID + i), c[i]);
	}
	if (problem != NULL || (problem = adc_put(ADC_CONV_REQ, 1)) != NULL) {
		say("vbat: ADC request: %s\n", problem);
		return -1;
	}
	for (i = 0; i < 500 && !(adc_byte(ADC_EOC_STS) & 1); i++) {
		if (adc_byte(ADC_STATUS1) & 0x80) {
			say("vbat: ADC conversion fault (status %#x)\n", adc_byte(ADC_STATUS1));
			break;
		}
		adc_wait_ms(1);
	}
	problem = adc_read(ADC_DATA0, code, 2);
	/* the end of conversion cleared, as Linux does: the clear, then a request that only says "clear" */
	(void)adc_put(ADC_EOC_CLR, 1);
	(void)adc_put(ADC_PERPH_CH, 0);
	(void)adc_put(ADC_CONV_REQ, 1);
	if (i >= 500 || problem != NULL) {
		say("vbat: ADC channel %#x/%#x: no result (%s)\n", sid, channel, problem ? problem : "timed out or a fault");
		return -1;
	}
	return code[0] | code[1] << 8;
}

/* a code of a channel with the 1/3 divider (battery, system supply) in microvolts: 1.875 V full scale at 0x70e4 */
static int
adc_microvolts_div3(int code)
{
	return code < 0 || code > 0x7fff ? -1 : (int)((int64_t)code * 1875000 * 3 / 0x70e4);
}

/* Is the USB cable in? 1 in, 0 out, -1 not known (no USB input found at the start, or a read that failed). Reads only. */
static int
vbat_cable(void)
{
	const char *problem = NULL;
	uint8_t rt = 0;

	if (usbin_channel < 0) {
		return -1;
	}
	for (int tries = 0; tries < 3; tries++) {
		hakios_spmi_lock();
		problem = hakios_spmi_read(hakios_spmi_observer(&usbin_arb, (uint32_t)usbin_channel), USBIN_INT_RT_STS, &rt, 1);
		hakios_spmi_unlock();
		if (problem == NULL || strcmp(problem, SPMI_SAYS_DROPPED) != 0) {
			break;
		}
	}
	return problem != NULL ? -1 : (rt & USBIN_PLUGIN) != 0;
}

static uint64_t
vbat_now_ms(void)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / NSEC_PER_MSEC;
}

/* what the looks keep from one to the next (vbat_thread's alone) */
struct vbat_looks {
	int smoothed;                   /* uV, -1: no reading yet */
	int shown;                      /* tenths of a percent, -1: nothing shown yet */
	int cable;                      /* at the last look: 1, 0, -1 */
	struct vbat_charge charge;
	struct plug_watch watch;
};

/* One look at the battery: the cable, the voltage and the input current, and what iOS is told of them. */
static void
vbat_look(struct vbat_looks *v, unsigned tick)
{
	int cable = vbat_cable(), code = adc_convert(VBAT_SID, VBAT_CHANNEL), uv = adc_microvolts_div3(code);
	int iin = adc_convert(VBAT_SID, IIN_CHANNEL), was = v->charge.charging, now, charging, estimate;
	bool changed;
	struct hakios_battery_state s;

	if (cable < 0 && v->cable >= 0) {
		cable = v->cable;               /* (a read that failed once: the cable as it was, not "not known" for a look) */
	}
	plug_watch_round(&v->watch, cable);
	if (!(uv > 2500000 && uv < 4700000)) {
		if (tick < 3 || tick % 30 == 0) {
			say("vbat: no usable reading (code %d, %d uV)\n", code, uv);
		}
		return;
	}
	now = vbat_charging_now(cable, iin, iin_charging);
	charging = vbat_charge_look(&v->charge, now, cable);
	changed = cable != v->cable || charging != was;
	/*
	 * A slow average: the voltage dips with each burst of work. Begun anew when the cable or the charging changes: the
	 * cell's voltage steps then (by what the charge current costs in its resistance), and that step is no burst.
	 */
	v->smoothed = v->smoothed < 0 || changed ? uv : (v->smoothed * 7 + uv) / 8;
	/* (11-23) the curve is the cell's resting voltage; under iOS 27's load it reads lower: 3622 mV here when HyperOS's
	 * fuel gauge said 28 % (= 3727 mV on the curve) -> vbat_load_mv (default 105) added before the curve, while the
	 * battery gives charge (vbat_core.h): not while it charges, nor at a look that says it does before that is
	 * believed (the cable just in: the cell already reads high) */
	estimate = vbat_estimate_tenths(v->smoothed / 1000, (int)load_mv, charging || now);
	v->shown = vbat_shown_tenths(v->shown, estimate, charging);
	memset(&s, 0, sizeof(s));
	s.size = sizeof(s);
	s.percent_hundredths = v->shown * 10;
	s.voltage_uv = v->smoothed;
	s.temperature_hundredths = 2500;        /* not measured here */
	s.present = 1;
	s.external = cable != 0;                /* (not known: on the cable, as before) */
	s.status = vbat_status(s.external, charging, v->shown);
	hakios_battery_report(&s);
	if (tick < 3 || tick % 30 == 0 || changed) {
		int vph = adc_convert(VPH_SID, VPH_CHANNEL);

		say("vbat: %d mV now (code %#x), %d mV smoothed: %d.%d %% shown (%d.%d %% from the voltage); cable %s, "
		    "charger input code %#x: %s; system supply %d mV\n", uv / 1000, code, v->smoothed / 1000, v->shown / 10,
		    v->shown % 10, estimate / 10, estimate % 10, cable > 0 ? "in" : cable == 0 ? "out" : "not known", iin,
		    s.status == 1 ? "charging" : s.status == 2 ? "on the battery" : s.status == 3 ? "on a charger, not charging" :
		    "full", adc_microvolts_div3(vph) / 1000);
	}
	v->cable = cable;
}

static void
vbat_thread(__unused void *parameter, __unused wait_result_t result)
{
	struct vbat_looks v = { .smoothed = -1, .shown = -1, .cable = -2, .charge = { .charging = -1 } };
	uint8_t is[2] = { 0, 0 };

	plug_watch_reset(&v.watch);
	if (adc_read(0x04, is, 2) == NULL) {
		say("vbat: %s: type %#x, subtype %#x; handshake %#x, status %#x\n", "the PMK8850's voltage ADC", is[0], is[1],
		    adc_byte(ADC_HS), adc_byte(ADC_STATUS1));
	}
	for (unsigned tick = 0;; tick++) {
		vbat_look(&v, tick);
		/* until the next look: the cable every CABLE_LOOK_MS, a change looked at at once, and again as the charger starts */
		for (unsigned waited = 0; waited < VBAT_SECONDS * 1000; waited += CABLE_LOOK_MS) {
			delay_for_interval(CABLE_LOOK_MS, NSEC_PER_MSEC);
			if (usbin_channel >= 0 && (plug_watch_look(&v.watch, vbat_cable(), vbat_now_ms()) ||
			    plug_watch_due(&v.watch, vbat_now_ms()))) {
				break;
			}
		}
	}
}

/* the USB input among the second bus's channels, if it is the block the loader reads (a charger's, of the USB input) */
static void
vbat_find_usbin(void)
{
	if (!hakios_spmi_map_bus1(&usbin_arb)) {
		say("vbat: the second SPMI bus is not to be read: whether the cable is in is not known (taken for in)\n");
		return;
	}
	for (uint32_t n = 0; n < usbin_arb.channels; n++) {
		if (SPMI_ID_OF(hakios_spmi_channel_map(&usbin_arb, n)) == USBIN_ID) {
			uint8_t is[2] = { 0, 0 };
			const char *problem;

			hakios_spmi_lock();
			problem = hakios_spmi_read(hakios_spmi_observer(&usbin_arb, n), USBIN_TYPE, is, 2);
			hakios_spmi_unlock();
			if (problem == NULL && is[0] == 0x02 && is[1] == USBIN_SUBTYPE_WANTED) {
				usbin_channel = (int)n;
				say("vbat: channel %u of the second bus is the charger's USB input: the cable is followed\n", n);
				return;
			}
			say("vbat: the charger's USB input (channel %u of the second bus) is type %#x subtype %#x (%s): not read\n", n,
			    is[0], is[1], problem != NULL ? problem : "not the USB input");
			return;
		}
	}
	say("vbat: no channel for the charger's USB input: whether the cable is in is not known (taken for in)\n");
}

void
hakios_vbat_init(void)
{
	uint32_t wanted = 0;
	thread_t thread;
	bool found = false;

	if (!PE_parse_boot_argn("vbat", &wanted, sizeof(wanted)) || wanted == 0) {
		return;
	}
	PE_parse_boot_argn("vbat_load_mv", &load_mv, sizeof(load_mv));
	load_mv = load_mv > 400 ? 400 : load_mv;
	/* vbat_iin_charging=CODE: the charger's input current code from which charge is taken to go in (vbat_core.h); 0: the
	 * cable in is charging, as before 2026-12-14 */
	PE_parse_boot_argn("vbat_iin_charging", &iin_charging, sizeof(iin_charging));
	iin_charging = iin_charging > 0x7fff ? 0x7fff : iin_charging;
	if (hakios_board()->spmi.core == 0 || hakios_board()->spmi.channels == 0) {
		say("vbat: disabled: the SoC file's spmi { } does not say where the arbiter is\n");
		return;
	}
	if (!hakios_spmi_map(&arb) || arb.version >> 28 != 8) {
		/* (the ADC's addresses and the request layout are popsicle's: PMK8850 on an arbiter of version 8) */
		say("vbat: disabled: PMIC arbiter version %#x, not 8\n", arb.version);
		return;
	}
	for (uint32_t n = 0; n < arb.channels; n++) {
		uint32_t map = hakios_spmi_channel_map(&arb, n);

		if (map != 0 && SPMI_ID_OF(map) == ADC_ID) {
			uint32_t owner = hakios_spmi_channel_owner(&arb, n);

			say("vbat: channel %u is the PMK8850's voltage ADC; written by system %u%s\n", n, owner,
			    owner == arb.system ? ", which is us" : "");
			if (owner == arb.system) {
				adc_channel = (uint16_t)n;
				found = true;
			}
		}
	}
	if (!found) {
		say("vbat: the voltage ADC is not this system's to ask: no battery level\n");
		return;
	}
	adc_write = hakios_spmi_map_write(&arb, adc_channel);
	if (adc_write == 0) {
		say("vbat: the ADC's write channel cannot be mapped\n");
		return;
	}
	vbat_find_usbin();
	if (kernel_thread_start(vbat_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
