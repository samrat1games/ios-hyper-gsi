/*
 * (2026-11-22, iOS 27 track) Brought from the iOS 16.5 port (bsd/dev/hakios.synaptics.c) as it was there: feature
 * "touch-s3910", started by board/drivers.c; boot-arg syna=N as before, or touchscreen=1 for syna=3.
 */
/*
 * The main touch screen of the Xiaomi 17 Pro Max (popsicle): a Synaptics S3910P speaking TouchComm on the SPI
 * bus of serial engine 0 of the SoC's fourth QUP wrapper. First steps only: find out what state the boot loader
 * left it in, then wake it and read what it says. Only with boot-arg syna=N; every address below is this phone's.
 *
 *   syna=1   survey, read only: the pins, the engine's clocks, its firmware if those run, the I/O supply's
 *            RPMh address. Nothing is written anywhere.
 *   syna=2   bring-up: analog supply on (GPIO 117), the engine's clocks and pins, SPI in FIFO mode at 1 MHz
 *            (syna_spi_hz=N), reset pulse, then the raw bytes the chip sends while it signals on GPIO 158,
 *            as hex. syna_iovdd=1 also asks RPMh for the 1.8 V I/O supply (L4I_E0); without it, whatever the
 *            boot loader left stays as it is. Then TouchComm v1 with the chip: identify, application info, THP
 *            frames off, touch reports on, the touch report config, and syna_listen=N seconds of what it sends.
 *   syna=3   touches: the bring-up without the survey (I/O supply on), then a thread that turns the chip's touch
 *            reports into hakios_touch_post() fingers.
 *
 * Under Android the chip runs in "touch host processing" mode: it sends capacitance frames that the sensor hub
 * turns into touches. With those frames turned off it reports touches itself (2026-10-30). The engine moves data
 * only by GPI DMA, which reaches memory only through an SMMU bank of our own: see gpi_setup and smmu_attach.
 *
 * Addresses: the phone's device tree (spi@1a80000, synaptics_tcm@0, pinctrl@f000000, touch_avdd_vreg,
 * rpmh-regulator-l4i-e0, aop_cmd_db_region, rsc@18900000 drv-2 with qcom,tcs-offset 0xd00), and Linux's
 * drivers/clk/qcom/gcc-kaanapali.c and drivers/pinctrl/qcom/pinctrl-kaanapali.c for SM8850's clock and pin
 * registers. The serial engine, RPMh and pin register layouts are those of bsd/dev/hakios.goodix.c.
 */
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <pexpert/pexpert.h>
#include <sys/board/input.h>
#include "log.h"          /* (iOS 27 track) the loader's log at once: the kernel's ring is overwritten */
#include <sys/systm.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>  /* xnu-12377: the KMA flags and kmem_alloc moved to the internal header */

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern vm_offset_t ml_io_map_wcomb(vm_offset_t phys_addr, vm_size_t size);
extern kern_return_t thread_terminate(thread_t thread);
extern uint64_t kvtophys(vm_offset_t va);
extern void flush_dcache64(addr64_t addr, unsigned count, int phys);

static vm_offset_t tlmm, gcc, se, rsc, cmd_db;
static uint32_t syna_level;

static inline uint32_t
rd(vm_offset_t address)
{
	return *(volatile uint32_t *)address;
}

static inline void
wr(vm_offset_t address, uint32_t value)
{
	*(volatile uint32_t *)address = value;
}

static void
sleep_us(uint32_t us)
{
	delay_for_interval(us, NSEC_PER_USEC);
}

static void
sleep_ms(uint32_t ms)
{
	delay_for_interval(ms, NSEC_PER_MSEC);
}

/* ---- pins (TLMM) ------------------------------------------------------------------------------- */

/*
 * The pins' registers: TLMM_REG, at 0x100000 into the TLMM (0x0f000000), as the firmware's own register map has
 * it (DALSYSDxe: TLMM 0x0f000000 +16 MB, TLMM_XPU at its start, TLMM_REG +0x100000). Taking 0x0f000000 for the
 * first pin's -- the device tree's reg -- put every read in a hole of the TLMM's space, and the bus error reset the
 * phone: what was taken (2026-10-29/30) for pins closed to us by the hypervisor.
 */
#define TLMM_PHYS               0x0f100000UL
#define TLMM_SIZE               0x100000UL
#define GPIO_CFG(n)             (tlmm + 0x1000UL * (n))         /* [1:0] pull, [5:2] function, [8:6] drive, [9] output */
#define GPIO_IO(n)              (tlmm + 0x1000UL * (n) + 4)     /* bit 0 in, bit 1 out */
#define PULL_NONE               0
#define PULL_DOWN               1

#define PIN_MISO                48
#define PIN_MOSI                49
#define PIN_CLK                 50
#define PIN_CS                  51
#define PIN_RESET               66      /* low = in reset */
#define PIN_AVDD                117     /* high = analog supply on (touch_avdd_vreg) */
#define PIN_INT                 158     /* low = the chip has something to say (synaptics,irq-on-state = 0) */
#define PIN_FUNCTION_SPI        1       /* "qup4_se0" */

/*
 * Pins shared with the sensor island (48-51, the SPI bus) carry EGPIO_PRESENT (bit 11): until EGPIO_ENABLE (bit 12)
 * is set they are the island's, whatever their function says -- under Android they stay so ("egpio" in debugfs),
 * the sensor hub running the touch. Linux sets bit 12 for every function but the island's (pinctrl-msm, Kaanapali:
 * egpio_enable 12, egpio_present 11): so here too, the pin is taken for this processor.
 */
#define GPIO_EGPIO_PRESENT      (1u << 11)
#define GPIO_EGPIO_ENABLE       (1u << 12)

static void
gpio_configure(unsigned pin, unsigned function, unsigned pull, unsigned ma, bool output)
{
	uint32_t egpio = (rd(GPIO_CFG(pin)) & GPIO_EGPIO_PRESENT) ? GPIO_EGPIO_ENABLE : 0;

	wr(GPIO_CFG(pin), pull | function << 2 | (ma / 2 - 1) << 6 | (output ? 1u << 9 : 0) | egpio);
}

static void
gpio_set(unsigned pin, bool high)
{
	wr(GPIO_IO(pin), high ? 2 : 0);
}

static bool
gpio_get(unsigned pin)
{
	return rd(GPIO_IO(pin)) & 1;
}

static void
gpio_output(unsigned pin, bool high, unsigned pull, unsigned ma)
{
	gpio_set(pin, high);            /* the level first, so that the pin never drives the wrong one */
	gpio_configure(pin, 0, pull, ma, true);
}

/* ---- the I/O supply (RPMh) ----------------------------------------------------------------------- */

#define CMD_DB_PHYS             0x81c60000UL    /* aop_cmd_db_region */
#define CMD_DB_SIZE             0x20000UL
#define RSC_PHYS                0x18920000UL    /* apps_rsc "drv-2" */
#define RSC_SIZE                0x10000UL
#define TCS(reg)                (rsc + 0xd00 + (reg))           /* qcom,tcs-offset; slot set 0 is an "active" one */
/*
 * The slot set's registers by the RSC's version (its first word, major in bits 16-23): Linux's rpmh-rsc.c
 * rpmh_rsc_reg_offset_ver_2_7 and _3_0 -- version 3 moved all but the interrupt ones and widened a command to 24
 */
static bool rsc_v3;
#define TCS_IRQ_ENABLE          0x00
#define TCS_IRQ_STATUS          0x04
#define TCS_IRQ_CLEAR           0x08
#define TCS_WAIT_FOR_COMPLETION (rsc_v3 ? 0x20 : 0x10)
#define TCS_CONTROL             (rsc_v3 ? 0x24 : 0x14)
#define TCS_CONTROL_ENABLE      (1u << 16)
#define TCS_CONTROL_TRIGGER     (1u << 24)
#define TCS_STATUS              (rsc_v3 ? 0x28 : 0x18)          /* 0 while busy */
#define TCS_CMD_ENABLE          (rsc_v3 ? 0x2c : 0x1c)
#define TCS_CMD_STRIDE          (rsc_v3 ? 24 : 20)
#define TCS_CMD_MSGID(n)        ((rsc_v3 ? 0x34 : 0x30) + TCS_CMD_STRIDE * (n))
#define TCS_CMD_ADDR(n)         ((rsc_v3 ? 0x38 : 0x34) + TCS_CMD_STRIDE * (n))
#define TCS_CMD_DATA(n)         ((rsc_v3 ? 0x3c : 0x38) + TCS_CMD_STRIDE * (n))
#define MSGID_WRITE_4_BYTES     0x10008
#define MSGID_RESPONSE          0x100
#define VRM_VOLTAGE             0
#define VRM_ENABLE              4
#define VRM_MODE                8
#define VRM_MODE_LDO_HPM        7
#define IO_SUPPLY               "L4I_E0"        /* rpmh-regulator-l4i-e0: pmh0110_i_l4, 1.8 V */

struct cmd_db_slave {
	uint16_t id, header_offset, data_offset, count, version, reserved[3];
};
struct cmd_db_header {
	uint32_t version;
	uint8_t magic[4];
	struct cmd_db_slave slave[8];
	uint32_t checksum, reserved;
	uint8_t data[];
};
struct cmd_db_entry {
	char id[8];
	uint32_t priority[2];
	uint32_t address;
	uint16_t length, offset;
};

/* The RPMh address of a resource by its name in the command database the boot loader left; 0 = none. */
static uint32_t
rpmh_address(const char *name)
{
	const struct cmd_db_header *db = (const struct cmd_db_header *)cmd_db;
	char id[8] = { 0 };

	if (db->magic[0] != 0xdb || db->magic[1] != 0x30 || db->magic[2] != 0x03 || db->magic[3] != 0x0c) {
		hakios_say("syna: no command database (magic %02x %02x %02x %02x)\n", db->magic[0], db->magic[1], db->magic[2],
		    db->magic[3]);
		return 0;
	}
	strlcpy(id, name, sizeof(id));
	for (unsigned s = 0; s < 8; s++) {
		const struct cmd_db_slave *slave = &db->slave[s];
		const struct cmd_db_entry *entry = (const struct cmd_db_entry *)(db->data + slave->header_offset);

		if (slave->id == 0 || slave->header_offset >= CMD_DB_SIZE - 0x1000 || slave->count > 512) {
			continue;
		}
		for (unsigned i = 0; i < slave->count; i++) {
			if (memcmp(entry[i].id, id, sizeof(id)) == 0) {
				return entry[i].address;
			}
		}
	}
	return 0;
}

static bool
rpmh_wait(uint32_t reg, uint32_t mask, uint32_t value, const char *what)
{
	for (int i = 0; i < 2000; i++) {
		if ((rd(TCS(reg)) & mask) == value) {
			return true;
		}
		sleep_us(100);
	}
	hakios_say("syna: RPMh: timeout waiting for %s (register %#x = %#x)\n", what, reg, rd(TCS(reg)));
	return false;
}

