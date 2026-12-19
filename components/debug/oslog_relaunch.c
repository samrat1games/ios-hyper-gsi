/*
 * libhakios-oslog.dylib (DIAGNOSTIC images only, never in a normal build): a process's own os_log on /dev/console without
 * a new system image. A job's environment lives in the system image (userland/mkjobs.py OSLOG, jobs26); this library is put
 * into the processes named for it in etc/inject.conf instead, and starts the program again (execv: the same process --
 * launchd sees nothing) with the variables libsystem_trace and CFLog read while libSystem starts, before any constructor
 * of ours could set them: OS_ACTIVITY_DT_MODE, ACTIVITY_LOG_STDERR (Darwin 26/27), CFLOG_FORCE_STDERR. Standard error is
 * pointed at /dev/console first: most daemons' jobs send it nowhere. Optional: HAKIOS_OSLOG_LEVEL=debug (OS_ACTIVITY_MODE).
 * After the bluetoothd one (components/bluetooth/inject_bt.m -DHAKIOS_BT_OSLOG, 12-01), for any process.
 */
#include <crt_externs.h>
#include <errno.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void
say(const char *format, ...)
{
	char line[300];
	int n = snprintf(line, sizeof(line), "hakios-oslog: %s[%d]: ", getprogname(), getpid());
	va_list ap;
	int fd;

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

__attribute__((constructor))
static void
hakios_oslog_init(void)
{
	char path[1024];
	uint32_t size = sizeof(path);
	int fd;

	if (getenv("HAKIOS_OSLOG") != NULL) {
		say("os_log on the console");
		return;
	}
	if (_NSGetExecutablePath(path, &size) != 0) {
		return;
	}
	if ((fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK)) >= 0) {
		dup2(fd, STDERR_FILENO);
		if (fd != STDERR_FILENO) {
			close(fd);
		}
	}
	setenv("OS_ACTIVITY_DT_MODE", "YES", 1);
	setenv("ACTIVITY_LOG_STDERR", "1", 1);
	setenv("CFLOG_FORCE_STDERR", "1", 1);
	if (getenv("HAKIOS_OSLOG_LEVEL") != NULL) {
		setenv("OS_ACTIVITY_MODE", getenv("HAKIOS_OSLOG_LEVEL"), 1);
	}
	setenv("HAKIOS_OSLOG", "1", 1);
	execv(path, *_NSGetArgv());
	say("execv %s: %s", path, strerror(errno));
}
