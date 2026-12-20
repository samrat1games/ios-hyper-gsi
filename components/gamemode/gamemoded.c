/*
 * components/gamemode/gamemoded.c: Dynamic Game Mode optimizer for ios-hyper-gsi.
 *
 * Watches running processes via sysctl(KERN_PROC_ALL). When a game or user app
 * (running from /var/containers/Bundle/Application/ or matching known game names,
 * or when /tmp/gamemode.on exists) is active:
 *   1. Suspends heavy non-essential background daemons with SIGSTOP so they use 0% CPU.
 *   2. Boosts the game process priority with setpriority(PRIO_PROCESS, pid, -10).
 * When the game exits, resumes all previously suspended daemons with SIGCONT.
 */
#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/sysctl.h>
#include <unistd.h>

#define MAX_FROZEN 64

/* Pure telemetry/indexing daemons that are 100% safe to keep paused after boot */
static const char *const kAlwaysPauseList[] = {
	"photoanalysisd",
	"mediaanalysisd",
	"analyticsd",
	"triald",
	"tipsd",
	"parsec-fbf",
	"duetexpertd",
	"suggestd",
	"biomeagent",
	"PhotosReliveWidget",
	"knowledge-agent",
	NULL
};

/* Interactive UI / core apps that get boosted priority */
static const char *const kBoostList[] = {
	"SpringBoard",
	"backboardd",
	"AppStore",
	"Sileo",
	"MobileSafari",
	"Preferences",
	"PosterBoard",
	NULL
};

/* Background daemons throttled to nice +20 at all times, and SIGSTOP'd during gameplay */
static const char *const kSuspendList[] = {
	"assetsd",
	"photolibraryd",
	"spaceattributiond",
	"spotlightknowledged",
	"searchd",
	"assistantd",
	"locationd",
	"geod",
	"sharingd",
	"contextstored",
	"calaccessd",
	"remindd",
	"bird",
	"cloudd",
	"diagnosticd",
	"symptomsd",
	"chronod",
	"cameracaptured",
	"routined",
	"searchpartyd",
	"findmydeviced",
	"mobileassetd",
	"softwareupdateservicesd",
	"otataskingagent",
	"homed",
	"corerecentsd",
	"parsecd",
	"siriknowledged",
	"CallHistorySyncHelper",
	NULL
};

/* Known game executable names (in addition to any app under /var/containers/Bundle/Application/) */
static const char *const kGameNames[] = {
	"Roblox",
	"GenshinImpact",
	"ShadowTrackerExtra",
	"GeometryJump",
	"minecraftpe",
	"SubwaySurf",
	"CallOfDuty",
	"brawlstars",
	"ClashRoyale",
	"HungryShark",
	NULL
};

static pid_t g_frozen[MAX_FROZEN];
static int g_frozen_count = 0;
static bool g_game_mode = false;

static bool
name_in_list(const char *name, const char *const *list)
{
	for (int i = 0; list[i] != NULL; i++) {
		if (strcmp(name, list[i]) == 0) {
			return true;
		}
	}
	return false;
}

static bool
proc_is_user_app(pid_t pid)
{
	/* Check KERN_PROCARGS2 to see if executable path is inside /Bundle/Application/ */
	int mib[3] = { CTL_KERN, KERN_PROCARGS2, pid };
	char buf[512];
	size_t len = sizeof(buf) - 1;
	if (sysctl(mib, 3, buf, &len, NULL, 0) != 0 || len <= sizeof(int)) {
		return false;
	}
	buf[len] = '\0';
	const char *path = buf + sizeof(int);
	return strstr(path, "/Bundle/Application/") != NULL;
}

static struct kinfo_proc *
list_procs(int *out_count)
{
	int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_ALL, 0 };
	size_t size = 0;
	if (sysctl(mib, 4, NULL, &size, NULL, 0) != 0 || size == 0) {
		return NULL;
	}
	size += size / 4;
	struct kinfo_proc *procs = malloc(size);
	if (!procs) {
		return NULL;
	}
	if (sysctl(mib, 4, procs, &size, NULL, 0) != 0) {
		free(procs);
		return NULL;
	}
	*out_count = (int)(size / sizeof(struct kinfo_proc));
	return procs;
}