/* Send up to three register writes to RPMh and wait until they are done (as bsd/dev/hakios.goodix.c). */
static bool
rpmh_write(const uint32_t *address, const uint32_t *data, unsigned count)
{
	uint32_t id = rd(rsc), irq_enable;
	bool done;

	rsc_v3 = (id >> 16 & 0xff) >= 3;
	hakios_say("syna: RPMh: RSC version word %#x (layout %s), slot set 0 status %#x, control %#x\n", id, rsc_v3 ? "3" : "2",
	    rd(TCS(TCS_STATUS)), rd(TCS(TCS_CONTROL)));
	irq_enable = rd(TCS(TCS_IRQ_ENABLE));
	for (int i = 0; rd(TCS(TCS_STATUS)) == 0; i++) {
		if (i > 2000) {
			hakios_say("syna: RPMh: the command slots stay busy\n");
			return false;
		}
		sleep_us(100);
	}
	wr(TCS(TCS_CONTROL), rd(TCS(TCS_CONTROL)) & ~TCS_CONTROL_TRIGGER);
	wr(TCS(TCS_CONTROL), rd(TCS(TCS_CONTROL)) & ~TCS_CONTROL_ENABLE);
	wr(TCS(TCS_IRQ_CLEAR), 1);
	for (unsigned i = 0; i < count; i++) {
		wr(TCS(TCS_CMD_MSGID(i)), MSGID_WRITE_4_BYTES | MSGID_RESPONSE);
		wr(TCS(TCS_CMD_ADDR(i)), address[i]);
		wr(TCS(TCS_CMD_DATA(i)), data[i]);
	}
	wr(TCS(TCS_WAIT_FOR_COMPLETION), (1u << count) - 1);
	wr(TCS(TCS_CMD_ENABLE), (1u << count) - 1);
	wr(TCS(TCS_IRQ_ENABLE), irq_enable | 1);
	wr(TCS(TCS_CONTROL), TCS_CONTROL_ENABLE);
	wr(TCS(TCS_CONTROL), TCS_CONTROL_ENABLE | TCS_CONTROL_TRIGGER);

	done = rpmh_wait(TCS_IRQ_STATUS, 1, 1, "the request");
	wr(TCS(TCS_CONTROL), rd(TCS(TCS_CONTROL)) & ~TCS_CONTROL_TRIGGER);
	wr(TCS(TCS_CONTROL), rd(TCS(TCS_CONTROL)) & ~TCS_CONTROL_ENABLE);
	wr(TCS(TCS_CMD_ENABLE), 0);
	wr(TCS(TCS_WAIT_FOR_COMPLETION), 0);
	wr(TCS(TCS_IRQ_CLEAR), 1);
	wr(TCS(TCS_IRQ_ENABLE), irq_enable);
	return done;
}

static bool
io_supply_on(void)
{
	uint32_t base = rpmh_address(IO_SUPPLY);
	uint32_t address[3] = { base + VRM_VOLTAGE, base + VRM_ENABLE, base + VRM_MODE };
	uint32_t data[3] = { 1800, 1, VRM_MODE_LDO_HPM };

	if (base == 0 || (base >> 16 & 0xf) != 4) {
		hakios_say("syna: RPMh: no regulator \"%s\" (address %#x)\n", IO_SUPPLY, base);
		return false;
	}
	if (!rpmh_write(address, data, 3)) {
		return false;
	}
	hakios_say("syna: I/O supply %s on (1.8 V)\n", IO_SUPPLY);
	return true;
}

/* ---- clocks (GCC): QUPv3 wrapper 4, serial engine 0 --------------------------------------------- */

#define GCC_PHYS                0x00100000UL
#define GCC_SIZE                0x000b0000UL
#define GCC_VOTE                (gcc + 0x52018)         /* the application processor's votes for wrapper 4 */
#define VOTE_M_AHB              (1u << 22)
#define VOTE_S_AHB              (1u << 23)
#define VOTE_CORE               (1u << 24)
#define VOTE_CORE_2X            (1u << 25)
#define VOTE_SE0                (1u << 26)
#define GCC_M_AHB_CBCR          (gcc + 0x23548)         /* bit 31: the clock is off */
#define GCC_S_AHB_CBCR          (gcc + 0x2354c)
#define GCC_CORE_CBCR           (gcc + 0x23550)
#define GCC_CORE_2X_CBCR        (gcc + 0x23564)
#define GCC_SE0_CBCR            (gcc + 0xa9004)
#define GCC_SE0_CMD             (gcc + 0xa9014)         /* bit 0: take the new configuration */
#define GCC_SE0_CFG             (gcc + 0xa9018)         /* [4:0] 2*divider-1, [10:8] source, [13:12] mode */
#define GCC_SE0_DFSR            (gcc + 0xa9028)         /* bit 0: the engine chooses among preset rates itself */
#define GCC_SE0_PERF_CFG(l)     (gcc + 0xa9030 + 4 * (l))
#define GCC_SE0_PERF_M(l)       (gcc + 0xa9070 + 4 * (l))
#define GCC_SE0_PERF_N(l)       (gcc + 0xa90b0 + 4 * (l))
#define CLOCK_OFF               (1u << 31)
#define XO_HZ                   19200000

static uint32_t se_source_hz, se_clock_select;

static uint32_t
rcg_rate(uint32_t cfg, uint32_t m, uint32_t not_n_minus_m)
{
	/* gcc_parent_map_0: 0 the crystal, 1 GPLL0 (600 MHz), 6 GPLL0 even (300 MHz) */
	static const uint32_t parent[8] = { XO_HZ, 600000000, 0, 0, 0, 0, 300000000, 0 };
	uint64_t hz = parent[cfg >> 8 & 7];
	uint32_t divider = cfg & 0x1f, mode = cfg >> 12 & 3;

	if (divider) {
		hz = hz * 2 / (divider + 1);
	}
	if (mode) {
		uint32_t n = (~not_n_minus_m & 0xffff) + (m & 0xffff);

		if (n) {
			hz = hz * (m & 0xffff) / n;
		}
	}
	return (uint32_t)hz;
}

static bool
engine_clocks_running(void)
{
	return !((rd(GCC_M_AHB_CBCR) | rd(GCC_S_AHB_CBCR) | rd(GCC_SE0_CBCR)) & CLOCK_OFF);
}

static bool
clocks_on(void)
{
	wr(GCC_VOTE, rd(GCC_VOTE) | VOTE_CORE_2X | VOTE_CORE | VOTE_M_AHB | VOTE_S_AHB);
	if (rd(GCC_SE0_DFSR) & 1) {
		/* preset rates: the lowest that is at least 4 MHz */
		for (uint32_t level = 0; level < 8; level++) {
			uint32_t hz = rcg_rate(rd(GCC_SE0_PERF_CFG(level)), rd(GCC_SE0_PERF_M(level)), rd(GCC_SE0_PERF_N(level)));

			if (hz >= 4000000 && (se_source_hz == 0 || hz < se_source_hz)) {
				se_source_hz = hz;
				se_clock_select = level;
			}
		}
		if (se_source_hz == 0) {
			hakios_say("syna: no usable preset clock rate\n");
			return false;
		}
	} else {
		/* the crystal, undivided: nothing else has to be running */
		wr(GCC_SE0_CFG, (rd(GCC_SE0_CFG) & ~0x371fu) | 1);
		wr(GCC_SE0_CMD, rd(GCC_SE0_CMD) | 1);
		for (int i = 0; i < 500 && (rd(GCC_SE0_CMD) & 1); i++) {
			sleep_us(10);
		}
		if (rd(GCC_SE0_CMD) & 1) {
			hakios_say("syna: the serial engine's clock does not take its configuration (%#x)\n", rd(GCC_SE0_CMD));
			return false;
		}
		se_source_hz = XO_HZ;
		se_clock_select = 0;
	}
	wr(GCC_VOTE, rd(GCC_VOTE) | VOTE_SE0);
	for (int i = 0; i < 1000; i++) {
		if (engine_clocks_running()) {
			return true;
		}
		sleep_us(10);
	}
	hakios_say("syna: clocks stay off: %#x %#x %#x\n", rd(GCC_M_AHB_CBCR), rd(GCC_S_AHB_CBCR), rd(GCC_SE0_CBCR));
	return false;
}

/* ---- SPI through the serial engine (GENI), as bsd/dev/hakios.goodix.c ----------------------------- */

#define SE_PHYS                 0x01a80000UL
#define SE_SIZE                 0x4000UL
#define GENI_FORCE_DEFAULT      (se + 0x020)
#define GENI_OUTPUT_CTRL        (se + 0x024)
#define GENI_CGC_CTRL           (se + 0x028)
#define GENI_STATUS             (se + 0x040)
#define GENI_SER_M_CLK_CFG      (se + 0x048)
#define GENI_IF_DISABLE_RO      (se + 0x064)
#define GENI_FW_REVISION_RO     (se + 0x068)
#define GENI_CLK_SEL            (se + 0x07c)
#define SPI_CPHA                (se + 0x224)
#define SPI_LOOPBACK            (se + 0x22c)
#define SPI_CPOL                (se + 0x230)
#define SPI_DEMUX_OUTPUT_INV    (se + 0x24c)
#define SPI_DEMUX_SEL           (se + 0x250)
#define GENI_BYTE_GRAN          (se + 0x254)
#define GENI_DMA_MODE_EN        (se + 0x258)
#define SPI_TRANS_CFG           (se + 0x25c)
#define GENI_TX_PACKING_CFG0    (se + 0x260)
#define GENI_TX_PACKING_CFG1    (se + 0x264)
#define SPI_WORD_LEN            (se + 0x268)
#define SPI_TX_TRANS_LEN        (se + 0x26c)
#define SPI_RX_TRANS_LEN        (se + 0x270)
#define SPI_DELAY_COUNTERS      (se + 0x278)
#define GENI_RX_PACKING_CFG0    (se + 0x284)
#define GENI_RX_PACKING_CFG1    (se + 0x288)
#define GENI_M_CMD0             (se + 0x600)
#define GENI_M_CMD_CTRL         (se + 0x604)
#define GENI_M_IRQ_STATUS       (se + 0x610)
#define GENI_M_IRQ_EN           (se + 0x614)
#define GENI_M_IRQ_CLEAR        (se + 0x618)
#define GENI_S_IRQ_CLEAR        (se + 0x648)
#define GENI_TX_FIFO            (se + 0x700)
#define GENI_RX_FIFO            (se + 0x780)
#define GENI_TX_FIFO_STATUS     (se + 0x800)
#define GENI_RX_FIFO_STATUS     (se + 0x804)
#define GENI_TX_WATERMARK       (se + 0x80c)
#define GENI_RX_WATERMARK       (se + 0x810)
#define GENI_RX_RFR_WATERMARK   (se + 0x814)
#define SE_DMA_TX_IRQ_CLR       (se + 0xc44)
#define SE_DMA_RX_IRQ_CLR       (se + 0xd44)
#define SE_GSI_EVENT_EN         (se + 0xe18)
#define SE_IRQ_EN               (se + 0xe1c)
#define SE_HW_PARAM_0           (se + 0xe24)
#define SE_DMA_GENERAL_CFG      (se + 0xe30)

#define M_CMD_DONE              (1u << 0)
#define M_CMD_CANCEL            (1u << 4)
#define M_CMD_ABORT             (1u << 5)
#define M_ERRORS                ((1u << 1) | (1u << 2) | (1u << 3) | (1u << 24) | (1u << 25) | (1u << 28) | (1u << 29))
#define SPI_FULL_DUPLEX         (3u << 27)

