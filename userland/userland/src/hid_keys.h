/*
 * The keys of a HID keyboard: what its report descriptor says of its input reports, and which keys each report has
 * down. Plain C with nothing of Darwin's in it: the host's test (workbench/hid_keys_test.c) compiles it as it is.
 *
 * Only usages that are keys are kept: page 7 (the keyboard) and page 12 (the consumer keys: volume, play, brightness).
 * The descriptor and the reports come from outside the phone: every length is checked, what does not fit is left out.
 */
#ifndef HID_KEYS_H
#define HID_KEYS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define HID_KEYS_FIELDS         48
#define HID_KEYS_LIST           32      /* usages named one by one for one field */
#define HID_KEYS_DOWN           32      /* keys down at once, of one report */
#define HID_KEYS_REPORTS        8       /* reports (by ID) with keys in them */
#define HID_KEYS_STACK          4

struct hid_field {
	uint8_t report;                 /* its report's ID, 0 when the device has none */
	bool array;                     /* each item holds a usage's index; else each bit is one usage */
	uint16_t page;
	uint32_t bit, size, count;      /* where in the report (after the ID), an item's bits, how many */
	int32_t minimum;                /* (array) the value that stands for the first usage */
	uint16_t first, last;           /* the usages, a range ... */
	uint16_t listed, list[HID_KEYS_LIST];   /* ... or one by one */
};

struct hid_keys {
	bool ids;                       /* reports begin with their ID */
	unsigned fields;
	struct hid_field field[HID_KEYS_FIELDS];
	struct {
		bool used;
		uint8_t report;
		unsigned count;
		uint32_t key[HID_KEYS_DOWN];    /* page << 16 | usage */
	} down[HID_KEYS_REPORTS];
};

typedef void (*hid_key_fn)(void *context, uint16_t page, uint16_t usage, bool down);

static bool
hid_page_is_keys(uint32_t page)
{
	return page == 0x07 || page == 0x0c;
}

/* what a descriptor says; false: not one that reads. Fields with no keys in them only take their place. */
static bool
hid_keys_parse(struct hid_keys *k, const uint8_t *d, size_t length)
{
	struct global {
		uint32_t page, size, count, report;
		int32_t minimum;
	} g = { 0 }, stack[HID_KEYS_STACK];
	struct {
		uint8_t report;
		uint32_t bits;
	} at[16] = { { 0 } };
	unsigned pushed = 0, reports = 0;
	uint32_t list[HID_KEYS_LIST], listed = 0, first = 0, last = 0;
	bool range = false;

	memset(k, 0, sizeof(*k));
	for (size_t i = 0; i < length;) {
		uint8_t prefix = d[i++];
		unsigned n = prefix & 3, item = prefix & 0xfc;
		uint32_t value = 0;
		int32_t number;

		if (prefix == 0xfe) {           /* a long item: its length, its tag, its bytes */
			if (i + 2 > length || (size_t)d[i] + 2 > length - i) {
				return false;
			}
			i += (size_t)d[i] + 2;
			continue;
		}
		n = n == 3 ? 4 : n;
		if (n > length - i) {
			return false;
		}
		for (unsigned b = 0; b < n; b++) {
			value |= (uint32_t)d[i + b] << (8 * b);
		}
		number = n == 1 ? (int8_t)value : n == 2 ? (int16_t)value : (int32_t)value;
		i += n;
		switch (item) {
		case 0x04: g.page = value; break;
		case 0x14: g.minimum = number; break;
		case 0x74: g.size = value; break;
		case 0x94: g.count = value; break;
		case 0x84:
			if (value == 0 || value > 255) {
				return false;
			}
			g.report = value;
			k->ids = true;
			break;
		case 0xa4:
			if (pushed == HID_KEYS_STACK) {
				return false;
			}
			stack[pushed++] = g;
			break;
		case 0xb4:
			if (pushed == 0) {
				return false;
			}
			g = stack[--pushed];
			break;
		case 0x08:                      /* (a usage of four bytes names its page as well) */
			if (n == 4) {
				g.page = value >> 16;
			}
			if (listed < HID_KEYS_LIST) {
				list[listed++] = value & 0xffff;
			}
			break;
		case 0x18: first = value & 0xffff; range = true; break;
		case 0x28: last = value & 0xffff; range = true; break;
		case 0x80: {                    /* Input: constant is bit 0, variable bit 1 */
			unsigned r = 0;
			uint32_t bits;

			if (g.size > 32 || g.count > 4096) {
				return false;
			}
			while (r < reports && at[r].report != g.report) {
				r++;
			}
			if (r == reports) {
				if (reports == sizeof(at) / sizeof(at[0])) {
					return false;
				}
				at[reports++].report = (uint8_t)g.report;
			}
			bits = g.size * g.count;
			if (!(value & 1) && hid_page_is_keys(g.page) && g.size != 0 && k->fields < HID_KEYS_FIELDS &&
			    (listed != 0 || (range && last >= first))) {
				struct hid_field *f = &k->field[k->fields++];

				f->report = (uint8_t)g.report;
				f->array = !(value & 2);
				f->page = (uint16_t)g.page;
				f->bit = at[r].bits;
				f->size = g.size;
				f->count = g.count;
				f->minimum = g.minimum;
				f->first = (uint16_t)first;
				f->last = (uint16_t)last;
				f->listed = range ? 0 : (uint16_t)listed;
				for (unsigned u = 0; u < listed && !range; u++) {
					f->list[u] = (uint16_t)list[u];
				}
			}
			at[r].bits += bits;
			if (at[r].bits > 65536) {
				return false;
			}
		}
		/* FALLTHROUGH */
		case 0x90: case 0xb0: case 0xa0: case 0xc0:     /* Output, Feature, Collection, End: what was local is over */
			listed = 0;
			first = last = 0;
			range = false;
			break;
		default:
			break;
		}
	}
	return true;
}

