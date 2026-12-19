/* Part of the loader (included by loader.c, not compiled alone): a start with no computer -- what the host sends, read from a partition. */
/* ------------------------------------------------------------------------ */
/* Autoboot (popsicle 2026-12-12)                                           */

/*
 * The phone started from its recovery partition (Power + Volume Up, or "reboot recovery" from Android) with a payload
 * whose entry "autoboot" names partitions ("recovery_a,recovery_b"). The first of them with a bundle at
 * AUTOBOOT_OFFSET gives what a host would have sent over USB, in the same order:
 *
 *   the resident image   as "oem ramdisk" + download   -> the resident area (resident_rd_size)
 *   a whole XNUP payload as "fastboot stage"            -> PAYLOAD_BASE (kernel, root image, boot arguments)
 *
 * each checked against the FNV-1a the bundle's header gives, and then the payload is run as "oem run" runs it. The
 * partition is the boot image (the UEFI, this loader) up to AUTOBOOT_OFFSET and the bundle after it; tools/ios-hyper
 * mkrecovery.py makes the whole file. Read only: nothing is written to the storage here.
 *
 * Volume Down held at the start: no autoboot (USB, as before). Anything wrong with a bundle is said, the next partition
 * is tried, and then the loader goes on as it would have (USB when the payload asks for it) -- a missing or damaged
 * bundle never leaves the phone with nothing.
 */

#define AUTOBOOT_OFFSET   0x00800000ULL         /* 8 MB into the partition: the boot image before it */
#define AUTOBOOT_MAGIC    "IOSHBOOT"
#define AUTOBOOT_CHUNK    (8ULL << 20)

struct autoboot_header {
	char magic[8];                          /* AUTOBOOT_MAGIC */
	uint32_t version;                       /* 1 */
	uint32_t header_size;                   /* sizeof (struct autoboot_header) */
	uint64_t resident_off, resident_size, resident_fnv;     /* offsets from the header's own start */
	uint64_t payload_off, payload_size, payload_fnv;
	char label[64];                         /* what was put in (shown on the screen), text */
	uint64_t header_fnv;                    /* over every byte before this field */
};

/*
 * Volume Down, as the phone's UEFI hands its keys on (Mu-Silicium's keypad: Volume Up / Down = the arrow keys): every
 * key waiting, and those that come in the next 300 ms, read through the console's input protocol. A UEFI without
 * keys says nothing here, and the autoboot goes on.
 */
struct autoboot_key { uint16_t scan; uint16_t unicode; };
struct autoboot_text_in {
	efi_status (EFIAPI *reset)(struct autoboot_text_in *, int);
	efi_status (EFIAPI *read_key_stroke)(struct autoboot_text_in *, struct autoboot_key *);
	void *wait_for_key;
};

static int
volume_down_held(void)
{
	struct autoboot_text_in *in = (struct autoboot_text_in *)ST->con_in;
	struct autoboot_key key;
	int down = 0;

	if (in == NULL || in->read_key_stroke == NULL) {
		return 0;
	}
	for (int i = 0; i < 30; i++) {
		while (!EFI_ERROR(in->read_key_stroke(in, &key))) {
			if (key.scan == 0x0002) {               /* SCAN_DOWN */
				down = 1;
			}
		}
		BS->stall(10000);
	}
	return down;
}

static uint64_t
autoboot_fnv(uint64_t h, const uint8_t *p, uint64_t n)
{
	for (uint64_t i = 0; i < n; i++) {
		h = (h ^ p[i]) * 0x100000001b3ULL;
	}
	return h;
}

/* N bytes of BIO from byte AT (a whole block) into DEST, whole blocks: DEST must have room for N rounded up to one */
static int
autoboot_read(efi_block_io *bio, uint64_t at, uint8_t *dest, uint64_t n)
{
	uint64_t bs = bio->media->block_size, size = (bio->media->last_block + 1) * bs, done = 0;

	n = (n + bs - 1) / bs * bs;
	if (at % bs || at > size || n > size - at) {
		return 0;
	}
	while (done < n) {
		uint64_t k = n - done < AUTOBOOT_CHUNK ? n - done : AUTOBOOT_CHUNK;

		wdt_pet();
		if (EFI_ERROR(bio->read_blocks(bio, bio->media->media_id, (at + done) / bs, k, dest + done))) {
			print("autoboot: read failed at byte %x\n", at + done);
			return 0;
		}
		done += k;
	}
	return 1;
}