static uint32_t fifo_depth;
static bool fifo_disabled;      /* the engine only does GPI DMA (GENI_IF_DISABLE_RO.FIFO_IF_DISABLE) */

/* NULL = ready; otherwise why the engine cannot be used */
static const char *
geni_spi_init(uint32_t hz)
{
	uint32_t divider;

	if ((rd(GENI_FW_REVISION_RO) >> 8 & 0xff) != 1) {
		return "the serial engine has no SPI firmware";
	}
	/*
	 * Set on popsicle: the sensor island's engine is meant for GPI DMA. Linux's spi-geni-qcom falls back to FIFO
	 * mode when it has no DMA channel; here that was tried (2026-10-30) and the engine took the bytes and never
	 * ran the transfer. So the transfers go through GPI DMA (below) -- or, with boot-arg syna_fifo=1, through the
	 * FIFO anyway, for another look.
	 */
	fifo_disabled = (rd(GENI_IF_DISABLE_RO) & 1) != 0;
	if (fifo_disabled) {
		uint32_t fifo = 0;

		PE_parse_boot_argn("syna_fifo", &fifo, sizeof(fifo));
		if (fifo) {
			hakios_say("syna: the serial engine's FIFO interface is marked disabled; FIFO mode all the same (syna_fifo=1)\n");
			fifo_disabled = false;
		}
	}
	fifo_depth = rd(SE_HW_PARAM_0) >> 16 & 0x3f;
	if (fifo_depth < 4) {
		return "the serial engine reports no FIFO";
	}
	wr(SE_GSI_EVENT_EN, 0);
	wr(GENI_M_IRQ_CLEAR, 0xffffffff);
	wr(GENI_S_IRQ_CLEAR, 0xffffffff);
	wr(SE_DMA_TX_IRQ_CLR, 0xffffffff);
	wr(SE_DMA_RX_IRQ_CLR, 0xffffffff);
	wr(GENI_CGC_CTRL, rd(GENI_CGC_CTRL) | 0x7f);
	wr(SE_DMA_GENERAL_CFG, rd(SE_DMA_GENERAL_CFG) | 0xf);
	wr(GENI_OUTPUT_CTRL, 0x7f);
	wr(GENI_FORCE_DEFAULT, 1);
	wr(GENI_DMA_MODE_EN, rd(GENI_DMA_MODE_EN) & ~1u);
	wr(GENI_RX_WATERMARK, fifo_depth - 3);
	wr(GENI_RX_RFR_WATERMARK, fifo_depth - 2);
	wr(GENI_TX_WATERMARK, 0);
	wr(SE_IRQ_EN, rd(SE_IRQ_EN) | 0xf);
	wr(GENI_M_IRQ_EN, rd(GENI_M_IRQ_EN) | 0x7fc0007f);

	/* mode 0 (synaptics,spi-mode = 0), chip select 0, 8 bits, most significant first, four bytes a word */
	wr(SPI_LOOPBACK, 0);
	wr(SPI_DEMUX_SEL, 0);
	wr(SPI_CPHA, 0);
	wr(SPI_CPOL, 0);
	wr(SPI_DEMUX_OUTPUT_INV, 0);
	wr(SPI_TRANS_CFG, rd(SPI_TRANS_CFG) & ~2u);
	wr(SPI_DELAY_COUNTERS, 0);
	wr(GENI_TX_PACKING_CFG0, 0x0007f8fe);
	wr(GENI_TX_PACKING_CFG1, 0x000ffefe);
	wr(GENI_RX_PACKING_CFG0, 0x0007f8fe);
	wr(GENI_RX_PACKING_CFG1, 0x000ffefe);
	wr(GENI_BYTE_GRAN, 0);
	wr(SPI_WORD_LEN, 8 - 4);

	divider = (se_source_hz + hz - 1) / hz;
	wr(GENI_CLK_SEL, se_clock_select & 7);
	wr(GENI_SER_M_CLK_CFG, (divider ? divider : 1) << 4 | 1);
	return NULL;
}

static void
geni_drain(uint8_t *rx, uint32_t length, uint32_t *received)
{
	uint32_t status = rd(GENI_RX_FIFO_STATUS), words = status & 0x01ffffff, bytes = words * 4;

	if (status & 0x80000000u) {
		uint32_t valid = status >> 28 & 7;

		if (valid && valid < 4) {
			bytes -= 4 - valid;
		}
	}
	for (uint32_t i = 0; i < words; i++) {
		uint32_t word = rd(GENI_RX_FIFO);

		for (int j = 0; j < 4 && bytes; j++, bytes--) {
			if (*received < length) {
				if (rx) {
					rx[*received] = (uint8_t)(word >> (8 * j));
				}
				(*received)++;
			}
		}
	}
}

static void
geni_recover(void)
{
	wr(GENI_M_CMD_CTRL, 1u << 2);
	for (int i = 0; i < 2000 && !(rd(GENI_M_IRQ_STATUS) & M_CMD_CANCEL); i++) {
		sleep_us(100);
	}
	if (!(rd(GENI_M_IRQ_STATUS) & M_CMD_CANCEL)) {
		wr(GENI_M_CMD_CTRL, 1u << 1);
		for (int i = 0; i < 2000 && !(rd(GENI_M_IRQ_STATUS) & M_CMD_ABORT); i++) {
			sleep_us(100);
		}
	}
	for (int i = 0; i < 64 && (rd(GENI_RX_FIFO_STATUS) & 0x01ffffff); i++) {
		(void)rd(GENI_RX_FIFO);
	}
	wr(GENI_M_IRQ_CLEAR, 0xffffffff);
}

/* One transfer with the chip selected throughout: `length` bytes out (0xff without tx: idle) and as many in. */
static bool
geni_transfer(const uint8_t *tx, uint8_t *rx, uint32_t length)
{
	uint32_t sent = 0, received = 0, status = 0;
	uint64_t deadline;

	for (int i = 0; rd(GENI_STATUS) & 1; i++) {
		if (i > 2000) {
			geni_recover();
			break;
		}
		sleep_us(100);
	}
	wr(GENI_M_IRQ_CLEAR, 0xffffffff);
	wr(SPI_TX_TRANS_LEN, length);
	wr(SPI_RX_TRANS_LEN, length);
	wr(GENI_M_CMD0, SPI_FULL_DUPLEX);
	clock_interval_to_deadline(200, NSEC_PER_MSEC, &deadline);
	while (mach_absolute_time() < deadline) {
		while (sent < length && (rd(GENI_TX_FIFO_STATUS) & 0x0fffffff) + 1 < fifo_depth) {
			uint32_t word = 0;

			for (int j = 0; j < 4 && sent < length; j++, sent++) {
				word |= (uint32_t)(tx ? tx[sent] : 0xff) << (8 * j);
			}
			wr(GENI_TX_FIFO, word);
		}
		status = rd(GENI_M_IRQ_STATUS);
		geni_drain(rx, length, &received);
		if (status & M_ERRORS) {
			break;
		}
		if (status & M_CMD_DONE) {
			geni_drain(rx, length, &received);
			wr(GENI_M_IRQ_CLEAR, status);
			if (received == length) {
				return true;
			}
			break;
		}
	}
	hakios_say("syna: SPI transfer of %u bytes failed: status %#x, sent %u, received %u\n", length, status, sent, received);
	geni_recover();
	return false;
}

/* ---- GPI DMA: the engine's only way to move data here ---------------------------------------------- */

/*
 * The sensor island QUP's GSI (qcom,gpi-dma@1a00000: 12 GPIIs, gpi-ee-offset 0x10000), driven as Linux's
 * drivers/dma/qcom/gpi.c does it, polled instead of interrupted. One GPII (boot-arg syna_gpii, default 0: the
 * device tree's static-gpii-mask, the one the engine's dmas name with flag 2), its two channels (0 to the engine,
 * 1 from it) and its event ring. Rings and buffers share one page, used through a non-cached mapping; the GSI is
 * given its physical address, as if the SMMU in front of it (iommus) let it through -- which is what the first
 * transfer finds out. Register offsets are Linux's less the EE offset, as gpi.c's ee_base.
 */
#define GPI_PHYS                0x01a00000UL
#define GPI_SIZE                0x60000UL
#define GPI_REG(off)            (gpi + (off) - 0x10000UL)
#define GPI_CH_CNTXT(n, k)      GPI_REG(0x20000 + 0x4000 * (n) + 0x80 * (k))
#define GPI_CH_QOS(n, k)        GPI_REG(0x2005c + 0x4000 * (n) + 0x80 * (k))
#define GPI_CH_SCRATCH(n, k, i) GPI_REG(0x20060 + 0x4000 * (n) + 0x80 * (k) + 4 * (i))
#define GPI_EV_CNTXT(n)         GPI_REG(0x21000 + 0x4000 * (n))
#define GPI_CH_DB(n, k)         GPI_REG(0x22000 + 0x4000 * (n) + 0x8 * (k))
#define GPI_EV_DB(n)            GPI_REG(0x22100 + 0x4000 * (n))
#define GPI_CH_CMD(n)           GPI_REG(0x23008 + 0x4000 * (n))
#define GPI_EV_CMD(n)           GPI_REG(0x23010 + 0x4000 * (n))
#define GPI_TYPE_IRQ_MSK(n)     GPI_REG(0x23088 + 0x4000 * (n))
#define GPI_GLOB_IRQ_STTS(n)    GPI_REG(0x23100 + 0x4000 * (n))
#define GPI_GPII_IRQ_STTS(n)    GPI_REG(0x23118 + 0x4000 * (n))
#define GPI_INTSET(n)           GPI_REG(0x23180 + 0x4000 * (n))
#define GPI_ERROR_LOG(n)        GPI_REG(0x23200 + 0x4000 * (n))
/* a context's words */
#define CNTXT_CONFIG            0x00
#define CNTXT_LENGTH            0x04
#define CNTXT_BASE_LSB          0x08
#define CNTXT_BASE_MSB          0x0c
#define CNTXT_RP_LSB            0x10
#define CNTXT_INT_MOD           0x20
#define CNTXT_MSI_LSB           0x28
#define CNTXT_MSI_MSB           0x2c
#define CNTXT_RP_UPDATE_LSB     0x30
#define CNTXT_RP_UPDATE_MSB     0x34
#define CNTXT_STATE(v)          ((v) >> 20 & 0xf)
/* commands: opcode << 24 | channel */
#define GPI_CMD_ALLOCATE        0
#define GPI_CMD_START           1
#define GPI_CMD_STOP            2
#define GPI_CMD_RESET           9
#define GPI_CMD_DE_ALLOC        10
#define CH_ALLOCATED            1
#define CH_STARTED              2
#define CH_STOPPED              3
/* the page: event ring, the two channels' rings, the buffers */
#define GPI_EV_RING             0x0000
#define GPI_EV_LEN              0x0800          /* 128 events of 16 bytes (Linux: 64 << ev-factor 1) */
#define GPI_TX_RING             0x0800
#define GPI_RX_RING             0x0c00
#define GPI_RING_LEN            0x0400          /* 64 TREs of 16 bytes */
#define GPI_TX_BUF              0x1000
#define GPI_RX_BUF              0x2000
#define GPI_BUF_MAX             0x1000
/* TREs */
#define TRE_DMA                 0x10
#define TRE_GO                  0x20
#define TRE_CONFIG0             0x22
#define TRE_CHAIN               (1u << 0)
#define TRE_IEOB                (1u << 8)
#define TRE_IEOT                (1u << 9)
#define TRE_LINK                (1u << 11)
#define SPI_GO_DUPLEX           3
#define EV_XFER_COMPLETE        0x22

