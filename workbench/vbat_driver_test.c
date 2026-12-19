/*
 * popsicle's battery from its voltage (drivers/board/vbat.c), run as a host program against the model of the PMIC
 * arbiter (spmi_model.h): a version 8 arbiter with two buses, the PMK8850's voltage ADC on the first (which converts
 * the charger PMIC's channels: the cell's voltage, the charger's input current, and the system supply), and the
 * charger PMIC's USB input on the second, whose real-time status says whether the cable is in. What iOS's power source
 * is handed is what is checked: whether a charger is there, whether it charges, and the percentage.
 *
 * (2026-12-14) The runs these stand for are the phone's own (vbat_core.h): on the cable and charging (the input
 * current's code 0x1cbd, the cell rising), on the cable and not charging (0x98a, the cell falling; 0 to 5 when nothing
 * comes in at all), and without the cable.
 *
 *   vbat_driver_test SCENARIO      one scenario a process: the driver keeps its state in statics
 */
#include <time.h>
#include <unistd.h>

#include "fakekernel.h"
#include "spmi_model.h"

extern char log_text[];

/* ---- the hardware's model ----------------------------------------------------------------------- */

#define ADC_HS          0x45
#define ADC_STATUS1     0x46
#define ADC_EOC_STS     0x4a
#define ADC_EOC_CLR     0x4b
#define ADC_SID         0x4f
#define ADC_PERPH_CH    0x50
#define ADC_CHANNEL     0x54
#define ADC_DATA0       0x5c
#define ADC_CONV_REQ    0xe5

#define FIRST_BUS       24              /* the first bus's channels; the second's follow */
#define CABLE_IN        0x11            /* the USB input's real-time status, as read on the phone */
#define CABLE_OUT       0x04

static struct spmi_peripheral adc, usbin;
/* what the ADC converts (the model's lock held to change them: spmi_set_value()) */
static int cell_mv = 3900, iin_code, vph_mv = 3890;
static int iin_low_once;                /* so many of the next input current conversions read 0 */
static unsigned bad_adc_writes, other_conversions, iin_conversions;

/* a voltage behind the 1/3 divider as the ADC gives it: 1.875 V full scale at 0x70e4 */
static int
code_of_mv(int mv)
{
	return (int)((int64_t)mv * 1000 * 0x70e4 / 5625000) + 1;
}

static void
adc_written(struct spmi_peripheral *p, uint8_t reg, uint8_t value)
{
	if (!((reg >= ADC_EOC_CLR && reg <= 0x55) || reg == ADC_CONV_REQ) || reg == 0x4c || reg == 0x4d) {
		bad_adc_writes++;
		fprintf(stderr, "MODEL: a write to register 0x%02x of the ADC, which is not one of its request registers\n", reg);
	}
	if (reg == ADC_CONV_REQ) {
		if (value == 1 && p->reg[ADC_PERPH_CH] == 0x80) {
			/* a conversion of the channel at 0x54 of the PMIC at 0x4f, on result slot 0 */
			uint8_t sid = p->reg[ADC_SID], channel = p->reg[ADC_CHANNEL];
			int code = 0;

			if (sid == 0x27 && channel == 0x8f) {
				code = code_of_mv(cell_mv);
			} else if (sid == 0x27 && channel == 0x17) {
				iin_conversions++;
				code = iin_low_once > 0 ? (iin_low_once--, 0) : iin_code;
			} else if (sid == 0x01 && channel == 0x8e) {
				code = code_of_mv(vph_mv);
			} else {
				other_conversions++;
			}
			p->reg[ADC_DATA0] = (uint8_t)code;
			p->reg[ADC_DATA0 + 1] = (uint8_t)(code >> 8);
			p->reg[ADC_EOC_STS] |= 1;
		} else if (value == 1 && p->reg[ADC_PERPH_CH] == 0) {
			p->reg[ADC_EOC_STS] &= (uint8_t)~1;
		}
		return;                 /* (the request register reads 0 again: the ADC took it) */
	}
	if (reg == ADC_EOC_CLR) {
		p->reg[ADC_EOC_STS] &= (uint8_t)~1;
		return;
	}
	p->reg[reg] = value;
}

static void
set_value(int *what, int value)
{
	pthread_mutex_lock(&spmi.lock);
	*what = value;
	pthread_mutex_unlock(&spmi.lock);
}