/* the bundle of partition NAME into the resident area and PAYLOAD_BASE: 1 when both are there and right */
static int
autoboot_from(const char *name, struct payload_info *pi)
{
	efi_block_io *bio = partition_named(name);
	struct autoboot_header h;
	uint64_t t0 = READ_SYSREG(CNTVCT_EL0), bs, room;

	if (bio == NULL) {
		print("autoboot: no partition %s\n", name);
		return 0;
	}
	bs = bio->media->block_size;
	if (bs == 0 || bs > BLOCK_BUFFER_SIZE || AUTOBOOT_OFFSET % bs || !autoboot_read(bio, AUTOBOOT_OFFSET, block_buffer, bs)) {
		print("autoboot: %s: header not read\n", name);
		return 0;
	}
	memcpy(&h, block_buffer, sizeof(h));
	if (memcmp(h.magic, AUTOBOOT_MAGIC, 8) != 0) {
		print("autoboot: %s holds no bundle\n", name);
		return 0;
	}
	h.label[sizeof(h.label) - 1] = 0;
	if (h.version != 1 || h.header_size != sizeof(h) ||
	    autoboot_fnv(0xcbf29ce484222325ULL, (const uint8_t *)&h, __builtin_offsetof(struct autoboot_header, header_fnv)) !=
	    h.header_fnv) {
		print("autoboot: %s: the bundle's header is damaged (version %d)\n", name, (uint64_t)h.version);
		return 0;
	}
	print("autoboot: %s: %s\n", name, h.label);
	/* the resident image: where "oem ramdisk" puts it, in the window the loader's own payload gives (as "oem dsu load") */
	if (!choose_window(pi) || win_size <= RESIDENT_RD_OFFSET + RESIDENT_RD_RESERVE) {
		print("autoboot: no memory window\n");
		return 0;
	}
	room = win_size - RESIDENT_RD_OFFSET - RESIDENT_RD_RESERVE;
	if (h.resident_size == 0 || h.resident_off % bs || h.payload_off % bs ||
	    (h.resident_size + bs - 1) / bs * bs > room ||
	    h.payload_size < 8 || (h.payload_size + bs - 1) / bs * bs > PAYLOAD_MAX_SIZE) {
		print("autoboot: %s: sizes out of bounds (resident %x, payload %x)\n", name, h.resident_size, h.payload_size);
		return 0;
	}
	resident_rd_size = 0;
	if (!autoboot_read(bio, AUTOBOOT_OFFSET + h.resident_off, (uint8_t *)(win_base + RESIDENT_RD_OFFSET), h.resident_size) ||
	    autoboot_fnv(0xcbf29ce484222325ULL, (const uint8_t *)(win_base + RESIDENT_RD_OFFSET), h.resident_size) !=
	    h.resident_fnv) {
		print("autoboot: %s: the resident image is not right\n", name);
		return 0;
	}
	resident_rd_size = h.resident_size;
	/* the payload over the loader's own (nothing of it is needed any more: the loader runs from its own copy) */
	if (!autoboot_read(bio, AUTOBOOT_OFFSET + h.payload_off, (uint8_t *)PAYLOAD_BASE, h.payload_size) ||
	    autoboot_fnv(0xcbf29ce484222325ULL, (const uint8_t *)PAYLOAD_BASE, h.payload_size) != h.payload_fnv ||
	    ((struct payload_header *)PAYLOAD_BASE)->magic != 0x50554E58) {
		print("autoboot: %s: the payload is not right\n", name);
		((struct payload_header *)PAYLOAD_BASE)->magic = 0;
		resident_rd_size = 0;
		return 0;
	}
	print("autoboot: %s: resident %d + payload %d bytes in %d ms\n", name, h.resident_size, h.payload_size,
	    (READ_SYSREG(CNTVCT_EL0) - t0) / (READ_SYSREG(CNTFRQ_EL0) / 1000));
	return 1;
}

/*
 * (2026-12-12, slot b) payload entry "menu" = "TLMM:GPIO:SECONDS" (hex, decimal, decimal): this loader is the phone's
 * boot menu in slot b. It shows the choice and waits for the power button (SECONDS 0 = as long as it takes): the
 * volume keys move the selection (iOS, HyperOS). HyperOS, and a bundle that is missing or wrong, make boot_X unbootable (slot.c) and reset: the
 * bootloader then starts slot a by itself, and HyperOS's ios-hyper service script makes slot b active again, so the
 * next start shows the menu. iOS marks boot_X successful first, so that its retries are not used up by iOS's restarts.
 */
static const char *menu_slot_part;

/* (ios-hyper 12-13) the run's log into the menu's partition (slot.c menu_keep_log), once iOS is chosen */
static void
menu_keep_hook(const char *text, uint64_t len)
{
	menu_keep_log(menu_slot_part, text, len);
}