static vm_offset_t gpi;
static uint32_t gpii;
static volatile uint8_t *gpi_mem;
static uint64_t gpi_phys;
static uint64_t gpi_dma;        /* the page as the GSI addresses it: an IOVA once the SMMU gives it one */
static uint32_t ev_rp, ev_wp, tx_wp, rx_wp;     /* offsets within their rings */
static uint32_t stage = 99;     /* boot-arg syna_gpi_stage=N: stop after step N, to find which one a phone does not survive */

static void
gpi_tre(uint32_t ring, uint32_t *wp, uint32_t d0, uint32_t d1, uint32_t d2, uint32_t d3)
{
	volatile uint32_t *tre = (volatile uint32_t *)(gpi_mem + ring + *wp);

	tre[0] = d0;
	tre[1] = d1;
	tre[2] = d2;
	tre[3] = d3;
	*wp = (*wp + 16) % GPI_RING_LEN;
}

static void
gpi_report(const char *what)
{
	hakios_say("syna: GPI: %s: gpii %u, event ring state %u, channels %u %u, error log %#x, irq %#x %#x\n", what, gpii,
	    CNTXT_STATE(rd(GPI_EV_CNTXT(gpii))), CNTXT_STATE(rd(GPI_CH_CNTXT(gpii, 0))), CNTXT_STATE(rd(GPI_CH_CNTXT(gpii, 1))),
	    rd(GPI_ERROR_LOG(gpii)), rd(GPI_GLOB_IRQ_STTS(gpii)), rd(GPI_GPII_IRQ_STTS(gpii)));
}

/* a command, and its state come about (Linux waits CMD_TIMEOUT_MS 250 for its interrupt) */
static bool
gpi_command(vm_offset_t cmd, uint32_t opcode, uint32_t chid, vm_offset_t context, uint32_t state, const char *what)
{
	wr(cmd, opcode << 24 | chid);
	for (int i = 0; i < 2500; i++) {
		if (CNTXT_STATE(rd(context)) == state) {
			return true;
		}
		sleep_us(100);
	}
	gpi_report(what);
	return false;
}

/*
 * The apps SMMU (apps-smmu@15000000, qcom,qsmmu-v500) the GSI reaches memory through, as stream 0x536: its stream
 * match registers and what each sends its streams to, read only. A send ring of one config TRE hangs the phone at
 * its doorbell (2026-10-30), so the GSI's first read of memory does not get through as things stand.
 */
#define SMMU_PHYS               0x15000000UL
#define SMMU_STREAM             0x536

static void
smmu_survey(void)
{
	vm_offset_t smmu = ml_io_map(SMMU_PHYS, 0x2000);
	uint32_t cr0 = rd(smmu), idr0 = rd(smmu + 0x20), idr1 = rd(smmu + 0x24), groups = idr0 & 0xff, shown = 0;

	hakios_say("syna: SMMU: sCR0 %#x (client bypass %s, unmatched streams %s), sIDR0 %#x (%u match groups), sIDR1 %#x (%u context banks)\n",
	    cr0, (cr0 >> 1 & 1) ? "off" : "on", (cr0 >> 10 & 1) ? "fault" : "bypass", idr0, groups, idr1, idr1 & 0xff);
	for (uint32_t n = 0; n < groups; n++) {
		uint32_t smr = rd(smmu + 0x800 + 4 * n), s2cr = rd(smmu + 0xc00 + 4 * n);
		uint32_t id = smr & 0xffff, mask = smr >> 16 & 0x7fff;
		bool ours = ((id ^ SMMU_STREAM) & ~mask & 0x7fff) == 0;

		if (smr == 0 && s2cr == 0) {
			continue;
		}
		if (ours || shown < 8) {
			hakios_say("syna: SMMU: group %u: SMR %#x (id %#x mask %#x%s), S2CR %#x (type %u, bank %u)%s\n", n, smr, id, mask,
			    (smr >> 31) ? " valid" : "", s2cr, s2cr >> 16 & 3, s2cr & 0xff, ours ? "  <-- 0x536" : "");
			shown++;
		}
	}
}

/*
 * Stream 0x536 given a context bank of its own, as arm-smmu attaches a device: unmatched streams fault here
 * (sCR0.USFCFG), which is the GSI's first ring read hanging the phone, and a bypass S2CR is not taken (it reads back
 * fault, 2026-10-30: the hypervisor's SMMU). So a stage-1 bank (stage 2 bypassed, the hypervisor's own below it)
 * whose tables map IOVA 0x100000 on (the device tree's qup4_gpi_iommu_region) to the ring page and nothing else:
 * 4 KB granule, 32-bit input, tables walked uncached, the page normal uncached (as the CPU's alias of it). Faults
 * terminate rather than stall, so a bad walk is told in the bank's FSR/FAR, not a hung bus. The highest free match
 * group and the last bank are taken; the bootloader's (the display's among them) are not touched.
 */
#define SMMU_IOVA               0x100000UL
#define SMMU_PAGES              128             /* sIDR1.NUMPAGENDXB 6: the banks start 128 4 KB pages in */
#define CB_SCTLR                0x000
#define CB_TCR2                 0x010
#define CB_TTBR0                0x020
#define CB_TCR                  0x030
#define CB_MAIR0                0x038
#define CB_FSR                  0x058
#define CB_FAR                  0x060
#define CB_FSYNR0               0x068
#define CB_TLBIALL              0x618
#define CB_TLBSYNC              0x7f0
#define CB_TLBSTATUS            0x7f4

static vm_offset_t smmu_cb;
static volatile uint64_t *smmu_table;   /* the bank's tables (level 1, 2, 3), once smmu_attach() has set it up */
static uint32_t smmu_bank;

/*
 * The bank shared (hakios.adsp.c's speakers, spk=1): the system has one bank this driver has proven (the last), and
 * a second user taking it over again left the touch screen dead (2026-10-31). The sharer's 2 MB at iova -- another
 * slot of the same level-2 table, in the same gigabyte -- get its own level-3 table (l3, physical, its entries written
 * by the sharer); the sharer then sends its streams to *bank. False while the bank is not set up, or for an iova
 * this driver's own 2 MB has. l3 0 takes the slot back.
 */
bool
hakios_touch_smmu_share(uint64_t iova, uint64_t l3, uint32_t *bank)
{
	if (smmu_table == NULL || (iova >> 30) != (SMMU_IOVA >> 30) || ((iova >> 21) & 0x1ff) == ((SMMU_IOVA >> 21) & 0x1ff)) {
		return false;
	}
	smmu_table[0x200 + ((iova >> 21) & 0x1ff)] = l3 != 0 ? l3 | 3 : 0;
	__asm__ volatile ("dsb sy" ::: "memory");
	wr(smmu_cb + CB_TLBIALL, 0);
	wr(smmu_cb + CB_TLBSYNC, 0);
	for (int i = 0; i < 1000 && (rd(smmu_cb + CB_TLBSTATUS) & 1); i++) {
		sleep_us(10);
	}
	*bank = smmu_bank;
	hakios_say("syna: SMMU: bank %u %s 2 MB at IOVA %#llx (level 3 at %#llx)\n", smmu_bank, l3 != 0 ? "shared:" : "no longer shares",
	    iova, l3);
	return true;
}

static void
smmu_fault_report(const char *when)
{
	if (smmu_cb) {
		hakios_say("syna: SMMU: bank, %s: SCTLR %#x, FSR %#x, FAR %#x%08x, FSYNR0 %#x\n", when, rd(smmu_cb + CB_SCTLR),
		    rd(smmu_cb + CB_FSR), rd(smmu_cb + CB_FAR + 4), rd(smmu_cb + CB_FAR), rd(smmu_cb + CB_FSYNR0));
	}
}

/*
 * The streams the bank serves: the GSI's own (its rings and events) and the QUP's (qupv3_4_geni_se's iommus: the
 * data the transfers move -- a send ring with a DMA TRE hangs the phone with only 0x536 given the bank, 2026-10-30).
 */
static const uint32_t smmu_streams[] = { SMMU_STREAM, 0x523 };

/* the match group a stream has (an earlier run's) or can have (the highest free one); groups if none */
static uint32_t
smmu_group(vm_offset_t smmu, uint32_t groups, uint32_t stream, uint32_t taken)
{
	for (uint32_t n = 0; n < groups; n++) {
		uint32_t smr = rd(smmu + 0x800 + 4 * n);

		if ((smr >> 31) && ((smr ^ stream) & ~(smr >> 16) & 0x7fff) == 0) {
			return n;
		}
	}
	for (uint32_t n = groups; n-- > 6;) {
		if (n != taken && rd(smmu + 0x800 + 4 * n) == 0 && (rd(smmu + 0xc00 + 4 * n) >> 16 & 3) == 2) {
			return n;
		}
	}
	return groups;
}