uint32_t hakios_test_rd(vm_offset_t address) { return spmi_model_rd(address); }
void hakios_test_wr(vm_offset_t address, uint32_t value) { spmi_model_wr(address, value); }
vm_offset_t ml_io_map(vm_offset_t phys, vm_size_t size __unused) { return phys; }

/* the one lock of the bus is the buttons' driver's (bsd/dev/board/buttons.c) */
static pthread_mutex_t bus = PTHREAD_MUTEX_INITIALIZER;
void hakios_spmi_lock(void) { pthread_mutex_lock(&bus); }
void hakios_spmi_unlock(void) { pthread_mutex_unlock(&bus); }

/* ---- what iOS's power source is handed (bsd/dev/board/battery.c, then iokit/Kernel/BoardBattery.cpp) ---- */

/* The driver's includes are the kernel's: the fake kernel answers for them. */
#pragma GCC diagnostic ignored "-Wformat"
#define KERNEL 1
#define HAKIOS_MMIO_TEST 1
#include <sys/board/input.h>

#define REPORTS         20000
static pthread_mutex_t reports_lock = PTHREAD_MUTEX_INITIALIZER;
static struct hakios_battery_state reports[REPORTS];
static unsigned reported;

void
hakios_battery_report(const struct hakios_battery_state *state)
{
	pthread_mutex_lock(&reports_lock);
	if (reported < REPORTS) {
		reports[reported] = *state;
	}
	reported++;
	pthread_mutex_unlock(&reports_lock);
}

/* the last report, or one of zeros before the first */
static struct hakios_battery_state
last(void)
{
	struct hakios_battery_state s;

	pthread_mutex_lock(&reports_lock);
	memset(&s, 0, sizeof(s));
	if (reported > 0) {
		s = reports[(reported < REPORTS ? reported : REPORTS) - 1];
	}
	pthread_mutex_unlock(&reports_lock);
	return s;
}

static unsigned
reports_so_far(void)
{
	unsigned n;

	pthread_mutex_lock(&reports_lock);
	n = reported < REPORTS ? reported : REPORTS;
	pthread_mutex_unlock(&reports_lock);
	return n;
}

#include "board/board.c"
#include "board/vbat.c"

static int failures;
/* (to stderr: this driver also prints every line of its log, which main() sends nowhere) */
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)
#define WAIT_FOR(cond, ms) do { for (int waited = 0; !(cond) && waited < (ms); waited += 5) usleep(5000); } while (0)

/* ---- a phone: popsicle's kind of arbiter, the ADC as the firmware leaves it, the cable CABLE ---- */

static void
phone(const char *arguments, int cable)
{
	static struct hakios_board copy;
	const struct hakios_board *b;

	board = "phone-scmi";
	b = hakios_board();
	if (b == NULL) {
		CHECK(b != NULL, "the made-up phone with an arbiter of version 8");
		return;
	}
	/* (that phone with a second bus: its owners' table where popsicle's is from its first's) */
	copy = *b;
	copy.spmi.cnfg_bus1 = copy.spmi.cnfg + 0x1b000;
	found = &copy;
	spmi.core = copy.spmi.core;
	spmi.cnfg = copy.spmi.cnfg;
	spmi.channels = copy.spmi.channels;
	spmi.ee = copy.spmi.ee;
	spmi.observer = copy.spmi.observer;
	spmi.version = 0x80000001;
	spmi.channel_map = copy.spmi.channel_map;
	spmi.cnfg1 = copy.spmi.cnfg_bus1;
	spmi.says_channels = FIRST_BUS + 1;
	spmi.second = 40;

	adc.id = 0x090;                 /* the PMK8850's voltage ADC: slave 0, peripheral 0x90 */
	adc.reg[0x04] = 0x2e;
	adc.reg[0x05] = 0x01;
	adc.reg[ADC_HS] = 1;
	adc.written = adc_written;
	spmi_channel(5, &adc, spmi.ee);
	if (cable >= 0) {
		usbin.id = 0x729;       /* the charger's USB input: slave 7, peripheral 0x29, second bus; another system's */
		usbin.bus = 1;
		usbin.reg[0x04] = 0x02;
		usbin.reg[0x05] = 0xc1;
		usbin.reg[0x10] = cable ? CABLE_IN : CABLE_OUT;
		spmi_channel(FIRST_BUS + 9, &usbin, 2);
	}
	board = "phone-scmi";
	fake_delay_divisor = 100;       /* a look every 10 s: every 100 ms here; the cable every 10 ms */
	boot_args = arguments;
}