static void
menu_to_hyperos(const char *why)
{
	menu_screen_boot();
	print("ios-hyper: %s: HyperOS (Volume Up pin %d lows of %d reads)\n", why, (uint64_t)menu_up_lows, (uint64_t)menu_up_reads);
	flush_log();
	menu_note(menu_slot_part);
	if (menu_slot_part == NULL || !slot_flags(menu_slot_part, SLOT_UNBOOTABLE, SLOT_SUCCESSFUL)) {
		/*
		 * (12-12, owner scared by a menu that sat on the logo for good) no waiting here: restart anyway. The slot
		 * was not marked successful, so the bootloader counts this as a failed start and, after its retries, starts
		 * slot a (HyperOS) by itself.
		 */
		print("ios-hyper: the slot flag was not set: restarting anyway (the bootloader falls back after its retries)\n");
		flush_log();
		BS->stall(3000000);
		reboot();
		return;
	}
	BS->stall(2000000);             /* (the line above stays on the screen a moment) */
	reboot();
}

/*
 * (12-12, owner: "volume up moves the selection up, volume down down, power selects"; Select3.png adds Restart and Shut
 * Down) the menu waits for the power button, as long as it takes (SECONDS 0; a number > 0 = the selected entry starts
 * after that many seconds). Rows top to bottom: 0 HyperOS, 1 iOS, 2 Restart, 3 Shut Down; the selection starts on the
 * top row (owner 12-12) and stops at the ends. The keys come from the phone's UEFI (Qualcomm's ButtonsDxe): Volume Up /
 * Down = the up / down arrows, power = SCAN_SUSPEND as Qualcomm's own boot menu reads it (Mu's own keypad drivers: Enter,
 * long press Esc -- taken too). Every key seen is logged (the note in boot_b).
 * Returns 1 HyperOS, 2 iOS, 3 Restart, 4 Shut Down.
 */
#define MENU_POWER_SETTLE       25      /* (rounds of 20 ms: 0.5 s; owner 12-15: with 1 s a quick press needed a second try; 12-14: 1 s, was 2 s) */

static int
menu_wait(unsigned seconds)
{
	struct autoboot_text_in *in = (struct autoboot_text_in *)ST->con_in;
	struct autoboot_key key;
	int row = 0;                    /* 0 HyperOS, 1 iOS, 2 Restart, 3 Shut Down */
	int os = 1;                     /* the toggles: 0 iOS on, 1 HyperOS on, -1 both off (Restart / Shut Down selected) */
	unsigned keys = 0;

	if (!menu_screen_choice(os, 0)) {
		print("ios-hyper: no framebuffer for the menu screen: text only\n");
	}
	print("\n\n        ios-hyper\n\n        Volume Up / Down : move   Power : confirm\n        (HyperOS, iOS, Restart, Shut Down)\n\n");
	if (in != NULL && in->reset != NULL) {
		in->reset(in, 0);       /* (keys pressed before the menu showed are not choices) */
	}
	for (uint64_t t = 0; seconds == 0 || t < seconds * 50ULL; t++) {
		while (in != NULL && in->read_key_stroke != NULL && !EFI_ERROR(in->read_key_stroke(in, &key))) {
			int was = row;

			if (keys++ < 40) {
				print("ios-hyper: key scan %x char %x\n", (uint64_t)key.scan, (uint64_t)key.unicode);
			}
			if (key.scan == 0x0001 && row > 0) {            /* Volume Up: one row up */
				row--;
			} else if (key.scan == 0x0002 && row < 3) {     /* Volume Down: one row down */
				row++;
			} else if (key.scan == 0x0102 || key.scan == 0x0017 || key.unicode == 0x000d) {
				/*
				 * (2026-12-14) Not in the menu's first second: the power key held to switch the phone on comes in as
				 * a press when it is let go -- with the faster start-up (12-13) after the menu is up, so the menu chose
				 * HyperOS by itself at every power-on (the owner: "never goes to the boot menu").
				 */
				if (t < MENU_POWER_SETTLE) {
					print("ios-hyper: power in the menu's first half second: the press that switched the phone on, not a choice\n");
					continue;
				}
				return row + 1;
			}
			if (row != was) {
				os = row == 0 ? 1 : row == 1 ? 0 : -1;
				menu_screen_select(os, row >= 2 ? row - 1 : 0);
			}
		}
		wdt_pet();
		BS->stall(20000);
	}
	return row + 1;
}

/*
 * Restart / Shut Down from the menu (12-12): slot b marked successful first (not unbootable), so the bootloader neither
 * counts this as a failed start nor falls back to HyperOS -- the next start shows the menu again.
 */
