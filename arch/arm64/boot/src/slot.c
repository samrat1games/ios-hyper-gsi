/* Part of the loader (included by loader.c, not compiled alone): the A/B slot flags of one GPT entry, and the boot menu's keys. */
/* ------------------------------------------------------------------------ */
/* Slot flags (popsicle 2026-12-12)                                         */

/*
 * Qualcomm's bootloader keeps a slot's state in the attributes of its GPT entries (read on popsicle 12-12 from both
 * slots): bits 48-49 priority, 50 active, 51-53 retries left, 54 boot successful, 55 unbootable. Android's boot
 * control service makes a slot active (all of its entries, the boot LUN); the bootloader, finding the active slot's
 * boot_X unbootable, makes the other one active by itself -- what it did on 12-12 after a recovery that did not start.
 *
 * So this loader, started from slot b, needs to change one entry only: boot_b's. slot_flags("boot_b", set, clear)
 * changes those bits in the primary GPT and in the backup, each with its CRCs, and reads both back. Nothing else of
 * the table is touched; an entry that already has the bits is not written.
 */

#define SLOT_PRIORITY_SHIFT     48
#define SLOT_ACTIVE             (1ULL << 50)
#define SLOT_RETRY_SHIFT        51
#define SLOT_SUCCESSFUL         (1ULL << 54)
#define SLOT_UNBOOTABLE         (1ULL << 55)

static uint8_t slot_buf[0x10000] __attribute__((aligned(0x1000)));     /* one GPT: header block + up to 60 KB of table */

static uint32_t
slot_crc32(const uint8_t *p, uint64_t n)
{
	uint32_t c = 0xffffffffu;

	for (uint64_t i = 0; i < n; i++) {
		c ^= p[i];
		for (int k = 0; k < 8; k++) {
			c = (c >> 1) ^ (0xedb88320u & (0u - (c & 1)));
		}
	}
	return ~c;
}

/* the entry's name (UTF-16LE, 36 letters) is NAME? */
static int
slot_name_is(const uint8_t *e, const char *name)
{
	unsigned k = 0;

	for (; k < 36 && name[k] != 0; k++) {
		if (e[56 + 2 * k] != (uint8_t)name[k] || e[57 + 2 * k] != 0) {
			return 0;
		}
	}
	return k < 36 && e[56 + 2 * k] == 0 && e[57 + 2 * k] == 0;
}

/*
 * One GPT of BIO, its header at block HLBA: the entry NAME's attributes made (attr & ~clear) | set. 1: done or already
 * so, 0: no such entry here, -1: something wrong (said).
 */
