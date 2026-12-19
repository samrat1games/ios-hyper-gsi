/*
 * Sileo's installs, looked at (2026-11-24): libhakios-sileotrace.dylib, put into Sileo and its root helper giveMeRoot by
 * the kernel (etc/inject.conf). It only looks; it changes nothing.
 *
 * The user: a package downloads, then shows "Queued" again after Confirm and is never installed. Sileo does everything
 * to the system by starting /Applications/Sileo.app/giveMeRoot (set-user-ID root), which starts apt-get and dpkg. Here
 * every program these start (posix_spawn, posix_spawnp, execve) is logged with its arguments, and every wait for one with
 * how it ended, with the real and effective user of the one starting it.
 * Lines on /dev/console: "hakios-sileo: NAME[PID] ...".
 */
#include <errno.h>
#include <fcntl.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static void
say(const char *format, ...)
{
	static int said;
	char line[700];
	int n = snprintf(line, sizeof(line), "hakios-sileo: %s[%d] uid %d/%d: ", getprogname(), getpid(), getuid(), geteuid());
	va_list ap;

	if (__atomic_fetch_add(&said, 1, __ATOMIC_RELAXED) > 300) {
		return;
	}
	va_start(ap, format);
	n += vsnprintf(line + n, sizeof(line) - (size_t)n, format, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 2) n = sizeof(line) - 2;
	line[n++] = '\n';
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK);
	if (fd >= 0) {
		write(fd, line, (size_t)n);
		close(fd);
	}
}

static void
args_text(char *out, size_t size, char *const argv[])
{
	out[0] = 0;
	for (int i = 0; argv != NULL && argv[i] != NULL && i < 24; i++) {
		strlcat(out, i ? " " : "", size);
		strlcat(out, argv[i], size);
	}
}

static int
my_posix_spawn(pid_t *pid, const char *path, const posix_spawn_file_actions_t *actions, const posix_spawnattr_t *attr,
    char *const argv[], char *const envp[])
{
	char text[500];
	pid_t child = 0;
	int r = posix_spawn(&child, path, actions, attr, argv, envp);
	if (pid != NULL) {
		*pid = child;
	}
	args_text(text, sizeof(text), argv);
	say("spawn %s -> %s pid %d: %s", path, r == 0 ? "ok" : strerror(r), child, text);
	return r;
}

static int
my_posix_spawnp(pid_t *pid, const char *file, const posix_spawn_file_actions_t *actions, const posix_spawnattr_t *attr,
    char *const argv[], char *const envp[])
{
	char text[500];
	pid_t child = 0;
	int r = posix_spawnp(&child, file, actions, attr, argv, envp);
	if (pid != NULL) {
		*pid = child;
	}
	args_text(text, sizeof(text), argv);
	say("spawnp %s -> %s pid %d: %s", file, r == 0 ? "ok" : strerror(r), child, text);
	return r;
}

static int
my_execve(const char *path, char *const argv[], char *const envp[])
{
	char text[500];
	args_text(text, sizeof(text), argv);
	say("execve %s: %s", path, text);
	int r = execve(path, argv, envp);
	say("execve %s FAILED: %s", path, strerror(errno));
	return r;
}

static void
ended(const char *how, pid_t pid, int status)
{
	if (pid <= 0) {
		return;
	}
	if (WIFEXITED(status)) {
		say("%s: pid %d exited %d", how, pid, WEXITSTATUS(status));
	} else if (WIFSIGNALED(status)) {
		say("%s: pid %d killed by signal %d", how, pid, WTERMSIG(status));
	}
}

static pid_t
my_waitpid(pid_t pid, int *status, int options)
{
	int st = 0;
	pid_t r = waitpid(pid, &st, options);
	if (status != NULL) {
		*status = st;
	}
	ended("waitpid", r, st);
	return r;
}

static pid_t
my_wait4(pid_t pid, int *status, int options, struct rusage *usage)
{
	int st = 0;
	pid_t r = wait4(pid, &st, options, usage);
	if (status != NULL) {
		*status = st;
	}
	ended("wait4", r, st);
	return r;
}

#define INTERPOSE(mine, theirs) \
	__attribute__((used)) static const struct { const void *a, *b; } interpose_##theirs \
	__attribute__((section("__DATA,__interpose"))) = { (const void *)(mine), (const void *)(theirs) }

INTERPOSE(my_posix_spawn, posix_spawn);
INTERPOSE(my_posix_spawnp, posix_spawnp);
INTERPOSE(my_execve, execve);
INTERPOSE(my_waitpid, waitpid);
INTERPOSE(my_wait4, wait4);

__attribute__((constructor)) static void
hakios_sileotrace_init(int argc, char **argv)
{
	char text[500];
	args_text(text, sizeof(text), argv);
	say("started: %s", text);
}
