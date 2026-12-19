/*
 * Bluetooth keyboards. bluetoothd makes a HID device of a keyboard once it is connected (IOHIDUserDevice); the kernel's
 * stand-in for IOHIDResource hands that device and its reports to /dev/hakios-hid (board/hid.c), and this thread makes
 * a keyboard service of it in the window server's event system, each key an event. Part of inject.c.
 *
 * Keys only (hid_keys.h): a mouse's movements and a game controller's sticks are said and left.
 */
#include "hid_keys.h"

extern CFTypeRef IOCFUnserialize(const char *buffer, CFAllocatorRef allocator, CFOptionFlags options, CFStringRef *error);

#define HID_DEVICES     8
#define HID_BUFFER      (128 * 1024)    /* (a device's properties are 64 KB at most: MiniIOHIDResource.cpp) */

static struct hid_device {
	uint32_t id;                    /* 0: free */
	IOHIDServiceClientRef service;
	uint64_t time;                  /* of the report being read */
	uint32_t told;
	struct hid_keys keys;
} hid_devices[HID_DEVICES];

static void
hid_key(void *context, uint16_t page, uint16_t usage, bool down)
{
	struct hid_device *d = context;
	IOHIDEventRef event = IOHIDEventCreateKeyboardEvent(NULL, d->time, page, usage, down, 0);

	if (event != NULL) {
		IOHIDVirtualServiceClientDispatchEvent(d->service, event);
		CFRelease(event);
	}
}

static void
hid_gone(struct hid_device *d)
{
	d->time = mach_absolute_time();
	hid_keys_release(&d->keys, hid_key, d);
	IOHIDVirtualServiceClientRemove(d->service);
	CFRelease(d->service);
	memset(d, 0, sizeof(*d));
}

static struct hid_device *
hid_find(uint32_t id)
{
	for (unsigned i = 0; i < HID_DEVICES; i++) {
		if (hid_devices[i].id == id) {
			return &hid_devices[i];
		}
	}
	return NULL;
}

static void
hid_come(IOHIDEventSystemClientRef client, uint32_t id, const char *xml)
{
	struct hid_device *d = hid_find(id);
	CFTypeRef read = IOCFUnserialize(xml, NULL, 0, NULL);
	CFDataRef descriptor;
	CFStringRef product;
	char name[96] = "Keyboard";
	static const CFStringRef kept[] = { CFSTR("VendorID"), CFSTR("ProductID"), CFSTR("VersionNumber"), CFSTR("CountryCode"),
		                            CFSTR("SerialNumber"), CFSTR("Manufacturer"), CFSTR("LocationID") };
	CFMutableDictionaryRef more;

	if (d != NULL) {
		hid_gone(d);                    /* (told of twice: as it is now) */
	}
	if (read == NULL || CFGetTypeID(read) != CFDictionaryGetTypeID() || (d = hid_find(0)) == NULL) {
		say("hakios: input: HID device %u: %s\n", id, read == NULL ? "its properties do not read" : "left out");
		if (read != NULL) {
			CFRelease(read);
		}
		return;
	}
	descriptor = CFDictionaryGetValue(read, CFSTR("ReportDescriptor"));
	product = CFDictionaryGetValue(read, CFSTR("Product"));
	if (product != NULL && CFGetTypeID(product) == CFStringGetTypeID()) {
		CFStringGetCString(product, name, sizeof(name), kCFStringEncodingUTF8);
	}
	if (descriptor == NULL || CFGetTypeID(descriptor) != CFDataGetTypeID() ||
	    !hid_keys_parse(&d->keys, CFDataGetBytePtr(descriptor), (size_t)CFDataGetLength(descriptor)) || d->keys.fields == 0) {
		say("hakios: input: HID device %u has no keys: left out\n", id);
		memset(&d->keys, 0, sizeof(d->keys));
		CFRelease(read);
		return;
	}
	more = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	CFDictionarySetValue(more, CFSTR("Built-In"), kCFBooleanFalse);
	CFDictionarySetValue(more, CFSTR("Transport"), CFSTR("Bluetooth"));
	for (unsigned i = 0; i < sizeof(kept) / sizeof(kept[0]); i++) {
		CFTypeRef value = CFDictionaryGetValue(read, kept[i]);

		if (value != NULL) {
			CFDictionarySetValue(more, kept[i], value);
		}
	}
	d->service = make_service_with(client, name, HID_PAGE_DESKTOP, HID_USAGE_KEYBOARD, false, NULL, more);
	CFRelease(more);
	CFRelease(read);
	if (d->service == NULL) {
		say("hakios: input: HID device %u: no service for it\n", id);
		memset(d, 0, sizeof(*d));
		return;
	}
	d->id = id;
	say("hakios: input: HID device %u is a keyboard (%u fields of keys)\n", id, d->keys.fields);
}

static void *
hid_thread(void *argument)
{
	IOHIDEventSystemClientRef client = argument;
	uint8_t *buffer = malloc(HID_BUFFER + 1);
	int device = open(HAKIOS_HID_DEVICE, O_RDONLY);

	pthread_setname_np("hakios hid");
	if (device < 0 || buffer == NULL) {
		say("hakios: input: %s: %s: no Bluetooth keyboards\n", HAKIOS_HID_DEVICE, strerror(errno));
		free(buffer);
		if (device >= 0) {
			close(device);
		}
		return NULL;
	}
	for (;;) {
		ssize_t got = read(device, buffer, HID_BUFFER);

		if (got < 0 && errno == EINTR) {
			continue;
		}
		if (got <= 0) {
			say("hakios: input: %s: %s\n", HAKIOS_HID_DEVICE, got < 0 ? strerror(errno) : "ended");
			break;
		}
		for (size_t at = 0; (size_t)got - at >= sizeof(struct hakios_hid_record);) {
			struct hakios_hid_record r;
			uint8_t *bytes = buffer + at + sizeof(r);
			struct hid_device *d;

			memcpy(&r, buffer + at, sizeof(r));
			if (r.length > (size_t)got - at - sizeof(r) || r.device == 0) {
				break;
			}
			if (r.type == HAKIOS_HID_ADD) {
				uint8_t after = bytes[r.length];        /* (the XML as a string; the byte after it put back) */

				bytes[r.length] = 0;
				hid_come(client, r.device, (const char *)bytes);
				bytes[r.length] = after;
			} else if ((d = hid_find(r.device)) == NULL) {
				/* one that was left out */
			} else if (r.type == HAKIOS_HID_REMOVE) {
				say("hakios: input: HID device %u is gone\n", r.device);
				hid_gone(d);
			} else if (r.type == HAKIOS_HID_REPORT) {
				d->time = r.time;
				hid_keys_report(&d->keys, bytes, r.length, hid_key, d);
			}
			at += sizeof(r) + ((r.length + 7u) & ~7u);
			if (at > (size_t)got) {
				break;
			}
		}
	}
	close(device);
	free(buffer);
	return NULL;
}

static void
hid_start(IOHIDEventSystemClientRef client)
{
	pthread_t thread;

	if (pthread_create(&thread, NULL, hid_thread, client) == 0) {
		pthread_detach(thread);
	}
}