static int
slot_flags_one(efi_block_io *bio, uint64_t hlba, const char *name, uint64_t set, uint64_t clear, const char *which)
{
	uint64_t bs = bio->media->block_size, elba, count, esize, bytes, rd;
	uint8_t header[512], *ents = slot_buf + 0x1000;
	uint32_t hsize;

	if (bs < 512 || bs > 0x1000 || EFI_ERROR(bio->read_blocks(bio, bio->media->media_id, hlba, bs, slot_buf)) ||
	    memcmp(slot_buf, "EFI PART", 8) != 0) {
		return 0;
	}
	memcpy(header, slot_buf, sizeof(header));
	hsize = *(uint32_t *)(header + 12);
	elba = *(uint64_t *)(header + 72);
	count = *(uint32_t *)(header + 80);
	esize = *(uint32_t *)(header + 84);
	bytes = count * esize;
	rd = (bytes + bs - 1) / bs * bs;
	if (hsize < 92 || hsize > sizeof(header) || esize < 128 || bytes == 0 || rd > sizeof(slot_buf) - 0x1000) {
		print("slot: %s GPT: header size %d, table %d bytes: left alone\n", which, (uint64_t)hsize, bytes);
		return -1;
	}
	{
		uint8_t h2[512];
		uint32_t want = *(uint32_t *)(header + 16);

		memcpy(h2, header, sizeof(h2));
		*(uint32_t *)(h2 + 16) = 0;
		if (slot_crc32(h2, hsize) != want) {
			print("slot: %s GPT header crc wrong: left alone\n", which);
			return -1;
		}
	}
	if (EFI_ERROR(bio->read_blocks(bio, bio->media->media_id, elba, rd, ents)) ||
	    slot_crc32(ents, bytes) != *(uint32_t *)(header + 88)) {
		print("slot: %s GPT table not read, or its crc wrong: left alone\n", which);
		return -1;
	}
	for (uint64_t i = 0; i < count; i++) {
		uint8_t *e = ents + i * esize;
		uint64_t attr, now;

		if (!slot_name_is(e, name)) {
			continue;
		}
		memcpy(&attr, e + 48, 8);
		now = (attr & ~clear) | set;
		print("slot: %s GPT %s attributes %x -> %x\n", which, name, attr, now);
		if (now == attr) {
			return 1;
		}
		memcpy(e + 48, &now, 8);
		*(uint32_t *)(header + 88) = slot_crc32(ents, bytes);
		*(uint32_t *)(header + 16) = 0;
		*(uint32_t *)(header + 16) = slot_crc32(header, hsize);
		/* the table first, then the header that vouches for it */
		if (EFI_ERROR(bio->write_blocks(bio, bio->media->media_id, elba, rd, ents))) {
			print("slot: %s GPT table NOT written\n", which);
			return -1;
		}
		/* (the header block as it is on the flash, the new header over its first bytes) */
		if (EFI_ERROR(bio->read_blocks(bio, bio->media->media_id, hlba, bs, slot_buf))) {
			print("slot: %s GPT header block not read again: the table is written, the header NOT\n", which);
			return -1;
		}
		memcpy(slot_buf, header, hsize);
		if (EFI_ERROR(bio->write_blocks(bio, bio->media->media_id, hlba, bs, slot_buf))) {
			print("slot: %s GPT header NOT written\n", which);
			return -1;
		}
		if (bio->flush_blocks != NULL) {
			bio->flush_blocks(bio);
		}
		/* read back */
		if (EFI_ERROR(bio->read_blocks(bio, bio->media->media_id, elba, rd, ents)) ||
		    memcmp(ents + i * esize + 48, &now, 8) != 0 || slot_crc32(ents, bytes) != *(uint32_t *)(header + 88)) {
			print("slot: %s GPT read back WRONG\n", which);
			return -1;
		}
		return 1;
	}
	return 0;
}

/* every raw unit: the one whose GPT has NAME gets SET / CLEAR in both of its tables. 1 when both were done */
static int
slot_flags(const char *name, uint64_t set, uint64_t clear)
{
	static const efi_guid blk_guid = EFI_BLOCK_IO_GUID;
	efi_handle *handles;
	uint64_t count;
	int result = 0;

	if (!hc_list_is_uefis()) {
		print("slot: the storage is not UEFI's now: not written\n");
		return 0;
	}
	if (EFI_ERROR(BS->locate_handle_buffer(ByProtocol, &blk_guid, NULL, &count, &handles))) {
		return 0;
	}
	for (uint64_t i = 0; i < count && result == 0; i++) {
		efi_block_io *bio;
		int p, b;

		if (EFI_ERROR(BS->handle_protocol(handles[i], &blk_guid, (void **)&bio)) || bio->media->logical ||
		    bio->media->read_only) {
			continue;
		}
		p = slot_flags_one(bio, 1, name, set, clear, "primary");
		if (p == 0) {
			continue;                       /* not this unit */
		}
		if (p < 0) {
			result = -1;
			break;
		}
		{
			uint64_t backup = *(uint64_t *)(slot_buf + 32);        /* (the primary header just read: its AlternateLBA) */

			if (backup == 0 || backup > bio->media->last_block) {
				backup = bio->media->last_block;
			}
			b = slot_flags_one(bio, backup, name, set, clear, "backup");
		}
		result = b > 0 ? 1 : -1;
	}
	BS->free_pool(handles);
	if (result == 0) {
		print("slot: no GPT entry %s\n", name);
	}
	return result > 0;
}

/*
 * Volume Up on popsicle: a pin of the SoC (TLMM GPIO n, low while pressed; payload entry "menu" says where), read
 * directly -- the keys of the phone's UEFI are not needed for it. 0 when no pin was given.
 */
static uint64_t menu_tlmm;
static unsigned menu_gpio, menu_seconds;

static int menu_up_released;     /* the pin was seen high once: only then is a low a press (12-12 menu1 went to HyperOS at once) */
static unsigned menu_up_reads, menu_up_lows;