/* what it must never do, whatever the scenario: write to the charger, or to the ADC other than its request registers */
static void
only_reads(void)
{
	CHECK(usbin.writes == 0 && spmi.denied == 0, "the charger's USB input is only read: %u writes, %u refused", usbin.writes,
	    spmi.denied);
	CHECK(bad_adc_writes == 0 && other_conversions == 0, "the ADC asked only for its three channels: %u, %u", bad_adc_writes,
	    other_conversions);
	CHECK(spmi.elsewhere == 0, "nothing outside the arbiter: %u", spmi.elsewhere);
}

static void
plug(bool in)
{
	spmi_set(&usbin, 0x10, in ? CABLE_IN : CABLE_OUT);
}

/* ---- scenarios ---------------------------------------------------------------------------------- */

/* vbat_core.h's arithmetic */
static void
the_arithmetic(void)
{
	struct vbat_charge c = { .charging = -1 };

	CHECK(vbat_tenths_at(4400) == 1000 && vbat_tenths_at(4500) == 1000 && vbat_tenths_at(3400) == 0 &&
	    vbat_tenths_at(3000) == 0, "the ends of the curve");
	CHECK(vbat_tenths_at(3820) == 500 && vbat_tenths_at(3840) == 525, "a point of it and between two: %d, %d",
	    vbat_tenths_at(3820), vbat_tenths_at(3840));
	for (int mv = 3300, before = -1; mv <= 4500; mv++) {
		CHECK(vbat_tenths_at(mv) >= before, "the curve never goes down: %d mV", mv);
		before = vbat_tenths_at(mv);
	}
	/* the runs of vbat_core.h: 0x1cbd charged, 0x98a and 0 to 5 (0xfffc a little below 0) did not */
	CHECK(vbat_charging_now(1, 0x1cbd, VBAT_IIN_CHARGING) == 1 && vbat_charging_now(1, 0x98a, VBAT_IIN_CHARGING) == 0 &&
	    vbat_charging_now(1, 0x5, VBAT_IIN_CHARGING) == 0 && vbat_charging_now(1, 0xfffc, VBAT_IIN_CHARGING) == 0,
	    "the input current says whether charge goes in");
	CHECK(vbat_charging_now(0, 0x1cbd, VBAT_IIN_CHARGING) == 0, "no cable, no charging");
	CHECK(vbat_charging_now(-1, 0x1cbd, VBAT_IIN_CHARGING) == 1 && vbat_charging_now(-1, 0x98a, VBAT_IIN_CHARGING) == 0,
	    "the cable not known: the current alone");
	CHECK(vbat_charging_now(1, -1, VBAT_IIN_CHARGING) == 1 && vbat_charging_now(1, 0, 0) == 1,
	    "no reading of the current, or vbat_iin_charging=0: on the cable is charging, as before");
	CHECK(vbat_charge_look(&c, 1, 1) == 1, "the first look is believed");
	CHECK(vbat_charge_look(&c, 0, 1) == 1 && vbat_charge_look(&c, 1, 1) == 1 && vbat_charge_look(&c, 0, 1) == 1,
	    "one look that says otherwise is not");
	CHECK(vbat_charge_look(&c, 0, 1) == 0, "two in a row are");
	CHECK(vbat_charge_look(&c, 1, 1) == 0 && vbat_charge_look(&c, 0, 0) == 0 && vbat_charge_look(&c, 1, 1) == 0,
	    "the cable out is believed at once, and one look after it is not enough to charge");
	CHECK(vbat_estimate_tenths(3622, 105, 0) == vbat_tenths_at(3727) && vbat_estimate_tenths(4126, 105, 1) == vbat_tenths_at(4126),
	    "the sag under load added back only while the battery gives charge");
	CHECK(vbat_shown_tenths(-1, 640, 1) == 640, "the first look is shown as it is");
	CHECK(vbat_shown_tenths(640, 700, 1) == 641 && vbat_shown_tenths(640, 600, 1) == 640, "charging: up a tenth at a time, never down");
	CHECK(vbat_shown_tenths(640, 600, 0) == 638 && vbat_shown_tenths(640, 700, 0) == 640, "not charging: down a little, never up");
	CHECK(vbat_shown_tenths(640, 400, 0) == 620 && vbat_shown_tenths(640, 900, 1) == 641, "far off: down faster, up never faster");
	CHECK(vbat_status(0, 0, 500) == 2 && vbat_status(0, 1, 1000) == 2 && vbat_status(1, 1, 500) == 1 &&
	    vbat_status(1, 0, 500) == 3 && vbat_status(1, 0, 1000) == 4 && vbat_status(1, 1, 1000) == 4,
	    "the status: no charger, charging, on a charger not charging, full");
}