static void
menu_power(int off)
{
	if (off) {
		menu_screen_black();
	} else {
		menu_screen_boot();
	}
	print("ios-hyper: %s\n", off ? "Shut Down" : "Restart");
	if (menu_slot_part != NULL) {
		slot_flags(menu_slot_part, SLOT_SUCCESSFUL, SLOT_UNBOOTABLE);
	}
	if (off) {
		menu_off_mark(menu_slot_part, 1);       /* (a cable that wakes the phone again: dark, not the menu) */
	}
	flush_log();
	menu_note(menu_slot_part);
	BS->stall(500000);
	ST->rt->reset_system(off ? 2 /* EfiResetShutdown */ : 0 /* EfiResetCold */, 0, 0, NULL);
	print("ios-hyper: the firmware did not %s: back to the menu\n", off ? "power off" : "restart");
}

static void
menu_parse(const char *m)
{
	uint64_t v;
	const char *c = m;

	if (!number_given(&c, 16, &menu_tlmm) || *c != ':') {
		menu_tlmm = 0;
		return;
	}
	c++;
	menu_gpio = number_given(&c, 10, &v) && v < 256 ? (unsigned)v : 0;
	if (*c == ':') {
		c++;
		menu_seconds = number_given(&c, 10, &v) && v <= 30 ? (unsigned)v : 0;
	}
	if (menu_gpio == 0) {
		menu_tlmm = 0;
	}
}


/*
 * (12-12) the RELEASE build of the phone's UEFI (no debug log painted on the screen) does not connect the storage's
 * partitions before a boot option asks: "autoboot: no partition boot_b" on its first try. Every handle connected,
 * drivers recursively (the shell's "connect -r"), when the partition is not there yet.
 */
static void
connect_everything(void)
{
	typedef efi_status (EFIAPI *connect_fn)(efi_handle, efi_handle *, void *, uint8_t);
	efi_handle *handles;
	uint64_t count, t0 = READ_SYSREG(CNTVCT_EL0);

	if (BS->connect_controller == NULL ||
	    EFI_ERROR(BS->locate_handle_buffer(0 /* AllHandles */, NULL, NULL, &count, &handles))) {
		print("ios-hyper: the handles could not be listed\n");
		return;
	}
	for (uint64_t i = 0; i < count; i++) {
		((connect_fn)BS->connect_controller)(handles[i], NULL, NULL, 1);
		wdt_pet();
	}
	BS->free_pool(handles);
	print("ios-hyper: %d handles connected (%d ms)\n", count,
	    (READ_SYSREG(CNTVCT_EL0) - t0) * 1000 / READ_SYSREG(CNTFRQ_EL0));
}

/*
 * (2026-12-14) Why the phone started, as Xiaomi's boot loader says it in its device tree (the firmware's configuration
 * table b1b621d5-..., which UEFI keeps): /chosen's bootargs and the boot configuration at the end of its ramdisk. HyperOS
 * started normally has "bootinfo.pureason=0x80001 bootinfo.pdreason=0x2 mtdoops.bootmode=normal
 * bootmonitor.bootmode=normal mca_log.charge_boot_mode=0" on its command line. Only these keys are said in the log (the
 * rest has serial numbers). A start by the charger -- the phone switched off with the cable in, which the charger chip
 * switches back on: the boot loader still says "normal" then (12-14 test: bootmode=normal, charge_boot_mode=0), but
 * bootinfo.pureason is 0x40010 against 0x80001 for a restart -- its low byte the PMIC's power-on reason (PON_REASON1:
 * 0x01 hard reset, 0x08 DC charger, 0x10 USB charger, 0x80 the power key). Charger bits without the power key's (or a
 * boot mode that names charging): boot_reason_probe returns 1.
 */
static uint64_t boot_pureason = ~0ULL;          /* bootinfo.pureason, ~0 when not given */
static const char *const boot_keys[] = { "androidboot.mode", "bootmonitor.bootmode", "mtdoops.bootmode",
                                          "mca_log.charge_boot_mode", "bootinfo.pureason", "bootinfo.pdreason",
                                          "androidboot.bootreason", "silent_boot.mode" };