static void
enter_game_mode(struct kinfo_proc *procs, int count, pid_t game_pid, const char *game_name)
{
	g_frozen_count = 0;
	for (int i = 0; i < count && g_frozen_count < MAX_FROZEN; i++) {
		pid_t pid = procs[i].kp_proc.p_pid;
		const char *comm = procs[i].kp_proc.p_comm;
		if (pid <= 1 || pid == game_pid) {
			continue;
		}
		if (name_in_list(comm, kSuspendList)) {
			if (kill(pid, SIGSTOP) == 0) {
				g_frozen[g_frozen_count++] = pid;
			}
		}
	}
	if (game_pid > 1) {
		(void)setpriority(PRIO_PROCESS, (id_t)game_pid, -18);
	}
	g_game_mode = true;
	printf("gamemoded: GAME MODE ON (%s pid=%d): suspended %d background daemons\n",
	       game_name ? game_name : "manual", (int)game_pid, g_frozen_count);
	fflush(stdout);
}

static void
leave_game_mode(void)
{
	int resumed = 0;
	for (int i = 0; i < g_frozen_count; i++) {
		if (kill(g_frozen[i], SIGCONT) == 0) {
			resumed++;
		}
	}
	printf("gamemoded: GAME MODE OFF: resumed %d background daemons\n", resumed);
	fflush(stdout);
	g_frozen_count = 0;
	g_game_mode = false;
}

static void
on_term(int sig)
{
	(void)sig;
	if (g_game_mode) {
		leave_game_mode();
	}
	_exit(0);
}

int
main(void)
{
	signal(SIGTERM, on_term);
	signal(SIGINT, on_term);
	printf("gamemoded: started (watching for games and /tmp/gamemode.on)\n");
	fflush(stdout);
	/* Let SpringBoard & PosterBoard finish initial XPC boot before pausing any daemons */
	sleep(15);

	bool reported = false;
	for (;;) {
		int count = 0;
		struct kinfo_proc *procs = list_procs(&count);
		if (procs) {
			pid_t active_game = 0;
			char active_name[32] = { 0 };
			bool manual = (access("/tmp/gamemode.on", F_OK) == 0);
			int n_paused = 0, n_throttled = 0, n_boosted = 0;

			for (int i = 0; i < count; i++) {
				pid_t pid = procs[i].kp_proc.p_pid;
				const char *comm = procs[i].kp_proc.p_comm;
				if (pid <= 1) {
					continue;
				}
				if (name_in_list(comm, kAlwaysPauseList)) {
					if (procs[i].kp_proc.p_stat != SSTOP) {
						(void)kill(pid, SIGSTOP);
					}
					n_paused++;
					continue;
				}
				if (name_in_list(comm, kBoostList)) {
					(void)setpriority(PRIO_PROCESS, (id_t)pid, -10);
					n_boosted++;
				} else if (name_in_list(comm, kSuspendList)) {
					(void)setpriority(PRIO_PROCESS, (id_t)pid, 20);
					n_throttled++;
				}
				if (active_game == 0 && (name_in_list(comm, kGameNames) || proc_is_user_app(pid))) {
					active_game = pid;
					snprintf(active_name, sizeof(active_name), "%s", comm);
				}
			}

			if (!reported) {
				printf("gamemoded: active optimization -> %d paused (0%% CPU), %d throttled (nice +20), %d UI boosted (nice -10)\n",
				       n_paused, n_throttled, n_boosted);
				fflush(stdout);
				reported = true;
			}

			if ((active_game > 0 || manual) && !g_game_mode) {
				enter_game_mode(procs, count, active_game, active_game > 0 ? active_name : "manual");
			} else if (active_game == 0 && !manual && g_game_mode) {
				leave_game_mode();
			}
			free(procs);
		}
		sleep(3);
	}
	return 0;
}