/* no cable: on the battery, and the sag under load added back */
static void
on_the_battery(void)
{
	struct hakios_battery_state s;

	phone("vbat=1", 0);
	cell_mv = 3900;
	iin_code = 0;
	hakios_vbat_init();
	WAIT_FOR(reports_so_far() >= 3, 3000);
	s = last();
	CHECK(s.external == 0 && s.status == 2, "no charger: %d, status %d", s.external, s.status);
	CHECK(s.percent_hundredths >= vbat_tenths_at(4004) * 10 && s.percent_hundredths <= vbat_tenths_at(4006) * 10,
	    "3900 mV under load is the charge at 4005 mV: %d", s.percent_hundredths);
	CHECK(logged("channel 9 of the second bus is the charger's USB input") && logged("cable out") &&
	    logged("on the battery"), "said: %s", log_text);
	only_reads();
}

/* the cable in and charge going in (12-10's run: 0x1cbd, 4126 mV): charging, and the voltage as it reads */
static void
charging(void)
{
	struct hakios_battery_state s;

	phone("vbat=1", 1);
	cell_mv = 4126;
	iin_code = 0x1cbd;
	hakios_vbat_init();
	WAIT_FOR(reports_so_far() >= 3, 3000);
	s = last();
	CHECK(s.external == 1 && s.status == 1, "on a charger, charging: %d, status %d", s.external, s.status);
	/* (it was 87.9 %: 4126 mV and the sag under load on top of what charging lifts it by) */
	CHECK(s.percent_hundredths <= vbat_tenths_at(4127) * 10 && s.percent_hundredths < 8500, "%d", s.percent_hundredths);
	CHECK(logged("cable in") && logged(": charging;"), "said: %s", log_text);
	only_reads();
}

/* the cable in and nothing coming in (the 12-14 runs, the 11-26 one): not charging; full when the cell is */
static void
on_a_charger_not_charging(void)
{
	struct hakios_battery_state s;

	phone("vbat=1", 1);
	cell_mv = 3717;
	iin_code = 0x98a;
	hakios_vbat_init();
	WAIT_FOR(reports_so_far() >= 3, 3000);
	s = last();
	CHECK(s.external == 1 && s.status == 3, "11-26: on a charger, not charging: %d, status %d", s.external, s.status);
	CHECK(logged(": on a charger, not charging;"), "said: %s", log_text);
	only_reads();
}

/* the 12-14 runs: the cable in, the cell full, nothing coming in: full, not charging */
static void
full_on_the_cable(void)
{
	struct hakios_battery_state s;

	phone("vbat=1", 1);
	cell_mv = 4390;
	iin_code = 0xfffc;
	hakios_vbat_init();
	WAIT_FOR(reports_so_far() >= 3, 3000);
	s = last();
	CHECK(s.external == 1 && s.status == 4 && s.percent_hundredths == 10000, "status %d, %d", s.status, s.percent_hundredths);
	only_reads();
}

/* vbat_iin_charging=0: on the cable is charging, whatever comes in (as before) */
static void
as_before_if_asked(void)
{
	phone("vbat=1 vbat_iin_charging=0", 1);
	cell_mv = 3900;
	iin_code = 0;
	hakios_vbat_init();
	WAIT_FOR(reports_so_far() >= 3, 3000);
	CHECK(last().external == 1 && last().status == 1, "status %d", last().status);
	only_reads();
}