static uint32_t
fdt_be32(const uint8_t *p)
{
	return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

/* "key=value" (a command line) or "key = \"value\"" (a boot configuration); 1 if a value says the charger started us */
static int
boot_reason_say(const char *where, const char *text, uint64_t len)
{
	int charger = 0;

	for (uint64_t i = 0; i < len; i++) {
		if (i > 0 && text[i - 1] != ' ' && text[i - 1] != '\n' && text[i - 1] != 0 && text[i - 1] != '\t') {
			continue;
		}
		for (unsigned k = 0; k < sizeof(boot_keys) / sizeof(boot_keys[0]); k++) {
			uint64_t n = str_len(boot_keys[k]), v, e;
			int charging = 0, zero = 1;

			if (i + n >= len || memcmp(text + i, boot_keys[k], n) != 0) {
				continue;
			}
			for (v = i + n; v < len && text[v] == ' '; v++) {
			}
			if (v >= len || text[v] != '=') {
				continue;
			}
			for (v++; v < len && (text[v] == ' ' || text[v] == '"'); v++) {
			}
			for (e = v; e < len && e - v < 40 && text[e] != ' ' && text[e] != '\n' && text[e] != 0 && text[e] != '"'; e++) {
			}
			print("ios-hyper: start: %s: %s=", where, boot_keys[k]);
			for (uint64_t c = v; c < e; c++) {
				put_char(text[c] >= 0x20 && text[c] < 0x7f ? text[c] : '?');
				if (c + 4 < e && memcmp(text + c, "harg", 4) == 0) {
					charging = 1;                   /* "charger", "charging", "Charger" ... */
				}
				if (text[c] != '0') {
					zero = 0;
				}
			}
			print("\n");
			if ((k <= 2 && charging) || (k == 3 && e > v && !zero)) {
				charger = 1;
			}
			if (k == 4) {                           /* bootinfo.pureason=0x...: kept for boot_reason_probe */
				const char *h = text + v;
				uint64_t value = 0;

				if (e - v > 2 && h[0] == '0' && (h[1] == 'x' || h[1] == 'X') && number_given(&h, 16, &value)) {
					boot_pureason = value;
				}
			}
		}
	}
	return charger;
}

static int
boot_reason_probe(void)
{
	static const efi_guid dtb = { 0xb1b621d5, 0xf19c, 0x41a5, { 0x83, 0x0b, 0xd9, 0x15, 0x2c, 0x69, 0xaa, 0xe0 } };
	const uint8_t *f = NULL;
	uint32_t total, off_struct, off_strings, size_struct, size_strings;
	uint64_t initrd_start = 0, initrd_end = 0;
	int depth = 0, in_chosen = 0, charger = 0;

	for (uint64_t i = 0; ST->tables != NULL && i < ST->nr_tables && i < 32; i++) {
		if (memcmp(&ST->tables[i].guid, &dtb, sizeof(dtb)) == 0) {
			f = (const uint8_t *)ST->tables[i].table;
		}
	}
	if (f == NULL || fdt_be32(f) != 0xd00dfeed) {
		print("ios-hyper: start: no device tree from the firmware%s\n", f == NULL ? "" : " (not one: no magic)");
		return 0;
	}
	total = fdt_be32(f + 4);
	off_struct = fdt_be32(f + 8);
	off_strings = fdt_be32(f + 12);
	size_strings = fdt_be32(f + 32);
	size_struct = fdt_be32(f + 36);
	if (total > (64u << 20) || off_struct >= total || size_struct > total - off_struct || off_strings >= total ||
	    size_strings > total - off_strings) {
		print("ios-hyper: start: the firmware's device tree is not sound (%d bytes)\n", (uint64_t)total);
		return 0;
	}
	for (uint32_t at = off_struct; at + 4 <= off_struct + size_struct;) {
		uint32_t token = fdt_be32(f + at);

		at += 4;
		if (token == 1) {                       /* FDT_BEGIN_NODE: the name, NUL-ended, padded to 4 */
			const char *name = (const char *)f + at;
			uint32_t n = 0;

			while (at + n < off_struct + size_struct && name[n] != 0) {
				n++;
			}
			depth++;
			in_chosen = depth == 2 && n == 6 && memcmp(name, "chosen", 6) == 0;
			at += (n + 4) & ~3u;
		} else if (token == 2) {                /* FDT_END_NODE */
			if (in_chosen && depth == 2) {
				break;
			}
			depth--;
		} else if (token == 3) {                /* FDT_PROP: length, name's offset, the value padded to 4 */
			uint32_t len, nameoff;
			const char *pname;
			const uint8_t *v;

			if (at + 8 > off_struct + size_struct) {
				break;
			}
			len = fdt_be32(f + at);
			nameoff = fdt_be32(f + at + 4);
			at += 8;
			if (len > off_struct + size_struct - at || nameoff >= size_strings) {
				break;
			}
			v = f + at;
			at += (len + 3) & ~3u;
			if (!in_chosen || depth != 2) {
				continue;
			}
			pname = (const char *)f + off_strings + nameoff;
			if (str_eq(pname, "bootargs")) {
				charger |= boot_reason_say("bootargs", (const char *)v, len);
			} else if (str_eq(pname, "linux,initrd-start") && (len == 4 || len == 8)) {
				initrd_start = len == 4 ? fdt_be32(v) : (uint64_t)fdt_be32(v) << 32 | fdt_be32(v + 4);
			} else if (str_eq(pname, "linux,initrd-end") && (len == 4 || len == 8)) {
				initrd_end = len == 4 ? fdt_be32(v) : (uint64_t)fdt_be32(v) << 32 | fdt_be32(v + 4);
			}
		} else if (token == 4) {                /* FDT_NOP */
		} else {                                /* FDT_END, or not a device tree any more */
			break;
		}
	}
	if (initrd_start != 0 && initrd_end > initrd_start && initrd_end - initrd_start <= (256u << 20)) {
		uint64_t tail = initrd_end - initrd_start < 65536 ? initrd_end - initrd_start : 65536;

		charger |= boot_reason_say("bootconfig", (const char *)(uintptr_t)(initrd_end - tail), tail);
	}
	if (boot_pureason != ~0ULL && (boot_pureason & 0x18) != 0 && (boot_pureason & 0x80) == 0) {
		charger = 1;
	}
	print("ios-hyper: start: %s\n", charger ? "BY THE CHARGER (the phone was off, the cable in)" : "not by the charger");
	return charger;
}

/*
 * (2026-12-14) Is the USB cable in? Read from the charger in the PMIH010X (SPMI bus 1, slave 7), whose USB input block
 * (0x2900: type 0x02 charger, subtype 0xc1) has the input's real-time status at 0x10: 0x11 with the cable in, 0x04 the
 * moment it comes out (read on the owner's phone under HyperOS, cable out and in again). Bit 4 is the plug-in. Through
 * the PMIC arbiter's observer (version 8: SoC file spmi { core 0x0c400000, channel-map 0x0c403000, observer 0x0c4c0000 },
 * drivers/board/spmi.h), reads only; the region is inside the firmware's AOSS device mapping (0x0b000000, 64 MB). The
 * charger blocks belong to the audio DSP's charger firmware: nothing here writes them. Returns 1 in, 0 out, -1 when it
 * cannot be told (no version 8 arbiter, no such channel, a block that is not the one read under HyperOS, a transfer that
 * fails) -- then the menu does what it did before it could tell.
 */
#define CABLE_ARB_CORE          0x0c400000ULL
#define CABLE_ARB_MAP           0x0c403000ULL
#define CABLE_ARB_OBSERVER      0x0c4c0000ULL
#define CABLE_PPID              0x729           /* slave 7, peripheral 0x29: the USB input */
#define CABLE_USBIN_PLUGIN      0x10

static uint64_t cable_observer;                 /* the channel's read registers, once found; 1 = looked, none */
/* (read only on the way to the dark screen -- Shut Down, a start by the charger: an ordinary start never reads it) */

static int
cable_read(uint8_t reg, uint8_t *v)
{
	volatile uint32_t *ch = (volatile uint32_t *)(uintptr_t)cable_observer;
	uint64_t t0 = READ_SYSREG(CNTVCT_EL0), limit = READ_SYSREG(CNTFRQ_EL0) / 500;      /* 2 ms */
	uint32_t status;

	ch[0] = (1u << 27) | (uint32_t)reg << 4;        /* extended register read long, 1 byte */
	do {
		status = ch[2];
	} while (!(status & 1) && READ_SYSREG(CNTVCT_EL0) - t0 < limit);
	if (status != 1) {
		return 0;                               /* not done, or failed / denied / dropped */
	}
	*v = (uint8_t)ch[6];
	return 1;
}

static int
cable_in(void)
{
	uint8_t type = 0, subtype = 0, rt = 0;

	if (cable_observer == 0) {
		uint32_t version = *(volatile uint32_t *)(uintptr_t)CABLE_ARB_CORE;
		uint32_t bus0 = *(volatile uint32_t *)(uintptr_t)(CABLE_ARB_CORE + 4) & 0x1fff;
		uint32_t bus1 = *(volatile uint32_t *)(uintptr_t)(CABLE_ARB_CORE + 8) & 0x1fff;

		cable_observer = 1;
		if (version < 0x80000000u || bus0 + bus1 > 0x2000) {
			print("ios-hyper: cable: arbiter version %x: not read\n", (uint64_t)version);
			return -1;
		}
		for (uint32_t n = bus0; n < bus0 + bus1; n++) {
			if ((*(volatile uint32_t *)(uintptr_t)(CABLE_ARB_MAP + 4ULL * n) & 0xfff) == CABLE_PPID) {
				cable_observer = CABLE_ARB_OBSERVER + 0x20ULL * n;
				break;
			}
		}
		if (cable_observer == 1) {
			print("ios-hyper: cable: no channel for the USB input among %d\n", (uint64_t)bus1);
			return -1;
		}
		if (!cable_read(0x04, &type) || !cable_read(0x05, &subtype) || type != 0x02 || subtype != 0xc1) {
			print("ios-hyper: cable: the block is type %x subtype %x, not the USB input: not read\n",
			    (uint64_t)type, (uint64_t)subtype);
			cable_observer = 1;
			return -1;
		}
	}
	if (cable_observer == 1 || !cable_read(0x10, &rt)) {
		return -1;
	}
	return (rt & CABLE_USBIN_PLUGIN) != 0;
}

/*
 * (2026-12-14) Switched on by the charger: what Android's charging screen does, without one. The screen black (the panel is
 * OLED: black is off), nothing started. Power (after the 0.5 s the menu also waits, MENU_POWER_SETTLE): the menu. The cable
 * out, if the firmware says so (Qualcomm's ChargerEx protocol, read only), or 30 minutes with no key: the phone off again
 * (a cable still in switches it back on: dark again). Returns only for Power.
 */
#define CHARGER_STANDBY_ROUNDS  (30ULL * 60 * 50)       /* rounds of 20 ms: 30 minutes (the cable not known) */
#define CHARGER_STANDBY_KNOWN   (12ULL * 3600 * 50)     /* 12 hours: the cable known, its removal ends it */

static void
charger_standby(void)
{
	static const efi_guid charger_ex_guid = QCOM_CHARGER_EX_GUID;
	struct autoboot_text_in *in = (struct autoboot_text_in *)ST->con_in;
	struct autoboot_key key;
	efi_charger_ex *ex = NULL;
	efi_status s = BS->locate_protocol(&charger_ex_guid, NULL, (void **)&ex);
	unsigned out = 0, keys = 0;
	uint8_t plugged = 1;

	if (EFI_ERROR(s) || ex == NULL || ex->get_charger_presence == NULL) {
		ex = NULL;
	} else if (EFI_ERROR(ex->get_charger_presence(ex, &plugged))) {
		ex = NULL;
	}
	int cable = cable_in();
	uint64_t rounds = cable >= 0 || ex != NULL ? CHARGER_STANDBY_KNOWN : CHARGER_STANDBY_ROUNDS;

	print("ios-hyper: charging, the screen dark: Power for the menu; %s\n", cable >= 0 ?
	    (cable ? "the cable is in (the charger chip says), its removal switches the phone off" : "the charger chip says NO cable") :
	    ex != NULL ? (plugged ? "the cable is in (the firmware says), its removal switches the phone off" :
	    "the firmware says NO cable") : "whether the cable is in is not known: off again after 30 minutes");
	menu_screen_black();
	if (in != NULL && in->reset != NULL) {
		in->reset(in, 0);
	}
	for (uint64_t t = 0; t < rounds; t++) {
		while (in != NULL && in->read_key_stroke != NULL && !EFI_ERROR(in->read_key_stroke(in, &key))) {
			if (keys++ < 20) {
				print("ios-hyper: charging: key scan %x char %x\n", (uint64_t)key.scan, (uint64_t)key.unicode);
			}
			if ((key.scan == 0x0102 || key.scan == 0x0017 || key.unicode == 0x000d) && t >= MENU_POWER_SETTLE) {
				print("ios-hyper: charging: Power: the menu\n");
				menu_rear_back();
				return;
			}
		}
		if ((cable >= 0 || ex != NULL) && t % 50 == 0) {
			plugged = 1;
			if (cable >= 0) {
				plugged = cable_in() != 0;      /* (-1, a read that failed: taken as in) */
			} else if (EFI_ERROR(ex->get_charger_presence(ex, &plugged))) {
				plugged = 1;
			}
			if (!plugged) {
				if (++out >= 2) {
					print("ios-hyper: charging: the cable is out: off\n");
					menu_power(1);
				}
			} else {
				out = 0;
			}
		}
		wdt_pet();
		BS->stall(20000);
	}
	print("ios-hyper: charging: %s without a key: off\n", rounds == CHARGER_STANDBY_ROUNDS ? "30 minutes" : "12 hours");
	menu_power(1);
}

/* 1 when a bundle was loaded and its payload is ready for run_kernel() */
static int
autoboot(struct payload_info *pi)
{
	char name[40], first[40];
	const char *p = pi->autoboot;

	first[0] = 0;
	if (pi->menu != NULL) {
		menu_seconds = 0;
		menu_parse(pi->menu);
		{
			unsigned k = 0;

			while (p[k] != 0 && p[k] != ',' && k + 1 < sizeof(first)) {
				first[k] = p[k];
				k++;
			}
			first[k] = 0;
			menu_slot_part = first;
		}
		print("ios-hyper boot menu (%s): Volume Up pin %s\n", first, menu_tlmm ? "read" : "not given");
		if (partition_named(first) == NULL) {
			print("ios-hyper: no partition %s yet: connecting the UEFI's drivers\n", first);
			connect_everything();
			print("ios-hyper: partition %s %s\n", first, partition_named(first) != NULL ? "found" : "STILL MISSING");
		}

		{
			/*
			 * Switched on by the charger after the menu or iOS switched the phone off: no menu on a phone its owner
			 * switched off (Xiaomi's boot loader says "normal"). The same start reason without the mark is a restart of
			 * HyperOS with the cable in (or the cable into a phone HyperOS switched off): the menu.
			 */
			int off_mark = menu_off_mark(first, 0);
			int by_charger = boot_reason_probe();

			print("ios-hyper: start: the menu %s switch the phone off before\n", off_mark ? "DID" : "did not");
			/*
			 * (2026-12-14, menu27: a phone switched off by the menu, then switched on by its power key with no cable,
			 * went dark and off again at every try -- Xiaomi's start reason is the charger's for the key as well, the
			 * charger having been the last thing the PMIC saw; the owner had to plug a cable in to get the menu) the
			 * cable out: no charger can have switched the phone on: the menu.
			 */
			if (by_charger && off_mark && cable_in() == 0) {
				print("ios-hyper: start: the cable is OUT: the power key, not the charger: the menu\n");
			} else if (by_charger && off_mark) {
				charger_standby();
			}
		}

		int chosen = 0;

		if (menu_next_ios(first)) {
			print("ios-hyper: Restart to iOS (asked for in HyperOS): no menu\n");
			menu_screen_boot();
			chosen = 1;
		}
		while (!chosen) {
			switch (menu_wait(menu_seconds)) {
			case 1:
				menu_to_hyperos("HyperOS chosen");
				return 0;
			case 2:
				print("ios-hyper: iOS chosen\n");
				menu_screen_boot();
				chosen = 1;
				break;
			case 3:
				menu_power(0);          /* (returns only when the firmware could not: the menu again) */
				break;
			case 4:
				/*
				 * (2026-12-14, owner: "why go through the boot sequence to bring us right back to that menu with the
				 * screen off") the cable in: dark right here -- off, the charger would switch the phone back on into
				 * the same dark screen. The cable out (or not known): off.
				 */
				if (cable_in() == 1) {
					print("ios-hyper: Shut Down with the cable in: dark here, no power cycle\n");
					if (menu_slot_part != NULL) {
						slot_flags(menu_slot_part, SLOT_SUCCESSFUL, SLOT_UNBOOTABLE);
					}
					flush_log();
					menu_note(menu_slot_part);
					charger_standby();      /* (returns for Power: the menu again) */
					break;
				}
				menu_power(1);
				break;
			default:
				chosen = 1;
				break;
			}
		}
	} else if (volume_down_held()) {
		print("autoboot: Volume Down held: not started (USB)\n");
		return 0;
	}
	while (*p != 0) {
		unsigned k = 0;

		while (*p != 0 && *p != ',' && k + 1 < sizeof(name)) {
			name[k++] = *p++;
		}
		name[k] = 0;
		while (*p == ',') {
			p++;
		}
		if (k > 0 && autoboot_from(name, pi)) {
			if (pi->menu != NULL) {
				/* (successful before the run: iOS's own restarts come back here, not to HyperOS) */
				slot_flags(first, SLOT_SUCCESSFUL, SLOT_UNBOOTABLE);
				print("ios-hyper: iOS (Volume Up pin %d lows of %d reads)\n", (uint64_t)menu_up_lows, (uint64_t)menu_up_reads);
				menu_note(first);
				log_keep_hook = menu_keep_hook;      /* (the loader's log at the jump, the kernel's if it comes back: 93 MiB) */
			}
			return 1;
		}
	}
	if (pi->menu != NULL) {
		print("ios-hyper: no iOS bundle that is right\n");
		menu_screen_line(&art_no_ios);
		BS->stall(3000000);
		menu_to_hyperos("no bundle");
	}
	return 0;
}
