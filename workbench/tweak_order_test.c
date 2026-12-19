/*
 * Host tests of the tweak loader's order (components/tweaks/tweak_order.h, the file itself included): the names of
 * two TweakInject directories made here, in the order the loader opens them, against the order ElleKit's injector
 * makes of one directory (scandir with alphasort2 = -strcoll, walked from the end: done here the same way); and its
 * tweak managers (IsTweakManager), held back until the next other tweak.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../components/tweaks/tweak_order.h"

static int failures, checks;

#define CHECK(cond, ...) do { \
	checks++; \
	if (!(cond)) { \
		failures++; \
		printf("FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
		printf(__VA_ARGS__); \
		printf("\n"); \
	} \
} while (0)

static void
touch(const char *dir, const char *name)
{
	char path[1024];
	FILE *f;

	snprintf(path, sizeof(path), "%s/%s", dir, name);
	f = fopen(path, "w");
	if (f != NULL) {
		fclose(f);
	}
}

/* ElleKit's injector.c, its tweaks_iterate's walk, on one directory */
static int is_dylib(const struct dirent *d) { const char *dot = strrchr(d->d_name, '.'); return dot && strcmp(dot + 1, "dylib") == 0; }
static int alphasort2(const struct dirent **a, const struct dirent **b) { return -strcoll((*a)->d_name, (*b)->d_name); }

static int
ellekit_order(const char *dir, char out[][256], int max)
{
	struct dirent **files;
	int n = scandir(dir, &files, is_dylib, alphasort2), k = 0;

	if (n < 0) {
		return 0;
	}
	while (n--) {
		if (k < max) {
			snprintf(out[k++], 256, "%s", files[n]->d_name);
		}
		free(files[n]);
	}
	free(files);
	return k;
}

int
main(void)
{
	char root[] = "/tmp/tweak_order_test.XXXXXX", a[300], b[300], c[300];
	const char *dirs[2];
	struct tweak_candidate *list;
	int count;
	static const char *const in_a[] = { "   Choicy.dylib", "Zeta.dylib", "alpha.dylib", "Alpha.dylib", "a-b.dylib", "a.dylib",
		"_under.dylib", "dup.dylib", "noplist.dylib", "x.plist", ".dylib", "dylib" };
	static const char *const expected[] = { "   Choicy.dylib", ".dylib", "Alpha.dylib", "Zeta.dylib", "_under.dylib", "a-b.dylib", "a.dylib",
		"alpha.dylib", "beta.dylib", "dup.dylib", "noplist.dylib" };

	if (mkdtemp(root) == NULL) {
		perror("mkdtemp");
		return 1;
	}
	snprintf(a, sizeof(a), "%s/TweakInject", root);
	snprintf(b, sizeof(b), "%s/DynamicLibraries", root);
	snprintf(c, sizeof(c), "%s/Link", root);
	mkdir(a, 0755);
	mkdir(b, 0755);
	for (unsigned i = 0; i < sizeof(in_a) / sizeof(in_a[0]); i++) {
		touch(a, in_a[i]);
	}
	touch(b, "dup.dylib");
	touch(b, "beta.dylib");

	/* both directories: one list, bytewise, a name in both once (the first directory's) */
	dirs[0] = a;
	dirs[1] = b;
	list = tweak_candidates(dirs, 2, &count);
	CHECK(count == (int)(sizeof(expected) / sizeof(expected[0])), "%d candidates", count);
	for (int i = 0; i < count && i < (int)(sizeof(expected) / sizeof(expected[0])); i++) {
		CHECK(strcmp(list[i].file, expected[i]) == 0, "at %d: \"%s\", expected \"%s\"", i, list[i].file, expected[i]);
		if (strcmp(list[i].file, "dup.dylib") == 0) {
			CHECK(list[i].dir == 0, "dup.dylib taken from directory %u", list[i].dir);
		}
		if (strcmp(list[i].file, "beta.dylib") == 0) {
			CHECK(list[i].dir == 1, "beta.dylib from directory %u", list[i].dir);
		}
	}
	free(list);

	/* one directory: the same order as ElleKit's walk */
	{
		char elle[64][256];
		int n = ellekit_order(a, elle, 64);

		list = tweak_candidates(dirs, 1, &count);
		CHECK(n == count, "ElleKit %d, ours %d", n, count);
		for (int i = 0; i < n && i < count; i++) {
			CHECK(strcmp(list[i].file, elle[i]) == 0, "at %d: ours \"%s\", ElleKit \"%s\"", i, list[i].file, elle[i]);
		}
		free(list);
	}

	/* a second directory that is a link (to the first): skipped */
	CHECK(symlink(a, c) == 0, "symlink");
	dirs[1] = c;
	list = tweak_candidates(dirs, 2, &count);
	CHECK(count == 10, "%d candidates with the link", count);
	free(list);

	/* tweak managers: held back until the next other tweak opened, never opened without one */
	{
		/*                     0 mgr  1      2 mgr  3 (not wanted)  4      5 mgr */
		bool wanted[] = { true, true, true, false, true, true };
		bool manager[] = { true, false, true, false, false, true };
		int out[6], n = tweak_open_sequence(wanted, manager, 6, out);
		int expect[] = { 0, 1, 2, 4 };

		CHECK(n == 4, "%d opened", n);
		for (int i = 0; i < n && i < 4; i++) {
			CHECK(out[i] == expect[i], "step %d: %d, expected %d", i, out[i], expect[i]);
		}
		bool only_manager[] = { true };
		n = tweak_open_sequence(only_manager, only_manager, 1, out);
		CHECK(n == 0, "a manager alone: %d opened", n);
	}

	{
		char cmd[400];

		snprintf(cmd, sizeof(cmd), "rm -rf '%s'", root);
		CHECK(system(cmd) == 0, "rm");
	}
	printf("tweak_order_test: %d checks, %d failed\n", checks, failures);
	return failures != 0;
}
