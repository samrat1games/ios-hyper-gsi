/*
 * inject_assistantd.c (2026-12-10): /hakios/lib/libhakios-assistantd.dylib, injected into assistantd (etc/inject.conf).
 *
 * Siri showed nothing at all when the side button was held (todo.txt item 17). Once locationd's hold was out of the way
 * (all275), ustacks=assistantd (kernel.wlwait2-1210) showed the second wait: one assistantd thread sits, from the press on
 * and for good, in a MIG call -- msgh_id 1203, 0x18 bytes out, a 0x3c-byte reply expected, no timeout -- made from
 * assistantd's own table-obfuscated FairPlay client code (fairplay-client entitlement, com.apple.fairplayd*,
 * -[ADSessionRemoteServer refreshValidationData]): Siri asks fairplayd for its session validation data. fairplayd exits
 * the moment it starts here (CHANGELOG: its job and Mach services stay, launchd throttled), so the message queues on its
 * service port and no reply ever comes; ADCommandCenterQueue and everything behind it waits with that thread. The same
 * shape as the App Store's old _AMSFairPlayGetDeviceType wait and locationd's Mescal signer.
 *
 * Here, in assistantd only, mach_msg and bootstrap_look_up are interposed (__DATA,__interpose):
 *  - a lookup of a com.apple.fairplayd* service: its port is remembered;
 *  - a message to a remembered port fails at once with MACH_SEND_INVALID_DEST (nothing sent: "fairplayd is not there");
 *  - a request-reply message with msgh_id 1200-1299 from assistantd's own code to any other port gets a 5 s send and
 *    receive timeout (in case the port came some other way): MIG then returns MACH_RCV_TIMED_OUT and drops its reply port.
 * Siri then learns there is no validation data instead of waiting for it. Siri will not answer (Apple's server wants
 * valid validation data); what it does next tells what real validation data needs (option B).
 */
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <mach/mach.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* <servers/bootstrap.h> is not in our SDK; libxpc exports it */
extern kern_return_t bootstrap_look_up(mach_port_t bp, const char *service_name, mach_port_t *sp);

#define FP_PREFIX       "com.apple.fairplayd"
#define FP_PORTS        8
#define MIG_LOW         1200
#define MIG_HIGH        1299
#define WAIT_MS         5000

static int console = -1;
static _Atomic mach_port_t fp_ports[FP_PORTS];
static uintptr_t main_lo, main_hi;

static void
say(const char *format, ...)
{
	char line[300];
	va_list ap;
	int fd;

	va_start(ap, format);
	vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	if (console >= 0) {
		write(console, line, strlen(line));
		return;
	}
	fd = open("/dev/console", O_WRONLY | O_NOCTTY);
	if (fd >= 0) {
		write(fd, line, strlen(line));
		close(fd);
	}
}

static bool
told_enough(_Atomic unsigned *count)
{
	unsigned n = atomic_fetch_add(count, 1);

	return n >= 20 && n % 100 != 0;
}

static bool
is_fp_port(mach_port_t port)
{
	if (port == MACH_PORT_NULL) {
		return false;
	}
	for (int i = 0; i < FP_PORTS; i++) {
		if (atomic_load(&fp_ports[i]) == port) {
			return true;
		}
	}
	return false;
}

static void
remember_fp_port(mach_port_t port)
{
	for (int i = 0; i < FP_PORTS; i++) {
		mach_port_t expected = MACH_PORT_NULL;

		if (atomic_load(&fp_ports[i]) == port ||
		    atomic_compare_exchange_strong(&fp_ports[i], &expected, port)) {
			return;
		}
	}
}

static kern_return_t
hk_bootstrap_look_up(mach_port_t bp, const char *name, mach_port_t *port)
{
	kern_return_t kr = bootstrap_look_up(bp, name, port);

	if (kr == KERN_SUCCESS && port != NULL && name != NULL && strncmp(name, FP_PREFIX, strlen(FP_PREFIX)) == 0) {
		remember_fp_port(*port);
		say("assistantd: %s looked up (port 0x%x): its messages will fail at once, fairplayd does not run here\n", name,
		    *port);
	}
	return kr;
}

static mach_msg_return_t
hk_mach_msg(mach_msg_header_t *msg, mach_msg_option_t option, mach_msg_size_t send_size, mach_msg_size_t rcv_size,
    mach_port_name_t rcv_name, mach_msg_timeout_t timeout, mach_port_name_t notify)
{
	static _Atomic unsigned told_fp, told_wait;
	uintptr_t caller = (uintptr_t)__builtin_return_address(0);

	if ((option & MACH_SEND_MSG) && msg != NULL) {
		mach_port_t remote = msg->msgh_remote_port;
		mach_msg_id_t id = msg->msgh_id;

		if (is_fp_port(remote)) {
			if (!told_enough(&told_fp)) {
				say("assistantd: message %d to fairplayd (port 0x%x) fails at once: MACH_SEND_INVALID_DEST\n", id,
				    remote);
			}
			return MACH_SEND_INVALID_DEST;
		}
		if ((option & MACH_RCV_MSG) && !(option & (MACH_RCV_TIMEOUT | MACH_SEND_TIMEOUT)) &&
		    id >= MIG_LOW && id <= MIG_HIGH && caller >= main_lo && caller < main_hi) {
			mach_msg_return_t mr = mach_msg(msg, option | MACH_SEND_TIMEOUT | MACH_RCV_TIMEOUT, send_size, rcv_size,
			    rcv_name, WAIT_MS, notify);

			if (mr == MACH_RCV_TIMED_OUT || mr == MACH_SEND_TIMED_OUT) {
				if (!told_enough(&told_wait)) {
					say("assistantd: message %d (port 0x%x, from assistantd+0x%lx) had no reply in %d ms: 0x%x\n", id,
					    remote, (unsigned long)(caller - main_lo), WAIT_MS, mr);
				}
			}
			return mr;
		}
	}
	return mach_msg(msg, option, send_size, rcv_size, rcv_name, timeout, notify);
}

__attribute__((used, section("__DATA,__interpose"))) static const struct {
	const void *replacement;
	const void *original;
} interposers[] = {
	{ (const void *)hk_bootstrap_look_up, (const void *)bootstrap_look_up },
	{ (const void *)hk_mach_msg, (const void *)mach_msg },
};

__attribute__((constructor))
static void
assistantd_init(void)
{
	const char *name = getprogname();
	const struct mach_header_64 *mh;
	const struct load_command *lc;
	intptr_t slide;

	if (name == NULL || strcmp(name, "assistantd") != 0) {
		return;
	}
	console = open("/dev/console", O_WRONLY | O_NOCTTY | O_CLOEXEC);
	mh = (const struct mach_header_64 *)_dyld_get_image_header(0);
	slide = _dyld_get_image_vmaddr_slide(0);
	lc = (const struct load_command *)(mh + 1);
	for (uint32_t i = 0; i < mh->ncmds; i++) {
		if (lc->cmd == LC_SEGMENT_64) {
			const struct segment_command_64 *seg = (const struct segment_command_64 *)lc;

			if (strcmp(seg->segname, "__TEXT") == 0) {
				main_lo = (uintptr_t)(seg->vmaddr + slide);
				main_hi = main_lo + (uintptr_t)seg->vmsize;
			}
		}
		lc = (const struct load_command *)((const char *)lc + lc->cmdsize);
	}
	say("assistantd: fairplayd guard in (no wait on fairplayd; MIG %d-%d from assistantd: %d ms limit)\n", MIG_LOW,
	    MIG_HIGH, WAIT_MS);
}