/* the usage that stands at INDEX of a field's; 0: none */
static uint16_t
hid_field_usage(const struct hid_field *f, uint32_t index)
{
	if (f->listed != 0) {
		/* (fewer usages than items: the last one is the rest's) */
		return f->list[index < f->listed ? index : f->listed - 1u];
	}
	return index <= (uint32_t)(f->last - f->first) ? (uint16_t)(f->first + index) : 0;
}

static uint32_t
hid_bits(const uint8_t *report, uint32_t bit, uint32_t size)
{
	uint32_t value = 0;

	for (uint32_t b = 0; b < size; b++) {
		value |= (uint32_t)(report[(bit + b) / 8] >> ((bit + b) % 8) & 1) << b;
	}
	return value;
}

static bool
hid_has(const uint32_t *keys, unsigned count, uint32_t key)
{
	while (count-- != 0) {
		if (keys[count] == key) {
			return true;
		}
	}
	return false;
}

/* one input report: each key that has come up since the last of its kind, then each that has gone down */
static void
hid_keys_report(struct hid_keys *k, const uint8_t *report, size_t length, hid_key_fn tell, void *context)
{
	uint32_t now[HID_KEYS_DOWN];
	unsigned count = 0, slot = 0;
	uint8_t id = 0;
	bool any = false;

	if (k->ids) {
		if (length == 0) {
			return;
		}
		id = *report++;
		length--;
	}
	for (unsigned i = 0; i < k->fields; i++) {
		const struct hid_field *f = &k->field[i];

		if (f->report != id) {
			continue;
		}
		any = true;
		for (uint32_t c = 0; c < f->count; c++) {
			uint32_t bit = f->bit + c * f->size, value, index = c, key;
			uint16_t usage;

			if ((uint64_t)bit + f->size > (uint64_t)length * 8) {
				break;                  /* (a report shorter than was said: what it has) */
			}
			value = hid_bits(report, bit, f->size);
			if (f->array) {
				if ((int64_t)value < f->minimum) {
					continue;
				}
				index = value - (uint32_t)f->minimum;
				if (f->listed != 0 && index >= f->listed) {
					continue;
				}
			} else if (value == 0) {
				continue;
			}
			usage = hid_field_usage(f, index);
			if (usage == 0) {
				continue;
			}
			if (f->page == 0x07 && usage <= 3) {
				return;                 /* too many keys at once (roll over): the report says nothing of which */
			}
			key = (uint32_t)f->page << 16 | usage;
			if (count < HID_KEYS_DOWN && !hid_has(now, count, key)) {
				now[count++] = key;
			}
		}
	}
	if (!any) {
		return;
	}
	while (slot < HID_KEYS_REPORTS && k->down[slot].used && k->down[slot].report != id) {
		slot++;
	}
	if (slot == HID_KEYS_REPORTS) {
		return;
	}
	k->down[slot].used = true;
	k->down[slot].report = id;
	for (unsigned i = 0; i < k->down[slot].count; i++) {
		uint32_t key = k->down[slot].key[i];

		if (!hid_has(now, count, key)) {
			tell(context, (uint16_t)(key >> 16), (uint16_t)key, false);
		}
	}
	for (unsigned i = 0; i < count; i++) {
		if (!hid_has(k->down[slot].key, k->down[slot].count, now[i])) {
			tell(context, (uint16_t)(now[i] >> 16), (uint16_t)now[i], true);
		}
	}
	memcpy(k->down[slot].key, now, sizeof(now[0]) * count);
	k->down[slot].count = count;
}

/* the device is going: what it still holds is let go */
static void
hid_keys_release(struct hid_keys *k, hid_key_fn tell, void *context)
{
	for (unsigned slot = 0; slot < HID_KEYS_REPORTS; slot++) {
		for (unsigned i = 0; i < k->down[slot].count; i++) {
			tell(context, (uint16_t)(k->down[slot].key[i] >> 16), (uint16_t)k->down[slot].key[i], false);
		}
		k->down[slot].count = 0;
	}
}

#endif
