/*
 * bluetool: in place of Apple's /usr/sbin/BlueTool (job com.apple.BlueTool), and what starts bluetoothd once the kernel has the
 * controller up (job com.ioshyper.btkick: "bluetool kick"). 2026-11-24, for iOS 27 (24A437); 16.5's was dada's src/bluetool.c.
 *
 * For a controller on a UART (transport-encoding 1 to 5) bluetoothd asks BlueTool over XPC to run a script of its own before it
 * uses the controller: a message { kMsgId: "RunBuiltinScript", kMsgArgs: { script: "boot" | "init" | "deepsleep", btaddress } }
 * (24A437's bluetoothd: 0x1004d2444, from 0x1004d32a4, 0x1004d4150 and 0x1004d4218). Apple's knows the scripts of Apple's and
 * Broadcom's chips only. Here the kernel has done all of it (drivers/board/bt_uart.c, boot-arg bt=2), so each is answered done.
 * The answer as bluetoothd reads it (0x1004d2914): result (int64, 0 = done; 10 and 13 are failures it tells apart), firmware
 * (string), manufacturer (int64; the two go into a line for its statistics).
 *
 * kick: bluetoothd looks for the controller once, when it starts, and ends with status 0 when there is none ("No bluetooth on this
 * device.") -- and the firmware's download takes the line about half a minute, so it has looked before. Once the service
 * "bluetooth" is there (board_bt_publish), one of bluetoothd's own Mach services is sent a message, which has launchd start it.
 * Nothing is done in a boot without bt=2.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <dispatch/dispatch.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

/* (theos' SDK has no <xpc/xpc.h>: the few functions used here, as libxpc in libSystem exports them) */
typedef void *xpc_object_t;
typedef void *xpc_connection_t;
typedef const struct _xpc_type_s *xpc_type_t;
typedef void (^xpc_handler_t)(xpc_object_t object);
extern const struct _xpc_type_s _xpc_type_dictionary, _xpc_type_connection;
#define XPC_TYPE_DICTIONARY     (&_xpc_type_dictionary)
#define XPC_TYPE_CONNECTION     (&_xpc_type_connection)
#define XPC_CONNECTION_MACH_SERVICE_LISTENER (1 << 0)
extern xpc_type_t xpc_get_type(xpc_object_t object);
extern const char *xpc_dictionary_get_string(xpc_object_t dictionary, const char *key);
extern xpc_object_t xpc_dictionary_get_value(xpc_object_t dictionary, const char *key);
extern xpc_object_t xpc_dictionary_create(const char *const *keys, const xpc_object_t *values, size_t count);
extern xpc_object_t xpc_dictionary_create_reply(xpc_object_t original);
extern xpc_connection_t xpc_dictionary_get_remote_connection(xpc_object_t dictionary);
extern void xpc_dictionary_set_int64(xpc_object_t dictionary, const char *key, int64_t value);
extern void xpc_dictionary_set_string(xpc_object_t dictionary, const char *key, const char *string);
extern void xpc_connection_send_message(xpc_connection_t connection, xpc_object_t message);
extern void xpc_connection_set_event_handler(xpc_connection_t connection, xpc_handler_t handler);
extern void xpc_connection_resume(xpc_connection_t connection);
extern void xpc_connection_cancel(xpc_connection_t connection);
extern void xpc_release(xpc_object_t object);
/* (in libxpc on iOS too, marked unavailable in its SDK header) */
extern xpc_connection_t mach_service(const char *name, dispatch_queue_t queue, uint64_t flags)
    __asm__("_xpc_connection_create_mach_service");

static void
say(const char *format, ...)
{
	char line[300];
	int n = snprintf(line, sizeof(line), "bluetool[%d]: ", getpid()), fd;
	va_list ap;

	va_start(ap, format);
	n += vsnprintf(line + n, sizeof(line) - (size_t)n, format, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 2) {
		n = sizeof(line) - 2;
	}
	line[n++] = '\n';
	if ((fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK)) >= 0) {
		(void)write(fd, line, (size_t)n);
		close(fd);
	}
}

static void
answer(xpc_object_t message)
{
	const char *id = xpc_dictionary_get_string(message, "kMsgId");
	xpc_object_t args = xpc_dictionary_get_value(message, "kMsgArgs"), reply;
	const char *script = args != NULL && xpc_get_type(args) == XPC_TYPE_DICTIONARY ? xpc_dictionary_get_string(args, "script") : NULL;
	xpc_connection_t peer = xpc_dictionary_get_remote_connection(message);

	say("%s, script %s: done (the kernel brought the controller up)", id ? id : "(no id)", script ? script : "(none)");
	if (peer == NULL || (reply = xpc_dictionary_create_reply(message)) == NULL) {
		return;
	}
	xpc_dictionary_set_int64(reply, "result", 0);
	xpc_dictionary_set_int64(reply, "manufacturer", 15);
	xpc_dictionary_set_string(reply, "firmware", "Qualcomm, brought up by the kernel");
	xpc_dictionary_set_string(reply, "output", "");
	xpc_connection_send_message(peer, reply);
	xpc_release(reply);
}

static int
serve(void)
{
	xpc_connection_t listener = mach_service("com.apple.BlueTool", NULL, XPC_CONNECTION_MACH_SERVICE_LISTENER);

	if (listener == NULL) {
		say("no Mach service com.apple.BlueTool");
		return 1;
	}
	xpc_connection_set_event_handler(listener, ^(xpc_object_t peer) {
		if (xpc_get_type(peer) != XPC_TYPE_CONNECTION) {
			return;
		}
		xpc_connection_set_event_handler((xpc_connection_t)peer, ^(xpc_object_t message) {
			if (xpc_get_type(message) == XPC_TYPE_DICTIONARY) {
				answer(message);
			}
		});
		xpc_connection_resume((xpc_connection_t)peer);
	});
	xpc_connection_resume(listener);
	say("serving com.apple.BlueTool");
	dispatch_main();
}

static bool
controller_there(void)
{
	io_service_t service = IOServiceGetMatchingService(MACH_PORT_NULL, IOServiceNameMatching("bluetooth"));

	if (service == IO_OBJECT_NULL) {
		return false;
	}
	IOObjectRelease(service);
	return true;
}

static int
kick(void)
{
	char arguments[1024] = "";
	size_t size = sizeof(arguments);
	unsigned waited = 0;

	if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) != 0 || strstr(arguments, "bt=2") == NULL) {
		return 0;                               /* (no controller in this boot) */
	}
	while (!controller_there()) {
		if (waited >= 300) {
			say("kick: no service \"bluetooth\" within 300 s: bluetoothd is left alone");
			return 0;
		}
		sleep(1);
		waited++;
	}
	say("kick: the controller is there (after %u s): bluetoothd started", waited);
	for (unsigned i = 0; i < 3; i++) {
		/* (it may be on its way out, having looked a moment too early: again) */
		xpc_connection_t c = mach_service("com.apple.server.bluetooth.general.xpc", NULL, 0);
		xpc_object_t message = xpc_dictionary_create(NULL, NULL, 0);

		xpc_connection_set_event_handler(c, ^(xpc_object_t event) { (void)event; });
		xpc_connection_resume(c);
		xpc_connection_send_message(c, message);
		xpc_release(message);
		sleep(15);
		xpc_connection_cancel(c);
		xpc_release(c);
	}
	return 0;
}

int
main(int argc, char **argv)
{
	return argc > 1 && strcmp(argv[1], "kick") == 0 ? kick() : serve();
}