/* the IOVA the GSI sees pa..pa+size at; 0 if the streams could not be given a bank */
static uint64_t
smmu_attach(uint64_t pa, uint32_t size)
{
	vm_offset_t smmu = ml_io_map(SMMU_PHYS, 0x2000), page = 0;
	uint32_t groups = rd(smmu + 0x20) & 0xff, banks = rd(smmu + 0x24) & 0xff, bank = banks - 1, group[2];
	volatile uint64_t *table;
	uint64_t tables;

	group[0] = smmu_group(smmu, groups, smmu_streams[0], groups);
	group[1] = smmu_group(smmu, groups, smmu_streams[1], group[0]);
	if (group[0] == groups || group[1] == groups) {
		hakios_say("syna: SMMU: no free match group\n");
		return 0;
	}
	for (uint32_t n = 0; n < groups; n++) {
		uint32_t smr = rd(smmu + 0x800 + 4 * n), s2cr = rd(smmu + 0xc00 + 4 * n);

		if (n != group[0] && n != group[1] && (smr >> 31) && (s2cr >> 16 & 3) == 0 && (s2cr & 0xff) == bank) {
			hakios_say("syna: SMMU: bank %u is group %u's\n", bank, n);
			return 0;
		}
	}
	hakios_say("syna: SMMU: groups %u %u, bank %u: CBAR %#x, CBA2R %#x before\n", group[0], group[1], bank,
	    rd(smmu + 0x1000 + 4 * bank), rd(smmu + 0x1800 + 4 * bank));

	/* the tables: level 1 at 0, level 2 at 0x1000, level 3 at 0x2000 */
	if (kmem_alloc(kernel_map, &page, PAGE_SIZE, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		return 0;
	}
	flush_dcache64((addr64_t)page, PAGE_SIZE, FALSE);
	tables = kvtophys(page);
	table = (volatile uint64_t *)ml_io_map_wcomb((vm_offset_t)tables, 0x3000);
	table[(SMMU_IOVA >> 30) & 3] = (tables + 0x1000) | 3;
	table[0x200 + ((SMMU_IOVA >> 21) & 0x1ff)] = (tables + 0x2000) | 3;
	for (uint32_t off = 0; off < size; off += 0x1000) {
		/* page, AttrIndx 0, AP 01 (read/write), inner shareable, access flag */
		table[0x400 + (((SMMU_IOVA + off) >> 12) & 0x1ff)] = (pa + off) | 3 | 1u << 6 | 3u << 8 | 1u << 10;
	}
	__asm__ volatile ("dsb sy" ::: "memory");

	/* the bank: stage 1 with stage 2 bypassed, VMID bank + 1; AArch64 */
	wr(smmu + 0x1000 + 4 * bank, 1u << 16 | 3u << 8 | 0xfu << 12 | (bank + 1));
	wr(smmu + 0x1800 + 4 * bank, 1);
	smmu_cb = ml_io_map(SMMU_PHYS + (SMMU_PAGES + bank) * 0x1000UL, 0x1000);
	wr(smmu_cb + CB_SCTLR, 0);
	wr(smmu_cb + CB_TCR2, 7u << 15 | 2);            /* sign extension upstream, 40-bit output */
	wr(smmu_cb + CB_TTBR0, (uint32_t)tables);
	wr(smmu_cb + CB_TTBR0 + 4, (uint32_t)(tables >> 32));
	wr(smmu_cb + CB_TCR, 32 | 1u << 23);            /* T0SZ 32, walks non-cacheable non-shared, 4 KB, no TTBR1 */
	wr(smmu_cb + CB_MAIR0, 0x44);                   /* attribute 0: normal, uncached */
	wr(smmu_cb + CB_FSR, 0xffffffff);
	wr(smmu_cb + CB_TLBIALL, 0);
	wr(smmu_cb + CB_TLBSYNC, 0);
	for (int i = 0; i < 1000 && (rd(smmu_cb + CB_TLBSTATUS) & 1); i++) {
		sleep_us(10);
	}
	wr(smmu_cb + CB_SCTLR, 1u << 0 | 1u << 1 | 1u << 2 | 1u << 5 | 1u << 6);     /* on, TEX remap, AF, faults reported */
	__asm__ volatile ("dsb sy" ::: "memory");

	/* the streams to the bank */
	hakios_say("syna: SMMU: bank %u: CBAR %#x, CBA2R %#x, TTBR0 %#x%08x, TCR %#x, tables at pa %#llx\n", bank,
	    rd(smmu + 0x1000 + 4 * bank), rd(smmu + 0x1800 + 4 * bank), rd(smmu_cb + CB_TTBR0 + 4), rd(smmu_cb + CB_TTBR0),
	    rd(smmu_cb + CB_TCR), tables);
	for (uint32_t i = 0; i < 2; i++) {
		wr(smmu + 0xc00 + 4 * group[i], bank);
		wr(smmu + 0x800 + 4 * group[i], 1u << 31 | smmu_streams[i]);
		__asm__ volatile ("dsb sy" ::: "memory");
		hakios_say("syna: SMMU: stream %#x in group %u: SMR %#x, S2CR %#x\n", smmu_streams[i], group[i],
		    rd(smmu + 0x800 + 4 * group[i]), rd(smmu + 0xc00 + 4 * group[i]));
		if ((rd(smmu + 0xc00 + 4 * group[i]) >> 16 & 3) != 0 || (rd(smmu + 0xc00 + 4 * group[i]) & 0xff) != bank) {
			hakios_say("syna: SMMU: the S2CR was not taken\n");
			return 0;
		}
	}
	smmu_fault_report("set up");
	smmu_bank = bank;
	smmu_table = table;
	return SMMU_IOVA;
}

/* NULL = the channels run; otherwise why not */
static const char *
gpi_setup(void)
{
	vm_offset_t page = 0;
	uint32_t survey = 2;    /* syna_smmu: bit 0 the SMMU's registers shown, 2 and up the GSI given a bank (needed) */
	uint32_t pause = 0;     /* the announced steps waited after (a phone that hangs shows which), when staging */

	if (PE_parse_boot_argn("syna_gpi_stage", &stage, sizeof(stage))) {
		pause = 1000;
	}
	PE_parse_boot_argn("syna_smmu", &survey, sizeof(survey));
	if (survey & 1) {
		hakios_say("syna: SMMU: next: its registers, read\n");
		sleep_ms(pause);
		smmu_survey();
	}
	gpi = ml_io_map(GPI_PHYS, GPI_SIZE);
	PE_parse_boot_argn("syna_gpii", &gpii, sizeof(gpii));
	if (gpii >= 12) {
		return "no such GPII";
	}
	if (gpi_mem == NULL) {
		if (kmem_alloc(kernel_map, &page, PAGE_SIZE, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
			return "no page for the rings";
		}
		flush_dcache64((addr64_t)page, PAGE_SIZE, FALSE);       /* its zeros in memory: from now on only the alias */
		gpi_phys = kvtophys(page);
		gpi_mem = (volatile uint8_t *)ml_io_map_wcomb((vm_offset_t)gpi_phys, PAGE_SIZE);
		gpi_dma = gpi_phys;
		if (survey >= 2) {
			hakios_say("syna: SMMU: next: stream %#x given a bank\n", SMMU_STREAM);
			sleep_ms(pause);
			gpi_dma = smmu_attach(gpi_phys, PAGE_SIZE);
			if (gpi_dma == 0) {
				return "the SMMU does not take the GSI's stream";
			}
		}
	}
	/*
	 * The first look at the GSI, announced and waited for: the first try (2026-10-30) hung the phone somewhere in
	 * here with nothing printed. One register first, the event ring context of GPII 0, then the rest.
	 */
	hakios_say("syna: GPI: stage 1: the ring page at pa %#llx\n", gpi_phys);
	if (stage <= 1) {
		return "stopped after stage 1 (syna_gpi_stage)";
	}
	hakios_say("syna: GPI: next: the first GSI register (%#lx)\n", (unsigned long)(GPI_PHYS + 0x21000 - 0x10000 + 0x4000 * gpii));
	sleep_ms(pause);
	hakios_say("syna: GPI: stage 2: event ring context word 0: %#x\n", rd(GPI_EV_CNTXT(gpii)));
	if (stage <= 2) {
		return "stopped after stage 2 (syna_gpi_stage)";
	}
	gpi_report("stage 3, as found");
	if (stage <= 3) {
		return "stopped after stage 3 (syna_gpi_stage)";
	}

	/* whatever an earlier run left: channels stopped, reset, freed; then the event ring */
	for (uint32_t k = 0; k < 2; k++) {
		uint32_t state = CNTXT_STATE(rd(GPI_CH_CNTXT(gpii, k)));

		if (state == CH_STARTED) {
			gpi_command(GPI_CH_CMD(gpii), GPI_CMD_STOP, k, GPI_CH_CNTXT(gpii, k), CH_STOPPED, "stop");
		}
		if (state != 0) {
			gpi_command(GPI_CH_CMD(gpii), GPI_CMD_RESET, k, GPI_CH_CNTXT(gpii, k), CH_ALLOCATED, "reset");
			gpi_command(GPI_CH_CMD(gpii), GPI_CMD_DE_ALLOC, k, GPI_CH_CNTXT(gpii, k), 0, "de-alloc");
		}
	}
	if (CNTXT_STATE(rd(GPI_EV_CNTXT(gpii))) != 0) {
		gpi_command(GPI_EV_CMD(gpii), GPI_CMD_RESET, 0, GPI_EV_CNTXT(gpii), CH_ALLOCATED, "event ring reset");
		gpi_command(GPI_EV_CMD(gpii), GPI_CMD_DE_ALLOC, 0, GPI_EV_CNTXT(gpii), 0, "event ring de-alloc");
	}

	/* the engine: GPI mode (geni_se_select_gpi_mode) */
	wr(GENI_M_IRQ_CLEAR, 0xffffffff);
	wr(GENI_S_IRQ_CLEAR, 0xffffffff);
	wr(SE_DMA_TX_IRQ_CLR, 0xffffffff);
	wr(SE_DMA_RX_IRQ_CLR, 0xffffffff);
	wr(SE_IRQ_EN, 0);
	wr(GENI_M_IRQ_EN, rd(GENI_M_IRQ_EN) & ~(M_CMD_DONE | 1u << 26 | 1u << 27 | 1u << 30));
	wr(GENI_DMA_MODE_EN, 1);
	wr(SE_GSI_EVENT_EN, rd(SE_GSI_EVENT_EN) | 0xf);

	/* interrupts as Linux sets them (gpi_config_interrupts): nothing listens, but the GSI is told to raise them */
	wr(GPI_TYPE_IRQ_MSK(gpii), 0x4f);
	wr(GPI_INTSET(gpii), 1);
	wr(GPI_ERROR_LOG(gpii), 0);
	gpi_report("stage 4, the engine in GPI mode");
	if (stage <= 4) {
		return "stopped after stage 4 (syna_gpi_stage)";
	}

	/* the event ring (gpi_alloc_ev_chan): allocated, then described */
	for (uint32_t i = 0; i < GPI_EV_LEN + 2 * GPI_RING_LEN; i += 4) {
		*(volatile uint32_t *)(gpi_mem + i) = 0;
	}
	if (!gpi_command(GPI_EV_CMD(gpii), GPI_CMD_ALLOCATE, 0, GPI_EV_CNTXT(gpii), CH_ALLOCATED, "event ring allocate")) {
		return "the GSI does not allocate the event ring";
	}
	wr(GPI_EV_CNTXT(gpii) + CNTXT_CONFIG, 16u << 24 | 1u << 16 | 2);         /* 16-byte events, interrupts, GPI events */
	wr(GPI_EV_CNTXT(gpii) + CNTXT_LENGTH, GPI_EV_LEN);
	wr(GPI_EV_CNTXT(gpii) + CNTXT_BASE_LSB, (uint32_t)(gpi_dma + GPI_EV_RING));
	wr(GPI_EV_CNTXT(gpii) + CNTXT_BASE_MSB, (uint32_t)((gpi_dma + GPI_EV_RING) >> 32));
	wr(GPI_EV_DB(gpii) + 4, (uint32_t)((gpi_dma + GPI_EV_RING) >> 32));
	wr(GPI_EV_CNTXT(gpii) + CNTXT_INT_MOD, 0);
	wr(GPI_EV_CNTXT(gpii) + CNTXT_MSI_LSB, 0);
	wr(GPI_EV_CNTXT(gpii) + CNTXT_MSI_MSB, 0);
	wr(GPI_EV_CNTXT(gpii) + CNTXT_RP_UPDATE_LSB, 0);
	wr(GPI_EV_CNTXT(gpii) + CNTXT_RP_UPDATE_MSB, 0);
	ev_rp = 0;
	ev_wp = GPI_EV_LEN - 16;                        /* the whole ring is the GSI's to fill */
	wr(GPI_EV_DB(gpii), (uint32_t)(gpi_dma + GPI_EV_RING + ev_wp));
	gpi_report("stage 5, the event ring allocated");
	if (stage <= 5) {
		return "stopped after stage 5 (syna_gpi_stage)";
	}

	/* the channels (gpi_alloc_chan): 0 to the engine, 1 from it, each the other's pair; SPI on engine 0 */
	for (uint32_t k = 0; k < 2; k++) {
		uint64_t ring = gpi_dma + (k == 0 ? GPI_TX_RING : GPI_RX_RING);

		if (!gpi_command(GPI_CH_CMD(gpii), GPI_CMD_ALLOCATE, k, GPI_CH_CNTXT(gpii, k), CH_ALLOCATED, "channel allocate")) {
			return "the GSI does not allocate a channel";
		}
		wr(GPI_CH_CNTXT(gpii, k) + CNTXT_CONFIG, 16u << 24 | (k == 0 ? 1u : 0u) << 3 | 2);
		wr(GPI_CH_CNTXT(gpii, k) + CNTXT_LENGTH, GPI_RING_LEN);
		wr(GPI_CH_CNTXT(gpii, k) + CNTXT_BASE_LSB, (uint32_t)ring);
		wr(GPI_CH_CNTXT(gpii, k) + CNTXT_BASE_MSB, (uint32_t)(ring >> 32));
		wr(GPI_CH_DB(gpii, k) + 4, (uint32_t)(ring >> 32));
		wr(GPI_CH_SCRATCH(gpii, k, 0), (1u - k) << 16 | 1u << 4 | 0);     /* pair, protocol SPI, engine 0 */
		wr(GPI_CH_SCRATCH(gpii, k, 1), 0);
		wr(GPI_CH_SCRATCH(gpii, k, 2), 0);
		wr(GPI_CH_SCRATCH(gpii, k, 3), 0);
		wr(GPI_CH_QOS(gpii, k), 1);
	}
	tx_wp = rx_wp = 0;
	gpi_report("stage 6, the channels allocated");
	if (stage <= 6) {
		return "stopped after stage 6 (syna_gpi_stage)";
	}
	for (uint32_t k = 0; k < 2; k++) {
		if (!gpi_command(GPI_CH_CMD(gpii), GPI_CMD_START, k, GPI_CH_CNTXT(gpii, k), CH_STARTED, "channel start")) {
			return "the GSI does not start a channel";
		}
	}
	gpi_report("stage 7, the channels started");
	if (stage <= 7) {
		return "stopped after stage 7 (syna_gpi_stage)";
	}
	return NULL;
}

/* One full-duplex transfer through GPI (gpi_create_spi_tre: config, go, data; and the data received). */
static bool
gpi_transfer(const uint8_t *tx, uint8_t *rx, uint32_t length, uint32_t hz)
{
	uint32_t divider = (se_source_hz + hz - 1) / hz, tx_code = 0, rx_code = 0, events = 0;
	uint64_t deadline;
	bool tx_done = false, rx_done = false;

	if (length == 0 || length > GPI_BUF_MAX) {
		return false;
	}
	for (uint32_t i = 0; i < length; i++) {
		gpi_mem[GPI_TX_BUF + i] = tx ? tx[i] : 0xff;
		gpi_mem[GPI_RX_BUF + i] = 0xa5;         /* to tell bytes that came from bytes that did not */
	}
	/*
	 * to the engine: 8-bit words packed both ways, mode 0; the clock; full duplex on CS 0; the bytes. Boot-arg
	 * syna_gpi_tres=1 queues the config alone, 2 the config and the go (no data): the send ring cut short, to tell
	 * the GSI's reading of the ring from the engine's command from the data's DMA.
	 */
	uint32_t tres = 3;

	PE_parse_boot_argn("syna_gpi_tres", &tres, sizeof(tres));
	gpi_tre(GPI_TX_RING, &tx_wp, (8 - 4) | 1u << 24 | 1u << 25, 0, (divider & 0xfff) | (se_clock_select & 0xf) << 16,
	    TRE_CONFIG0 << 16 | (tres > 1 ? TRE_CHAIN : TRE_IEOT));
	if (tres > 1) {
		gpi_tre(GPI_TX_RING, &tx_wp, SPI_GO_DUPLEX, 0, length, TRE_GO << 16 | (tres > 2 ? TRE_CHAIN | TRE_LINK : TRE_IEOT));
	}
	if (tres > 2) {
		gpi_tre(GPI_TX_RING, &tx_wp, (uint32_t)(gpi_dma + GPI_TX_BUF), (uint32_t)((gpi_dma + GPI_TX_BUF) >> 32), length,
		    TRE_DMA << 16 | TRE_IEOT);
	}
	/* from it: where the bytes go */
	gpi_tre(GPI_RX_RING, &rx_wp, (uint32_t)(gpi_dma + GPI_RX_BUF), (uint32_t)((gpi_dma + GPI_RX_BUF) >> 32), length,
	    TRE_DMA << 16 | TRE_IEOT);
	__asm__ volatile ("dsb sy" ::: "memory");
	/*
	 * The doorbells are where the GSI first reads memory (the TREs, through the SMMU): with syna_gpi_stage given,
	 * each announced, waited after and looked at, stage 8 stopping after the receive one, 9 after the send one.
	 */
	if (stage > 9) {
		wr(GPI_CH_DB(gpii, 1), (uint32_t)(gpi_dma + GPI_RX_RING + rx_wp));
		wr(GPI_CH_DB(gpii, 0), (uint32_t)(gpi_dma + GPI_TX_RING + tx_wp));
		goto events;
	}
	hakios_say("syna: GPI: next: the receive doorbell (the GSI's first read of the ring page)\n");
	sleep_ms(1000);
	wr(GPI_CH_DB(gpii, 1), (uint32_t)(gpi_dma + GPI_RX_RING + rx_wp));
	sleep_ms(50);
	gpi_report("stage 8, receive doorbell rung");
	hakios_say("syna: GPI: receive channel read pointer %#x (ring at %#x)\n", rd(GPI_CH_CNTXT(gpii, 1) + CNTXT_RP_LSB),
	    (uint32_t)(gpi_dma + GPI_RX_RING));
	smmu_fault_report("after the receive doorbell");
	if (stage <= 8) {
		return false;
	}
	hakios_say("syna: GPI: next: the send doorbell\n");
	sleep_ms(1000);
	wr(GPI_CH_DB(gpii, 0), (uint32_t)(gpi_dma + GPI_TX_RING + tx_wp));
	sleep_ms(50);
	gpi_report("stage 9, send doorbell rung");
	hakios_say("syna: GPI: send channel read pointer %#x (ring at %#x), event ring read pointer %#x\n",
	    rd(GPI_CH_CNTXT(gpii, 0) + CNTXT_RP_LSB), (uint32_t)(gpi_dma + GPI_TX_RING), rd(GPI_EV_CNTXT(gpii) + CNTXT_RP_LSB));
	smmu_fault_report("after the send doorbell");
	if (stage <= 9) {
		return false;
	}

	/* the events, as gpi_process_events takes them */
events:
	clock_interval_to_deadline(200, NSEC_PER_MSEC, &deadline);
	while (!(tx_done && rx_done) && mach_absolute_time() < deadline) {
		uint32_t rp = (uint32_t)(rd(GPI_EV_CNTXT(gpii) + CNTXT_RP_LSB) - (uint32_t)(gpi_dma + GPI_EV_RING));

		while (ev_rp != rp && rp < GPI_EV_LEN) {
			volatile uint32_t *ev = (volatile uint32_t *)(gpi_mem + GPI_EV_RING + ev_rp);
			uint32_t type = ev[3] >> 16 & 0xff, chid = ev[3] >> 24, code = ev[2] >> 24;

			events++;
			if (type == EV_XFER_COMPLETE && chid == 0) {
				tx_done = true;
				tx_code = code;
			} else if (type == EV_XFER_COMPLETE && chid == 1) {
				rx_done = true;
				rx_code = code;
			} else {
				hakios_say("syna: GPI: event type %#x channel %u: %08x %08x %08x %08x\n", type, chid, ev[0], ev[1], ev[2], ev[3]);
			}
			ev_rp = (ev_rp + 16) % GPI_EV_LEN;
			ev_wp = (ev_wp + 16) % GPI_EV_LEN;
		}
		wr(GPI_EV_DB(gpii), (uint32_t)(gpi_dma + GPI_EV_RING + ev_wp));
		if (!(tx_done && rx_done)) {
			sleep_us(100);
		}
	}
	for (uint32_t i = 0; rx && i < length; i++) {
		rx[i] = gpi_mem[GPI_RX_BUF + i];
	}
	if (!(tx_done && rx_done)) {
		hakios_say("syna: GPI: transfer of %u bytes: %u events, sent %s (code %u), received %s (code %u)\n", length, events,
		    tx_done ? "yes" : "no", tx_code, rx_done ? "yes" : "no", rx_code);
		gpi_report("after the transfer");
		smmu_fault_report("after the transfer");
		hakios_say("syna: GPI: read pointers: send %#x, receive %#x, events %#x\n", rd(GPI_CH_CNTXT(gpii, 0) + CNTXT_RP_LSB),
		    rd(GPI_CH_CNTXT(gpii, 1) + CNTXT_RP_LSB), rd(GPI_EV_CNTXT(gpii) + CNTXT_RP_LSB));
		return false;
	}
	return true;
}

/* a transfer the way the engine can do them */
static bool
spi_transfer(const uint8_t *tx, uint8_t *rx, uint32_t length, uint32_t hz)
{
	return fifo_disabled ? gpi_transfer(tx, rx, length, hz) : geni_transfer(tx, rx, length);
}

/* ---- the steps ------------------------------------------------------------------------------------ */

static void
show_pins(const char *when)
{
	static const unsigned pins[] = { PIN_MISO, PIN_MOSI, PIN_CLK, PIN_CS, PIN_RESET, PIN_AVDD, PIN_INT };
	static const char *names[] = { "miso", "mosi", "clk", "cs", "reset", "avdd", "int" };

	/*
	 * One line and a pause per pin: reading some of this phone's pins resets it (2026-10-29, inside this loop
	 * with nothing printed), and a line only shows once it is complete. syna_pins=MASK skips the others
	 * (bit i: the i-th of miso, mosi, clk, cs, reset, avdd, int; default all).
	 */
	uint32_t mask = 0x7f;

	PE_parse_boot_argn("syna_pins", &mask, sizeof(mask));
	for (unsigned i = 0; i < sizeof(pins) / sizeof(pins[0]); i++) {
		if (!(mask & (1u << i))) {
			continue;
		}
		hakios_say("syna: %s: reading %s/gpio%u ...\n", when, names[i], pins[i]);
		sleep_ms(2000);
		hakios_say("syna: %s:   %s/gpio%u cfg %#x io %#x\n", when, names[i], pins[i], rd(GPIO_CFG(pins[i])), rd(GPIO_IO(pins[i])));
	}
}

static void
show_clocks(const char *when)
{
	hakios_say("syna: %s: votes %#x, clocks m_ahb %#x s_ahb %#x core %#x core_2x %#x se0 %#x, rate cmd %#x cfg %#x dfs %#x\n",
	    when, rd(GCC_VOTE), rd(GCC_M_AHB_CBCR), rd(GCC_S_AHB_CBCR), rd(GCC_CORE_CBCR), rd(GCC_CORE_2X_CBCR), rd(GCC_SE0_CBCR),
	    rd(GCC_SE0_CMD), rd(GCC_SE0_CFG), rd(GCC_SE0_DFSR));
	if (rd(GCC_SE0_DFSR) & 1) {
		for (uint32_t level = 0; level < 8; level++) {
			hakios_say("syna:   preset %u: %u Hz\n", level,
			    rcg_rate(rd(GCC_SE0_PERF_CFG(level)), rd(GCC_SE0_PERF_M(level)), rd(GCC_SE0_PERF_N(level))));
		}
	}
	/* the engine's registers can only be read while its clocks run: an access otherwise ends in an abort */
	if (engine_clocks_running()) {
		hakios_say("syna: %s: serial engine firmware %#x (protocol %u), interface %#x, parameters %#x, status %#x\n", when,
		    rd(GENI_FW_REVISION_RO), rd(GENI_FW_REVISION_RO) >> 8 & 0xff, rd(GENI_IF_DISABLE_RO), rd(SE_HW_PARAM_0),
		    rd(GENI_STATUS));
	} else {
		hakios_say("syna: %s: the serial engine's clocks are off; its registers are not read\n", when);
	}
}

static void
hexdump(const char *what, const uint8_t *data, uint32_t length)
{
	hakios_say("syna: %s:", what);
	for (uint32_t i = 0; i < length; i++) {
		hakios_say("%s%02x", i % 32 == 0 ? "\nsyna:   " : " ", data[i]);
	}
	hakios_say("\n");
}

static bool
wait_for_int(uint32_t ms)
{
	for (uint32_t i = 0; i < ms * 10; i++) {
		if (!gpio_get(PIN_INT)) {
			return true;
		}
		sleep_us(100);
	}
	return false;
}

/* ---- TouchComm v1 (the chip's answers: a5, code, 2-byte length, payload, 5a; synaptics_touchcom_core_v1.c) ---- */

#define TCM_MARKER              0xa5
#define TCM_FIRST_READ          64
#define TCM_MAX_MESSAGE         2048
#define TCM_CMD_IDENTIFY        0x02
#define TCM_CMD_ENABLE_REPORT   0x05
#define TCM_CMD_DISABLE_REPORT  0x06
#define TCM_CMD_GET_APP_INFO    0x20
#define TCM_CMD_GET_TOUCH_CONFIG 0x25
#define TCM_STATUS_IDLE         0x00
#define TCM_STATUS_OK           0x01
#define TCM_STATUS_CONTINUED    0x03
#define TCM_REPORT_IDENTIFY     0x10
#define TCM_REPORT_TOUCH        0x11
#define TCM_REPORT_THP          0xc0

static uint32_t tcm_hz;
static uint8_t tcm_in[TCM_MAX_MESSAGE + 8];

/*
 * One message into tcm_in: a first read that holds a short one whole, the rest of a longer one by a continued read
 * (a5 03, then the bytes). Its code, or -1 when no message was there; *length its payload's (at tcm_in + 4).
 */
static int
tcm_read(uint32_t *length)
{
	static uint8_t more[TCM_MAX_MESSAGE + 8];
	uint32_t len;

	if (!spi_transfer(NULL, tcm_in, TCM_FIRST_READ, tcm_hz) || tcm_in[0] != TCM_MARKER) {
		return -1;
	}
	len = tcm_in[2] | tcm_in[3] << 8;
	if (len > TCM_MAX_MESSAGE) {
		hakios_say("syna: TCM: code %#x says %u bytes; not read\n", tcm_in[1], len);
		return -1;
	}
	if (4 + len + 1 > TCM_FIRST_READ) {
		uint32_t rest = 4 + len + 1 - TCM_FIRST_READ;

		sleep_us(50);                           /* the bus turnaround (TAT_DELAY_US) */
		if (!spi_transfer(NULL, more, rest + 2, tcm_hz) || more[0] != TCM_MARKER || more[1] != TCM_STATUS_CONTINUED) {
			hakios_say("syna: TCM: code %#x, %u bytes: the continued read starts %02x %02x\n", tcm_in[1], len, more[0], more[1]);
			return -1;
		}
		memcpy(tcm_in + TCM_FIRST_READ, more + 2, rest);
	}
	*length = len;
	return tcm_in[1];
}

/*
 * A command and its answer: the reports that come first are counted and passed over. The answer's status, -1 if
 * none came; its payload in tcm_in + 4.
 */
static int
tcm_command(uint8_t command, const uint8_t *payload, uint32_t count, uint32_t *length)
{
	uint8_t out[3 + 16] = { command, (uint8_t)count, (uint8_t)(count >> 8) };
	uint32_t reports = 0;

	if (count > 16) {
		return -1;
	}
	memcpy(out + 3, payload, count);
	if (!spi_transfer(out, NULL, 3 + count, tcm_hz)) {
		return -1;
	}
	for (int i = 0; i < 200; i++) {
		int code;

		sleep_us(200);
		code = tcm_read(length);
		if (code < 0 || code == TCM_STATUS_IDLE) {
			sleep_ms(1);
			continue;
		}
		if (code >= TCM_REPORT_IDENTIFY) {
			reports++;
			continue;
		}
		if (reports) {
			hakios_say("syna: TCM: command %#x: %u reports before its answer\n", command, reports);
		}
		return code;
	}
	hakios_say("syna: TCM: command %#x: no answer (%u reports)\n", command, reports);
	return -1;
}

static void
tcm_talk(void)
{
	uint32_t len = 0;
	uint8_t report;
	int code;

	/* what the chip sends by itself after its reset: its identify report */
	code = tcm_read(&len);
	hakios_say("syna: TCM: after reset: code %#x, %u bytes\n", code, len);
	code = tcm_command(TCM_CMD_IDENTIFY, NULL, 0, &len);
	if (code >= 0) {
		hexdump("TCM: identify", tcm_in, 4 + len);
		if (len >= 22) {
			hakios_say("syna: TCM: protocol %u, mode %u, part \"%.16s\", build %u\n", tcm_in[4], tcm_in[5],
			    (const char *)tcm_in + 6, tcm_in[22] | tcm_in[23] << 8 | tcm_in[24] << 16 | (uint32_t)tcm_in[25] << 24);
		}
	}
	code = tcm_command(TCM_CMD_GET_APP_INFO, NULL, 0, &len);
	if (code >= 0) {
		hexdump("TCM: application info", tcm_in, 4 + MIN(len, 128));
	}
	report = TCM_REPORT_THP;
	code = tcm_command(TCM_CMD_DISABLE_REPORT, &report, 1, &len);
	hakios_say("syna: TCM: THP frames (0xc0) off: status %#x\n", code);
	report = TCM_REPORT_TOUCH;
	code = tcm_command(TCM_CMD_ENABLE_REPORT, &report, 1, &len);
	hakios_say("syna: TCM: touch reports (0x11) on: status %#x\n", code);
	code = tcm_command(TCM_CMD_GET_TOUCH_CONFIG, NULL, 0, &len);
	if (code >= 0) {
		hexdump("TCM: touch report config", tcm_in, 4 + MIN(len, 128));
	}

	/* then whatever comes for syna_listen seconds (default 10): a finger on the screen should make touch reports */
	uint32_t listen = 10, counts[3] = { 0 }, shown = 0;
	uint64_t deadline;

	PE_parse_boot_argn("syna_listen", &listen, sizeof(listen));
	hakios_say("syna: TCM: listening %u s: touch the screen\n", listen);
	clock_interval_to_deadline(listen, NSEC_PER_SEC, &deadline);
	while (mach_absolute_time() < deadline) {
		if (!wait_for_int(10)) {
			continue;
		}
		code = tcm_read(&len);
		if (code < 0 || code == TCM_STATUS_IDLE) {
			continue;
		}
		counts[code == TCM_REPORT_TOUCH ? 0 : code == TCM_REPORT_THP ? 1 : 2]++;
		if (shown < 12 && code != TCM_REPORT_THP) {
			char what[48];

			snprintf(what, sizeof(what), "TCM: code %#x", code);
			hexdump(what, tcm_in, 4 + MIN(len, 64));
			shown++;
		}
	}
	hakios_say("syna: TCM: in %u s: %u touch reports, %u THP frames, %u others\n", listen, counts[0], counts[1], counts[2]);
}

/* ---- touches (syna=3): the chip's touch reports, as fingers going down, moving and up --------------------- */

/*
 * The report, as the chip's touch report config describes it (2026-10-30: 10 08 1b 30 18 08 01 06 04 07 04 08 10
 * 09 10 0a 10 0b 08 0c 08 03 00): gesture id 8 bits, gesture data 48, active objects 8; then per active object
 * index 4, classification 4, x 16, y 16, z 16, x width 8, y width 8. Bit fields LSB first, here all on byte
 * boundaries. Positions are in the application info's max x by max y (1200 by 2608, the panel's pixels).
 */
#define TOUCH_OBJECTS_AT        7
#define TOUCH_OBJECT_SIZE       9
#define TOUCH_FINGERS           10

static uint32_t touch_max_x = 1200, touch_max_y = 2608;
static bool touch_down[TOUCH_FINGERS];
static uint32_t touch_x[TOUCH_FINGERS], touch_y[TOUCH_FINGERS];

static uint32_t
touch_scale(uint32_t v, uint32_t max)
{
	return v >= max - 1 ? 65535 : v * 65535 / (max - 1);
}

static void
touch_report(const uint8_t *data, uint32_t length, uint32_t *logged)
{
	bool seen[TOUCH_FINGERS] = { false };
	uint32_t count = length > TOUCH_OBJECTS_AT ? data[TOUCH_OBJECTS_AT] : 0;

	for (uint32_t i = 0; i < count; i++) {
		const uint8_t *o = data + TOUCH_OBJECTS_AT + 1 + TOUCH_OBJECT_SIZE * i;
		uint32_t finger = o[0] & 0xf, kind = o[0] >> 4, x = o[1] | o[2] << 8, y = o[3] | o[4] << 8;

		if (o + TOUCH_OBJECT_SIZE > data + length || finger >= TOUCH_FINGERS || kind == 0) {
			continue;
		}
		x = touch_scale(MIN(x, touch_max_x - 1), touch_max_x);
		y = touch_scale(MIN(y, touch_max_y - 1), touch_max_y);
		seen[finger] = true;
		if (*logged < 20) {
			hakios_say("syna: touch: finger %u %s at %u,%u (class %u, z %u)\n", finger, touch_down[finger] ? "moves" : "down",
			    o[1] | o[2] << 8, o[3] | o[4] << 8, kind, o[5] | o[6] << 8);
			(*logged)++;
		}
		hakios_touch_post(touch_down[finger] ? HAKIOS_TOUCH_MOVE : HAKIOS_TOUCH_DOWN, finger, x, y);
		touch_down[finger] = true;
		touch_x[finger] = x;
		touch_y[finger] = y;
	}
	for (uint32_t f = 0; f < TOUCH_FINGERS; f++) {
		if (touch_down[f] && !seen[f]) {
			hakios_touch_post(HAKIOS_TOUCH_UP, f, touch_x[f], touch_y[f]);
			touch_down[f] = false;
			if (*logged < 20) {
				hakios_say("syna: touch: finger %u up\n", f);
				(*logged)++;
			}
		}
	}
}

/*
 * The interrupt line (GPIO 158, low while the chip has something) polled: every 2 ms while nothing is touching,
 * at once while fingers are down. No interrupt is taken from the pin controller here.
 */
/*
 * (popsicle, 2026-11-24) A finger never left down. While anything touches, the chip reports every frame (some 120 a second);
 * the report that says the last finger has gone is ONE report, and a read of it that failed (tcm_read < 0) left the finger
 * down for ever: iOS then took every later touch for a second finger of a gesture that never ended, and the phone looked
 * frozen until the screen went off (which cancels all touches) -- the Control Center and Safari "freezes". Now: fingers down
 * and no report for TOUCH_STALE_MS -> they are let go, as the lost report would have.
 */
#define TOUCH_STALE_MS          250

static uint64_t
touch_now_ms(void)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / 1000000ull;
}

static void
touch_let_go(uint32_t *released)
{
	for (uint32_t f = 0; f < TOUCH_FINGERS; f++) {
		if (touch_down[f]) {
			hakios_touch_post(HAKIOS_TOUCH_UP, f, touch_x[f], touch_y[f]);
			touch_down[f] = false;
			(*released)++;
		}
	}
}

static void
touch_thread(__unused void *arg, __unused wait_result_t wr)
{
	uint32_t len, logged = 0, reports = 0, failed = 0, released = 0, said_released = 0;
	uint64_t last_report = 0;

	hakios_say("syna: touch: running (screen %u x %u)\n", touch_max_x, touch_max_y);
	for (;;) {
		int code;
		bool any_down = false;

		for (uint32_t f = 0; f < TOUCH_FINGERS; f++) {
			any_down |= touch_down[f];
		}
		if (any_down && touch_now_ms() - last_report > TOUCH_STALE_MS) {
			touch_let_go(&released);
			if (said_released++ < 10) {
				hakios_say("syna: touch: no report for %u ms with fingers down (the last one lost?): let go (%u so far; %u "
				    "reads failed)\n", TOUCH_STALE_MS, released, failed);
			}
		}
		if (gpio_get(PIN_INT)) {
			sleep_ms(2);
			continue;
		}
		code = tcm_read(&len);
		if (code == TCM_REPORT_TOUCH) {
			last_report = touch_now_ms();
			touch_report(tcm_in + 4, len, &logged);
			if (++reports == 1) {
				hakios_say("syna: touch: first report\n");
			}
		} else if (code < 0) {
			failed++;
			sleep_ms(2);
		}
	}
}

static void
touch_start(void)
{
	uint32_t len;
	uint8_t report;
	thread_t thread;

	if (tcm_read(&len) != TCM_REPORT_IDENTIFY) {
		hakios_say("syna: touch: no identify report after the reset\n");
	}
	/* application info: 16 bytes of sizes, the 16-byte customer config id, then max x and max y */
	if (tcm_command(TCM_CMD_GET_APP_INFO, NULL, 0, &len) == TCM_STATUS_OK && len >= 36) {
		touch_max_x = tcm_in[4 + 32] | tcm_in[4 + 33] << 8;
		touch_max_y = tcm_in[4 + 34] | tcm_in[4 + 35] << 8;
		if (touch_max_x < 2 || touch_max_y < 2) {
			touch_max_x = 1200;
			touch_max_y = 2608;
		}
	}
	report = TCM_REPORT_THP;
	if (tcm_command(TCM_CMD_DISABLE_REPORT, &report, 1, &len) != TCM_STATUS_OK) {
		hakios_say("syna: touch: THP frames not turned off\n");
	}
	report = TCM_REPORT_TOUCH;
	if (tcm_command(TCM_CMD_ENABLE_REPORT, &report, 1, &len) != TCM_STATUS_OK) {
		hakios_say("syna: touch: touch reports not turned on; no touches\n");
		return;
	}
	if (kernel_thread_start(touch_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

/*
 * Each area is announced and then waited for, so that a phone that resets on a protected access (it does:
 * 2026-10-29, twice, no log) shows on its screen which one it was. syna_areas=MASK picks them (bit 0 pins,
 * 1 clock controller, 2 the serial engine, 3 the command database, 4 the RPMh slots; default all).
 */
static void
step(const char *what)
{
	hakios_say("syna: next: %s\n", what);
	sleep_ms(3000);
}

static void
survey(void)
{
	uint32_t areas = 0x1f, base;

	PE_parse_boot_argn("syna_areas", &areas, sizeof(areas));
	if (areas & 1) {
		step("the pins (TLMM at 0x0f000000)");
		show_pins("as found");
	}
	if (areas & 2) {
		step("the clock controller (GCC at 0x00100000)");
		hakios_say("syna: as found: votes %#x, clocks m_ahb %#x s_ahb %#x core %#x core_2x %#x se0 %#x, rate cmd %#x cfg %#x "
		    "dfs %#x\n", rd(GCC_VOTE), rd(GCC_M_AHB_CBCR), rd(GCC_S_AHB_CBCR), rd(GCC_CORE_CBCR), rd(GCC_CORE_2X_CBCR),
		    rd(GCC_SE0_CBCR), rd(GCC_SE0_CMD), rd(GCC_SE0_CFG), rd(GCC_SE0_DFSR));
	}
	if ((areas & 6) == 6) {
		step("the serial engine (at 0x01a80000), if its clocks run");
		show_clocks("as found");
	}
	if (areas & 8) {
		step("the RPMh command database (memory at 0x81c60000)");
		base = rpmh_address(IO_SUPPLY);
		hakios_say("syna: as found: I/O supply %s at RPMh address %#x\n", IO_SUPPLY, base);
	}
	if (areas & 16) {
		step("the RPMh command slots (apps_rsc drv-2 at 0x18920000)");
		hakios_say("syna: as found: RPMh slot status %#x, control %#x\n", rd(TCS(TCS_STATUS)), rd(TCS(TCS_CONTROL)));
	}
	if (areas & 32) {
		/*
		 * Which pins of the TLMM can be read at all (2026-10-30): the touch pins (48-51, 66, 158) are among the
		 * GPIOs the device tree lists under tlmm-vm-mem-access, those the hypervisor may lend to the trusted
		 * touch VM, and reading 48 and 66 reset the phone. 52 and 117 are not on that list, 8 is (and is no
		 * touch pin): whether the list is what is closed, or the touch pins alone, or the whole TLMM.
		 */
		static unsigned pins[] = { 52, 117, 8 };
		static const char *const what[] = { "not on the list", "not on the list (touch avdd)", "on the list, not a touch pin" };
		unsigned count = sizeof(pins) / sizeof(pins[0]), one = 0;
		char line[96];

		/*
		 * syna_pin=N: that pin alone, nothing else read -- a run that comes back with its log then says the pin
		 * can be read, and one that resets the phone says it cannot, whatever became of the log (a live run that
		 * reset lost it, 2026-10-30)
		 */
		if (PE_parse_boot_argn("syna_pin", &one, sizeof(one)) && one < 211) {
			pins[0] = one;
			count = 1;
		}
		for (unsigned i = 0; i < count; i++) {
			snprintf(line, sizeof(line), "gpio%u, %s", pins[i], count == 1 ? "the one asked for" : what[i]);
			step(line);
			hakios_say("syna: gpio%u read: cfg %#x io %#x\n", pins[i], rd(GPIO_CFG(pins[i])), rd(GPIO_IO(pins[i])));
		}
		hakios_say("syna: all %u pin(s) read\n", count);
	}
}

static void
bring_up(void)
{
	/*
	 * the chip says nothing without its I/O supply. 1 MHz: a build at 12.8 MHz with faster polling hung the
	 * kernel (2026-10-30, not looked into further); this one is the one that works.
	 */
	uint32_t iovdd = syna_level >= 3, spi_hz = 1000000;
	const char *problem = "its clocks cannot be turned on";

	PE_parse_boot_argn("syna_iovdd", &iovdd, sizeof(iovdd));
	PE_parse_boot_argn("syna_spi_hz", &spi_hz, sizeof(spi_hz));
	if (spi_hz < 100000 || spi_hz > 15000000) {
		spi_hz = 1000000;
	}

	/*
	 * power, in the vendor driver's order (syna_tcm2_platform_spi.c, syna_spi_power_on: avdd's regulator, then
	 * the I/O supply's): chip held in reset, avdd, iovdd, synaptics,power-delay-ms 50
	 */
	gpio_output(PIN_RESET, false, PULL_NONE, 2);
	gpio_configure(PIN_INT, 0, PULL_NONE, 2, false);
	gpio_output(PIN_AVDD, true, PULL_NONE, 2);
	if (iovdd) {
		io_supply_on();
	}
	sleep_ms(50);

	if (clocks_on()) {
		problem = geni_spi_init(spi_hz);
		if (problem == NULL && fifo_disabled) {
			problem = gpi_setup();
		}
	}
	show_clocks("after clocks on");
	if (problem != NULL) {
		hakios_say("syna: %s; stopping here\n", problem);
		return;
	}
	gpio_configure(PIN_MISO, PIN_FUNCTION_SPI, PULL_DOWN, 4, false);
	gpio_configure(PIN_MOSI, PIN_FUNCTION_SPI, PULL_DOWN, 6, false);
	gpio_configure(PIN_CLK, PIN_FUNCTION_SPI, PULL_DOWN, 6, false);
	gpio_configure(PIN_CS, PIN_FUNCTION_SPI, PULL_DOWN, 6, false);
	hakios_say("syna: the bus at %u Hz (asked %u) from a %u Hz source (select %u), FIFO %u words\n",
	    se_source_hz / ((se_source_hz + spi_hz - 1) / spi_hz), spi_hz, se_source_hz, se_clock_select, fifo_depth);

	/* reset: synaptics,reset-active-ms 10, then the chip starts and announces itself (reset-delay-ms 200) */
	gpio_set(PIN_RESET, false);
	sleep_ms(10);
	gpio_set(PIN_RESET, true);
	show_pins("reset released");
	hakios_say("syna: interrupt line %s after the reset\n", wait_for_int(300) ? "low" : "never low");
	tcm_hz = spi_hz;
	if (syna_level >= 3) {
		touch_start();
		return;
	}
	tcm_talk();
	show_pins("after the talk");
}

static void
syna_run(uint32_t level)
{
	tlmm = ml_io_map(TLMM_PHYS, TLMM_SIZE);
	gcc = ml_io_map(GCC_PHYS, GCC_SIZE);
	se = ml_io_map(SE_PHYS, SE_SIZE);
	rsc = ml_io_map(RSC_PHYS, RSC_SIZE);
	cmd_db = ml_io_map_wcomb(CMD_DB_PHYS, CMD_DB_SIZE);     /* memory, not registers: no alignment rules */

	hakios_say("syna: level %u\n", level);
	syna_level = level;
	if (level < 3) {
		survey();
		hakios_say("syna: survey complete\n");
	}
	if (level >= 2) {
		bring_up();
	}
	hakios_say("syna: done\n");
}

/*
 * Run in the boot path itself, before init: these steps are diagnostics that must finish (and be seen on the
 * screen) before user space starts and, with a test init that exits at once, ends the run.
 */
void
hakios_synaptics_init(void)
{
	uint32_t level = 0;

	if (!PE_parse_boot_argn("syna", &level, sizeof(level)) || level == 0) {
		/* (iOS 27 track) upstream's convention: touchscreen=1 starts a board's touch controller -- here syna=3 */
		int32_t asked = 0;

		if (!PE_parse_boot_argn("touchscreen", &asked, sizeof(asked)) || asked <= 0) {
			return;
		}
		level = 3;
	}
	syna_run(level);
}