/* a phone where the USB input is not to be found: on the cable, as before, the current deciding */
static void
cable_not_known(void)
{
	phone("vbat=1", -1);
	cell_mv = 3900;
	iin_code = 0x1cbd;
	hakios_vbat_init();
	WAIT_FOR(reports_so_far() >= 3, 3000);
	CHECK(last().external == 1 && last().status == 1, "%d, status %d", last().external, last().status);
	CHECK(logged("no channel for the charger's USB input") && logged("cable not known"), "said: %s", log_text);
	set_value(&iin_code, 0x5);
	WAIT_FOR(last().status == 3, 3000);
	CHECK(last().external == 1 && last().status == 3, "%d, status %d", last().external, last().status);
	only_reads();
}

/* a block at the USB input's address that is something else is not read */
static void
not_the_usb_input(void)
{
	phone("vbat=1", 0);
	usbin.reg[0x05] = 0xc2;
	cell_mv = 3900;
	hakios_vbat_init();
	WAIT_FOR(reports_so_far() >= 3, 3000);
	CHECK(last().external == 1, "taken for in, as before: %d", last().external);
	CHECK(logged("is type 0x2 subtype 0xc2 (not the USB input): not read"), "said: %s", log_text);
	only_reads();
}

/* the cable pulled out and put back: followed within a moment, not at the next look */
static void
plug_followed(void)
{
	unsigned n;
	struct timespec t0, t1;

	phone("vbat=1", 1);
	fake_delay_divisor = 2;         /* a look every 5 s here, the cable every 500 ms */
	cell_mv = 4000;
	iin_code = 0x1cbd;
	hakios_vbat_init();
	WAIT_FOR(last().status == 1, 3000);
	CHECK(last().status == 1, "charging first: %d", last().status);
	/* (pulled out just after a look: the next is 5 s away) */
	n = reports_so_far();
	WAIT_FOR(reports_so_far() > n, 8000);
	clock_gettime(CLOCK_MONOTONIC, &t0);
	plug(false);
	set_value(&iin_code, 0);
	WAIT_FOR(last().external == 0, 3000);
	clock_gettime(CLOCK_MONOTONIC, &t1);
	CHECK(last().external == 0 && last().status == 2, "out: %d, status %d", last().external, last().status);
	CHECK((t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000 < 2000,
	    "seen at the cable's look, not 5 s later at the battery's");
	/* in again: the charger starts a moment later; the looks after a change see it */
	plug(true);
	WAIT_FOR(last().external == 1, 3000);
	CHECK(last().external == 1 && last().status == 3, "in, nothing yet: %d, status %d", last().external, last().status);
	set_value(&iin_code, 0x1cbd);
	WAIT_FOR(last().status == 1, 6000);
	CHECK(last().status == 1, "and then charging, in the looks after the change: %d", last().status);
	CHECK(logged("cable out") && logged("cable in"), "both said: %s", log_text);
	only_reads();
}

/* the USB input not answering for a while: the cable as it was, not "taken for in" */
static void
a_read_that_fails(void)
{
	unsigned from;

	phone("vbat=1", 0);
	cell_mv = 3900;
	hakios_vbat_init();
	WAIT_FOR(reports_so_far() >= 3, 3000);
	from = reports_so_far();
	pthread_mutex_lock(&spmi.lock);
	usbin.silent = true;
	pthread_mutex_unlock(&spmi.lock);
	WAIT_FOR(reports_so_far() > from + 2, 3000);
	pthread_mutex_lock(&spmi.lock);
	usbin.silent = false;
	pthread_mutex_unlock(&spmi.lock);
	CHECK(reports_so_far() > from + 2, "looks made while it did not answer");
	pthread_mutex_lock(&reports_lock);
	for (unsigned i = from; i < reported && i < REPORTS; i++) {
		CHECK(reports[i].external == 0 && reports[i].status == 2, "report %u: %d, status %d", i, reports[i].external,
		    reports[i].status);
	}
	pthread_mutex_unlock(&reports_lock);
	only_reads();
}

/* the input current low for one look while charging (its code swings): still charging */
static void
one_look_is_not_believed(void)
{
	unsigned from;

	phone("vbat=1", 1);
	cell_mv = 4000;
	iin_code = 0x1cbd;
	hakios_vbat_init();
	WAIT_FOR(last().status == 1, 3000);
	from = reports_so_far();
	set_value(&iin_low_once, 1);
	WAIT_FOR(reports_so_far() > from + 4, 3000);
	pthread_mutex_lock(&reports_lock);
	for (unsigned i = from; i < reported && i < REPORTS; i++) {
		CHECK(reports[i].status == 1, "report %u: status %d", i, reports[i].status);
	}
	pthread_mutex_unlock(&reports_lock);
	CHECK(iin_low_once == 0, "the low look was made");
	only_reads();
}

/* a burst of work on the battery: the percentage goes down a little, and not back up after it */
static void
steady_under_load(void)
{
	unsigned from;
	int first, lowest = 100000;

	phone("vbat=1", 0);
	cell_mv = 3830;
	hakios_vbat_init();
	WAIT_FOR(reports_so_far() >= 3, 3000);
	first = last().percent_hundredths;
	from = reports_so_far();
	set_value(&cell_mv, 3790);      /* 40 mV under a load: 10 % on the curve here */
	usleep(400 * 1000);
	set_value(&cell_mv, 3830);
	usleep(800 * 1000);
	pthread_mutex_lock(&reports_lock);
	for (unsigned i = from; i < reported && i < REPORTS; i++) {
		int before = reports[i - 1].percent_hundredths;

		CHECK(reports[i].percent_hundredths <= before && before - reports[i].percent_hundredths <= 20,
		    "report %u: %d after %d: down a little at a time, never up", i, reports[i].percent_hundredths, before);
		lowest = reports[i].percent_hundredths < lowest ? reports[i].percent_hundredths : lowest;
	}
	pthread_mutex_unlock(&reports_lock);
	CHECK(first - lowest < 400, "the burst moved it %d, not the 10 %% the voltage said", first - lowest);
	CHECK(last().percent_hundredths <= first, "and it did not come back up past where it was");
	only_reads();
}

/* charging: up a little at a time, however far above the voltage puts it */
static void
charging_climbs_slowly(void)
{
	unsigned from;

	phone("vbat=1", 0);
	cell_mv = 3830;
	hakios_vbat_init();
	WAIT_FOR(reports_so_far() >= 3, 3000);
	from = reports_so_far();
	set_value(&iin_code, 0x1cbd);
	set_value(&cell_mv, 3950);
	plug(true);
	usleep(800 * 1000);
	pthread_mutex_lock(&reports_lock);
	for (unsigned i = from + 1; i < reported && i < REPORTS; i++) {
		int before = reports[i - 1].percent_hundredths;

		CHECK(reports[i].percent_hundredths >= before - 20 && reports[i].percent_hundredths - before <= 10,
		    "report %u: %d after %d", i, reports[i].percent_hundredths, before);
	}
	pthread_mutex_unlock(&reports_lock);
	CHECK(last().status == 1, "charging: %d", last().status);
	only_reads();
}

/* off unless asked for */
static void
off_by_default(void)
{
	phone("", 1);
	hakios_vbat_init();
	usleep(200 * 1000);
	CHECK(reports_so_far() == 0 && spmi.transfers == 0, "nothing without vbat=1: %u reports", reports_so_far());
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "the_arithmetic", the_arithmetic }, { "on_the_battery", on_the_battery }, { "charging", charging },
		{ "on_a_charger_not_charging", on_a_charger_not_charging }, { "full_on_the_cable", full_on_the_cable },
		{ "as_before_if_asked", as_before_if_asked },
		{ "cable_not_known", cable_not_known }, { "not_the_usb_input", not_the_usb_input }, { "plug_followed", plug_followed },
		{ "a_read_that_fails", a_read_that_fails }, { "one_look_is_not_believed", one_look_is_not_believed }, { "steady_under_load", steady_under_load },
		{ "charging_climbs_slowly", charging_climbs_slowly }, { "off_by_default", off_by_default },
	};

	if (argc < 2) {
		for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
			printf("%s\n", scenarios[i].name);
		}
		return 0;
	}
	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (strcmp(argv[1], scenarios[i].name) == 0) {
			/* the driver's own lines are not the test's result */
			if (freopen("/dev/null", "w", stdout) == NULL) {
				return 2;
			}
			scenarios[i].run();
			fprintf(stderr, "%-26s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	fprintf(stderr, "no scenario %s\n", argv[1]);
	return 2;
}