/* (unused since menu20's own key reading in autoboot.c: kept for a board without it) */
static int __attribute__((unused))
volume_up_pressed(void)
{
	int low;

	if (menu_tlmm == 0) {
		return 0;
	}
	low = (*(volatile uint32_t *)(uintptr_t)(menu_tlmm + 0x1000ULL * menu_gpio + 4) & 1) == 0;
	menu_up_reads++;
	menu_up_lows += low;
	if (menu_up_reads == 1) {
		print("ios-hyper: Volume Up pin first read %s (cfg %x)\n", low ? "LOW" : "high",
		    (uint64_t)*(volatile uint32_t *)(uintptr_t)(menu_tlmm + 0x1000ULL * menu_gpio));
	}
	if (!low) {
		menu_up_released = 1;
		return 0;
	}
	return menu_up_released;
}

/*
 * The menu's own log, for the next HyperOS start to read (popsicle has no logdump partition): the loader's log
 * buffer written into the menu's partition at 92 MiB (after the bundle, before the end at 96 MiB): "IOSHLOG1",
 * a 32-bit length, the text. Read from HyperOS: dd if=/dev/block/by-name/boot_b bs=1M skip=92 count=1 | strings
 */
#define MENU_NOTE_OFFSET        (92ULL << 20)

static void
menu_note(const char *part)
{
	efi_block_io *bio = part != NULL ? partition_named(part) : NULL;
	static uint8_t note[sizeof(log_buf) + 4096] __attribute__((aligned(4096)));
	uint64_t bs, n;

	if (bio == NULL || !hc_list_is_uefis()) {
		return;
	}
	bs = bio->media->block_size;
	n = 12 + log_len;
	if (bs == 0 || bs > 4096 || MENU_NOTE_OFFSET % bs || (bio->media->last_block + 1) * bs < MENU_NOTE_OFFSET + sizeof(note)) {
		return;
	}
	memset(note, 0, sizeof(note));
	memcpy(note, "IOSHLOG1", 8);
	*(uint32_t *)(note + 8) = log_len;
	memcpy(note + 12, log_buf, log_len);
	n = (n + bs - 1) / bs * bs;
	bio->write_blocks(bio, bio->media->media_id, MENU_NOTE_OFFSET / bs, n, note);
	if (bio->flush_blocks != NULL) {
		bio->flush_blocks(bio);
	}
}

/*
 * (ios-hyper 12-13) The last run's whole log -- the loader's, then the kernel's if it came back or hung -- in the menu's
 * partition at 93 MiB, up to the wish block at 95 MiB: "IOSHLOG2", a 32-bit length, the text. popsicle has no logdump
 * partition, so a crash on a phone other than the developer's left nothing to read. Longer than its 2 MiB: the first
 * 256 KB (the loader's part, the storage found or not) and the end (where the kernel stopped). Read from HyperOS:
 *   dd if=/dev/block/by-name/boot_b bs=1M skip=93 count=2 | strings
 */
#define MENU_KEEP_OFFSET        (93ULL << 20)
#define MENU_KEEP_SIZE          (2ULL << 20)

static void
menu_keep_log(const char *part, const char *text, uint64_t len)
{
	/* (the storage service's buffer: idle here -- before the kernel starts, after it came back) */
	uint8_t *keep = block_buffer;
	static const char cut[] = "\n[... the middle of the log left out: too long for its 2 MiB ...]\n";
	const uint64_t room = MENU_KEEP_SIZE - 12, head = 256u << 10;
	efi_block_io *bio = part != NULL ? partition_named(part) : NULL;
	uint64_t bs, n;

	if (bio == NULL || text == NULL || !hc_list_is_uefis()) {
		return;
	}
	bs = bio->media->block_size;
	if (bs == 0 || bs > 4096 || MENU_KEEP_OFFSET % bs || (bio->media->last_block + 1) * bs < MENU_KEEP_OFFSET + MENU_KEEP_SIZE) {
		return;
	}
	_Static_assert(MENU_KEEP_SIZE <= BLOCK_BUFFER_SIZE, "the log's room in the block buffer");
	memset(keep, 0, MENU_KEEP_SIZE);
	memcpy(keep, "IOSHLOG2", 8);
	if (len <= room) {
		memcpy(keep + 12, text, len);
		n = len;
	} else {
		uint64_t tail = room - head - (sizeof(cut) - 1);

		memcpy(keep + 12, text, head);
		memcpy(keep + 12 + head, cut, sizeof(cut) - 1);
		memcpy(keep + 12 + head + sizeof(cut) - 1, text + len - tail, tail);
		n = room;
	}
	*(uint32_t *)(keep + 8) = (uint32_t)n;
	n = (12 + n + bs - 1) / bs * bs;
	bio->write_blocks(bio, bio->media->media_id, MENU_KEEP_OFFSET / bs, n, keep);
	if (bio->flush_blocks != NULL) {
		bio->flush_blocks(bio);
	}
}

