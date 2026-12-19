/*
 * libhakios-audiotune (2026-12-11, owner: "too quiet ... sounds light, not as full, like mono"): built into audiomxd
 * (inject.conf).
 *
 * iOS 27 here (identity iPhone 11, N104) runs everything for the built-in speaker through the iPhone 11's chains,
 * /Library/Audio/Tunings/N104/VAD/n104_speaker_*.austrip (binary plists of AudioUnit strips). Several of their stages
 * are measured on the iPhone 11's own speakers and do not suit the Xiaomi's: AULoudnessNormalizer ("-11"), AUXTC
 * (crosstalk cancellation from the iPhone 11's speaker calibration: phasey, "mono"), AUToneMeister x2 (its drivers'
 * excursion model, "taste EQ"), AUVariableEQV2, AUMeisterStueck, AUBuzzKill, AUSpeakerProtectionV3 (its speakers'
 * thermal model). Copies with exactly those stages set to bypass (work/calls-1210/mktune.py) are built into this library
 * (audiotune_files.h); at start they are written to audiomxd's own temporary folder, and audiomxd's opens of the six
 * originals go to them instead. Everything else -- DC blocker, virtual bass, rotation shading, AUControlFreak, AUEarPlug,
 * AUVolume -- stays as Apple has it; the speakers' protection is the kernel's guard (bsd/dev/board/guard.c), whose limits
 * are reckoned from Android's own level. The system image is not touched.
 * Lines on /dev/console: "hakios-audiotune: ...".
 */
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "audiotune_files.h"

static void
say(const char *format, ...)
{
	static int said;
	char line[600];
	int n = snprintf(line, sizeof(line), "hakios-audiotune: %s[%d]: ", getprogname(), getpid());
	va_list ap;

	if (said++ >= 60) {
		return;
	}
	va_start(ap, format);
	n += vsnprintf(line + n, sizeof(line) - (size_t)n, format, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 2) {
		n = sizeof(line) - 2;
	}
	line[n++] = '\n';
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK);
	if (fd >= 0) {
		write(fd, line, (size_t)n);
		close(fd);
	}
}

static bool ready;
static char folder[PATH_MAX];

/* the copy for an original's path, or NULL */
static const char *
ours_for(const char *path, char *buffer, size_t size)
{
	const char *slash;

	if (!ready || path == NULL || strstr(path, "Audio/Tunings/N104/VAD/n104_speaker_") == NULL) {
		return NULL;
	}
	slash = strrchr(path, '/');
	for (size_t i = 0; i < sizeof(audiotune_files) / sizeof(audiotune_files[0]); i++) {
		if (strcmp(slash + 1, audiotune_files[i].name) == 0) {
			snprintf(buffer, size, "%s/%s", folder, audiotune_files[i].name);
			return buffer;
		}
	}
	return NULL;
}

static void
seen(const char *how, const char *path, const char *ours, int fd)
{
	static int told;

	if (path == NULL || strstr(path, "Audio/Tunings") == NULL || told >= 40) {
		return;
	}
	told++;
	say("%s %s%s%s -> fd %d", how, path, ours ? " => OURS " : "", ours ? ours : "", fd);
}

static int
hk_open(const char *path, int flags, ...)
{
	char buffer[PATH_MAX];
	const char *ours = (flags & O_ACCMODE) == O_RDONLY ? ours_for(path, buffer, sizeof(buffer)) : NULL;
	mode_t mode = 0;
	int fd;

	if (flags & O_CREAT) {
		va_list ap;

		va_start(ap, flags);
		mode = (mode_t)va_arg(ap, int);
		va_end(ap);
	}
	fd = open(ours ? ours : path, flags, mode);
	if (ours != NULL && fd < 0) {
		fd = open(path, flags, mode);   /* our copy gone: the original */
	}
	seen("open", path, ours, fd);
	return fd;
}

static int
hk_openat(int dirfd, const char *path, int flags, ...)
{
	char buffer[PATH_MAX];
	const char *ours = (flags & O_ACCMODE) == O_RDONLY && path != NULL && path[0] == '/' ?
	    ours_for(path, buffer, sizeof(buffer)) : NULL;
	mode_t mode = 0;
	int fd;

	if (flags & O_CREAT) {
		va_list ap;

		va_start(ap, flags);
		mode = (mode_t)va_arg(ap, int);
		va_end(ap);
	}
	fd = openat(dirfd, ours ? ours : path, flags, mode);
	if (ours != NULL && fd < 0) {
		fd = openat(dirfd, path, flags, mode);
	}
	seen("openat", path, ours, fd);
	return fd;
}

static FILE *
hk_fopen(const char *path, const char *how)
{
	char buffer[PATH_MAX];
	const char *ours = how != NULL && how[0] == 'r' && strchr(how, '+') == NULL ? ours_for(path, buffer, sizeof(buffer)) : NULL;
	FILE *f = fopen(ours ? ours : path, how);

	if (ours != NULL && f == NULL) {
		f = fopen(path, how);
	}
	seen("fopen", path, ours, f ? fileno(f) : -1);
	return f;
}

__attribute__((used)) static struct { const void *replacement, *replacee; } interpose[] __attribute__((section("__DATA,__interpose"))) = {
	{ (const void *)hk_open, (const void *)open },
	{ (const void *)hk_openat, (const void *)openat },
	{ (const void *)hk_fopen, (const void *)fopen },
};

__attribute__((constructor)) static void
audiotune_init(void)
{
	char tmp[PATH_MAX];
	unsigned written = 0;

	if (strcmp(getprogname(), "audiomxd") != 0) {
		return;
	}
	if (confstr(_CS_DARWIN_USER_TEMP_DIR, tmp, sizeof(tmp)) == 0 || tmp[0] == 0) {
		strlcpy(tmp, "/tmp/", sizeof(tmp));
	}
	snprintf(folder, sizeof(folder), "%shakios-audiotune", tmp);
	if (mkdir(folder, 0755) != 0 && errno != EEXIST) {
		say("the folder %s could not be made (%s): Apple's chains as they are", folder, strerror(errno));
		return;
	}
	for (size_t i = 0; i < sizeof(audiotune_files) / sizeof(audiotune_files[0]); i++) {
		char path[PATH_MAX];
		int fd;

		snprintf(path, sizeof(path), "%s/%s", folder, audiotune_files[i].name);
		fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
		if (fd < 0 || write(fd, audiotune_files[i].bytes, audiotune_files[i].size) != (ssize_t)audiotune_files[i].size) {
			say("%s could not be written (%s)", path, strerror(errno));
		} else {
			written++;
		}
		if (fd >= 0) {
			close(fd);
		}
	}
	ready = written == sizeof(audiotune_files) / sizeof(audiotune_files[0]);
	say("%u of %zu speaker chains for the Xiaomi's speakers in %s (iPhone 11 EQ/XTC/protection/normaliser bypassed): %s",
	    written, sizeof(audiotune_files) / sizeof(audiotune_files[0]), folder, ready ? "IN USE" : "NOT used");
}