/*
 * (12-12, "Restart to iOS" in HyperOS) a one-time wish for the next start, in the menu's partition at 95 MiB (after the
 * note's 32 KB at 92 MiB; boot_b's AVB hash covers only its first ~3 MB, its footer is in the last 64 bytes): a block
 * starting "IOSHNEXTios" = start iOS without the menu. HyperOS's restart-to-ios.sh writes it; the menu erases it
 * BEFORE using it, so it counts once (a restart of iOS comes back to the menu). 1 = iOS was asked for (and erased).
 */
#define MENU_NEXT_OFFSET        (95ULL << 20)

static int
menu_next_ios(const char *part)
{
	efi_block_io *bio = part != NULL ? partition_named(part) : NULL;
	static uint8_t blk[4096] __attribute__((aligned(4096)));
	uint64_t bs;

	if (bio == NULL || !hc_list_is_uefis()) {
		return 0;
	}
	bs = bio->media->block_size;
	if (bs == 0 || bs > sizeof(blk) || MENU_NEXT_OFFSET % bs || (bio->media->last_block + 1) * bs < MENU_NEXT_OFFSET + bs) {
		return 0;
	}
	if (EFI_ERROR(bio->read_blocks(bio, bio->media->media_id, MENU_NEXT_OFFSET / bs, bs, blk)) ||
	    memcmp(blk, "IOSHNEXTios", 11) != 0) {
		return 0;
	}
	memset(blk, 0, bs);
	if (EFI_ERROR(bio->write_blocks(bio, bio->media->media_id, MENU_NEXT_OFFSET / bs, bs, blk))) {
		print("ios-hyper: next start = iOS, but the wish could not be erased: the menu instead\n");
		return 0;
	}
	if (bio->flush_blocks != NULL) {
		bio->flush_blocks(bio);
	}
	return 1;
}

/*
 * (2026-12-14) "The menu switched the phone off": a block at 95 MiB + 4 KB (after the wish's) starting "IOSHOFF1", written
 * right before the menu's Shut Down or iOS's switches the phone off, erased at the next start whatever it is. Xiaomi's
 * boot loader says the same (bootinfo.pureason=0x40010 pdreason=0x2) of a restart of HyperOS with the cable in as of the
 * cable waking a phone that was switched off: only this mark tells the two apart. set 1: write it; set 0: read and erase
 * it, 1 if it was there.
 */
#define MENU_OFF_OFFSET         ((95ULL << 20) + 4096)

static int
menu_off_mark(const char *part, int set)
{
	efi_block_io *bio = part != NULL ? partition_named(part) : NULL;
	static uint8_t blk[4096] __attribute__((aligned(4096)));
	uint64_t bs;
	int was;

	if (bio == NULL || !hc_list_is_uefis()) {
		return 0;
	}
	bs = bio->media->block_size;
	if (bs == 0 || bs > sizeof(blk) || MENU_OFF_OFFSET % bs || (bio->media->last_block + 1) * bs < MENU_OFF_OFFSET + bs) {
		return 0;
	}
	if (set) {
		memset(blk, 0, bs);
		memcpy(blk, "IOSHOFF1", 8);
		was = 1;
	} else {
		if (EFI_ERROR(bio->read_blocks(bio, bio->media->media_id, MENU_OFF_OFFSET / bs, bs, blk))) {
			return 0;
		}
		was = memcmp(blk, "IOSHOFF1", 8) == 0;
		if (!was) {
			return 0;               /* (nothing to erase: no write) */
		}
		memset(blk, 0, bs);
	}
	if (EFI_ERROR(bio->write_blocks(bio, bio->media->media_id, MENU_OFF_OFFSET / bs, bs, blk))) {
		print("ios-hyper: the switched-off mark could not be %s\n", set ? "written" : "erased");
		return set ? 0 : was;
	}
	if (bio->flush_blocks != NULL) {
		bio->flush_blocks(bio);
	}
	return was;
}
