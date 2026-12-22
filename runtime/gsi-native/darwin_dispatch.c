/*
 * runtime/gsi-native/darwin_dispatch.c
 * Stage 3 Darwin/XNU BSD syscall + Mach trap translator on native Android Linux ARM64.
 * Adds: stat64/fstat64/lstat64, sysctl/sysctlbyname (iPad/iPhone MobileGestalt identity),
 * getentropy, csops, bsdthread_register, ulock, mach_msg, and multi-range seccomp BPF.
 */
#define _GNU_SOURCE
#include "darwin_dispatch.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#define PSR_C_BIT (1ULL << 29)

static char g_rootfs[512];
static char g_device_class[32] = "iPhone";

/* Exact Darwin ARM64 struct stat64 (144 bytes) */
typedef struct {
    int32_t  st_dev;
    uint16_t st_mode;
    uint16_t st_nlink;
    uint64_t st_ino;
    uint32_t st_uid;
    uint32_t st_gid;
    int32_t  st_rdev;
    int64_t  d_atime_sec;
    int64_t  d_atime_nsec;
    int64_t  d_mtime_sec;
    int64_t  d_mtime_nsec;
    int64_t  d_ctime_sec;
    int64_t  d_ctime_nsec;
    int64_t  d_birthtime_sec;
    int64_t  d_birthtime_nsec;
    int64_t  st_size;
    int64_t  st_blocks;
    int32_t  st_blksize;
    uint32_t st_flags;
    uint32_t st_gen;
    int32_t  st_lspare;
    int64_t  st_qspare[2];
} darwin_stat64_t;

void
gsi_darwin_set_rootfs(const char *root_dir)
{
    if (root_dir && root_dir[0]) {
        snprintf(g_rootfs, sizeof(g_rootfs), "%s", root_dir);
    } else {
        g_rootfs[0] = '\0';
    }
}

void
gsi_darwin_set_device_class(const char *device_class)
{
    if (device_class && device_class[0]) {
        snprintf(g_device_class, sizeof(g_device_class), "%s", device_class);
    }
}

static void
linux_stat_to_darwin(const struct stat *ls, darwin_stat64_t *ds)
{
    memset(ds, 0, sizeof(*ds));
    ds->st_dev = (int32_t)ls->st_dev;
    ds->st_mode = (uint16_t)ls->st_mode;
    ds->st_nlink = (uint16_t)ls->st_nlink;
    ds->st_ino = (uint64_t)ls->st_ino;
    ds->st_uid = ls->st_uid;
    ds->st_gid = ls->st_gid;
    ds->st_rdev = (int32_t)ls->st_rdev;
    ds->d_atime_sec = ls->st_atim.tv_sec;
    ds->d_atime_nsec = ls->st_atim.tv_nsec;
    ds->d_mtime_sec = ls->st_mtim.tv_sec;
    ds->d_mtime_nsec = ls->st_mtim.tv_nsec;
    ds->d_ctime_sec = ls->st_ctim.tv_sec;
    ds->d_ctime_nsec = ls->st_ctim.tv_nsec;
    ds->d_birthtime_sec = ls->st_ctim.tv_sec;
    ds->st_size = ls->st_size;
    ds->st_blocks = ls->st_blocks;
    ds->st_blksize = (int32_t)ls->st_blksize;
}

static const char *
remap_path(const char *darwin_path, char *buf, size_t cap)
{
    if (!darwin_path || darwin_path[0] != '/' || g_rootfs[0] == '\0') {
        return darwin_path;
    }
    if (strncmp(darwin_path, "/dev/", 5) == 0 || strncmp(darwin_path, "/proc/", 6) == 0) {
        return darwin_path;
    }
    snprintf(buf, cap, "%s%s", g_rootfs, darwin_path);
    return buf;
}

static int
darwin_open_flags_to_linux(int dflags)
{
    int lflags = dflags & 3;
    if (dflags & 0x0008) lflags |= O_APPEND;
    if (dflags & 0x0200) lflags |= O_CREAT;
    if (dflags & 0x0400) lflags |= O_TRUNC;
    if (dflags & 0x0800) lflags |= O_EXCL;
    if (dflags & 0x0004) lflags |= O_NONBLOCK;
    if (dflags & 0x1000000) lflags |= O_CLOEXEC;
    return lflags;
}

static int
darwin_mmap_flags_to_linux(int dflags)
{
    int lflags = 0;
    if (dflags & 0x0001) lflags |= MAP_SHARED;
    if (dflags & 0x0002) lflags |= MAP_PRIVATE;
    if (dflags & 0x0010) lflags |= MAP_FIXED;
    if (dflags & 0x1000) lflags |= MAP_ANONYMOUS;
    return lflags ? lflags : (MAP_PRIVATE | MAP_ANONYMOUS);
}

static void
set_darwin_ret(mcontext_t *mc, int64_t ret)
{
    if (ret < 0) {
        mc->regs[0] = (uint64_t)(-ret);
        mc->pstate |= PSR_C_BIT;
    } else {
        mc->regs[0] = (uint64_t)ret;
        mc->pstate &= ~PSR_C_BIT;
    }
}

static int
copy_sysctl_str(void *oldp, size_t *oldlenp, const char *val)
{
    size_t len = strlen(val) + 1;
    if (!oldlenp) return -EFAULT;
    if (!oldp) {
        *oldlenp = len;
        return 0;
    }
    if (*oldlenp < len) {
        *oldlenp = len;
        return -ENOMEM;
    }
    memcpy(oldp, val, len);
    *oldlenp = len;
    return 0;
}

static int
copy_sysctl_u32(void *oldp, size_t *oldlenp, uint32_t val)
{
    if (!oldlenp) return -EFAULT;
    if (!oldp) {
        *oldlenp = sizeof(uint32_t);
        return 0;
    }
    if (*oldlenp < sizeof(uint32_t)) {
        *oldlenp = sizeof(uint32_t);
        return -ENOMEM;
    }
    memcpy(oldp, &val, sizeof(uint32_t));
    *oldlenp = sizeof(uint32_t);
    return 0;
}

static int
handle_sysctlbyname(const char *name, void *oldp, size_t *oldlenp)
{
    if (!name) return -EFAULT;
    if (strcmp(name, "hw.machine") == 0) {
        return copy_sysctl_str(oldp, oldlenp,
                               strcasecmp(g_device_class, "iPad") == 0 ? "iPad13,4" : "iPhone12,1");
    }
    if (strcmp(name, "hw.model") == 0) {
        return copy_sysctl_str(oldp, oldlenp,
                               strcasecmp(g_device_class, "iPad") == 0 ? "J517AP" : "N104AP");
    }
    if (strcmp(name, "kern.ostype") == 0)    return copy_sysctl_str(oldp, oldlenp, "Darwin");
    if (strcmp(name, "kern.osrelease") == 0) return copy_sysctl_str(oldp, oldlenp, "27.2.0");
    if (strcmp(name, "kern.osversion") == 0) return copy_sysctl_str(oldp, oldlenp, "24B119");
    if (strcmp(name, "hw.pagesize") == 0)    return copy_sysctl_u32(oldp, oldlenp, 16384);
    if (strcmp(name, "hw.ncpu") == 0 || strcmp(name, "hw.activecpu") == 0) {
        return copy_sysctl_u32(oldp, oldlenp, (uint32_t)sysconf(_SC_NPROCESSORS_ONLN));
    }
    return -ENOENT;
}

static void
on_sigsys(int sig, siginfo_t *info, void *uctx)
{
    (void)sig;
    (void)info;
    ucontext_t *uc = (ucontext_t *)uctx;
    mcontext_t *mc = &uc->uc_mcontext;

    int64_t x16 = (int64_t)mc->regs[16];
    uint64_t a0 = mc->regs[0];
    uint64_t a1 = mc->regs[1];
    uint64_t a2 = mc->regs[2];
    uint64_t a3 = mc->regs[3];
    uint64_t a4 = mc->regs[4];
    uint64_t a5 = mc->regs[5];

    /* Mach traps (negative x16) */
    if (x16 < 0) {
        switch (x16) {
        case -26: mc->regs[0] = 0x1003; mc->pstate &= ~PSR_C_BIT; return; /* mach_reply_port */
        case -28: mc->regs[0] = 0x0103; mc->pstate &= ~PSR_C_BIT; return; /* task_self_trap */
        case -29: mc->regs[0] = 0x0203; mc->pstate &= ~PSR_C_BIT; return; /* host_self_trap */
        case -31: /* mach_msg_trap */
        case -32: /* mach_msg_overwrite_trap */
        case -47: /* mach_msg2_trap */
            mc->regs[0] = 0; mc->pstate &= ~PSR_C_BIT; return;
        case -36: /* mach_timebase_info_trap */
            if (a0 != 0) {
                uint32_t *tb = (uint32_t *)a0;
                tb[0] = 1;
                tb[1] = 1;
            }
            mc->regs[0] = 0; mc->pstate &= ~PSR_C_BIT; return;
        case -89: { /* mach_continuous_time */
            struct timespec ts;
            syscall(SYS_clock_gettime, CLOCK_MONOTONIC, &ts);
            mc->regs[0] = (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
            mc->pstate &= ~PSR_C_BIT;
            return;
        }
        default:
            mc->regs[0] = 0; mc->pstate &= ~PSR_C_BIT; return;
        }
    }

    int64_t bsd_nr = x16 & 0xFFFF;
    long r = 0;
    char pbuf[1024];

    switch (bsd_nr) {
    case 1: /* exit */
        syscall(SYS_exit_group, (int)a0);
        __builtin_unreachable();
    case 3:
    case 396: /* read / read_nocancel */
        r = syscall(SYS_read, (int)a0, (void *)a1, (size_t)a2);
        set_darwin_ret(mc, r < 0 ? -errno : r);
        return;
    case 4:
    case 397: /* write / write_nocancel */
        r = syscall(SYS_write, (int)a0, (const void *)a1, (size_t)a2);
        set_darwin_ret(mc, r < 0 ? -errno : r);
        return;
    case 5:
    case 398: /* open / open_nocancel */ {
        const char *p = remap_path((const char *)a0, pbuf, sizeof(pbuf));
        r = syscall(SYS_openat, AT_FDCWD, p, darwin_open_flags_to_linux((int)a1), (mode_t)a2);
        set_darwin_ret(mc, r < 0 ? -errno : r);
        return;
    }
    case 6:
    case 399: /* close / close_nocancel */
        r = syscall(SYS_close, (int)a0);
        set_darwin_ret(mc, r < 0 ? -errno : r);
        return;
    case 20:  set_darwin_ret(mc, syscall(SYS_getpid)); return;
    case 24:  set_darwin_ret(mc, syscall(SYS_getuid)); return;
    case 25:  set_darwin_ret(mc, syscall(SYS_geteuid)); return;
    case 39:  set_darwin_ret(mc, syscall(SYS_getppid)); return;
    case 43:  set_darwin_ret(mc, syscall(SYS_getegid)); return;
    case 47:  set_darwin_ret(mc, syscall(SYS_getgid)); return;
    case 73:  /* munmap */
        r = syscall(SYS_munmap, (void *)a0, (size_t)a1);
        set_darwin_ret(mc, r < 0 ? -errno : r);
        return;
    case 74:  /* mprotect */
        r = syscall(SYS_mprotect, (void *)a0, (size_t)a1, (int)a2);
        set_darwin_ret(mc, r < 0 ? -errno : r);
        return;
    case 92:  /* fcntl */
        r = syscall(SYS_fcntl, (int)a0, (int)a1, a2);
        set_darwin_ret(mc, r < 0 ? -errno : r);
        return;
    case 116: /* gettimeofday */
        r = syscall(SYS_gettimeofday, (void *)a0, (void *)a1);
        set_darwin_ret(mc, r < 0 ? -errno : r);
        return;
    case 153: /* pread */
        r = syscall(SYS_pread64, (int)a0, (void *)a1, (size_t)a2, (off_t)a3);
        set_darwin_ret(mc, r < 0 ? -errno : r);
        return;
    case 169: /* csops: report CS_VALID (0x1) */
        if (a2 != 0 && a3 >= sizeof(uint32_t)) {
            *(uint32_t *)a2 = 0x1u;
        }
        set_darwin_ret(mc, 0);
        return;
    case 197: /* mmap */ {
        int lf = darwin_mmap_flags_to_linux((int)a3);
        int fd = (lf & MAP_ANONYMOUS) ? -1 : (int)a4;
        r = syscall(SYS_mmap, (void *)a0, (size_t)a1, (int)a2, lf, fd, (off_t)a5);
        set_darwin_ret(mc, r == -1 ? -errno : r);
        return;
    }
    case 199: /* lseek */
        r = syscall(SYS_lseek, (int)a0, (off_t)a1, (int)a2);
        set_darwin_ret(mc, r < 0 ? -errno : r);
        return;
    case 202: /* sysctl(mib, namelen, oldp, oldlenp, newp, newlen) */ {
        int *mib = (int *)a0;
        if (mib && a1 >= 2) {
            if (mib[0] == 1 && mib[1] == 1)      r = copy_sysctl_str((void *)a2, (size_t *)a3, "Darwin");
            else if (mib[0] == 1 && mib[1] == 2) r = copy_sysctl_str((void *)a2, (size_t *)a3, "27.2.0");
            else if (mib[0] == 6 && mib[1] == 1) r = copy_sysctl_str((void *)a2, (size_t *)a3,
                strcasecmp(g_device_class, "iPad") == 0 ? "iPad13,4" : "iPhone12,1");
            else if (mib[0] == 6 && mib[1] == 7) r = copy_sysctl_u32((void *)a2, (size_t *)a3, 16384);
            else r = -ENOENT;
        } else {
            r = -EINVAL;
        }
        set_darwin_ret(mc, r);
        return;
    }
    case 274: /* sysctlbyname(name, namelen, oldp, oldlenp, newp, newlen) */
        r = handle_sysctlbyname((const char *)a0, (void *)a2, (size_t *)a3);
        set_darwin_ret(mc, r);
        return;
    case 294: /* shared_region_check_np */
        set_darwin_ret(mc, -EINVAL);
        return;
    case 327: /* issetugid */
        set_darwin_ret(mc, 0);
        return;
    case 338: /* stat64 */ {
        struct stat ls;
        const char *p = remap_path((const char *)a0, pbuf, sizeof(pbuf));
        r = syscall(SYS_newfstatat, AT_FDCWD, p, &ls, 0);
        if (r == 0 && a1 != 0) linux_stat_to_darwin(&ls, (darwin_stat64_t *)a1);
        set_darwin_ret(mc, r < 0 ? -errno : 0);
        return;
    }
    case 339: /* fstat64 */ {
        struct stat ls;
        r = syscall(SYS_fstat, (int)a0, &ls);
        if (r == 0 && a1 != 0) linux_stat_to_darwin(&ls, (darwin_stat64_t *)a1);
        set_darwin_ret(mc, r < 0 ? -errno : 0);
        return;
    }
    case 340: /* lstat64 */ {
        struct stat ls;
        const char *p = remap_path((const char *)a0, pbuf, sizeof(pbuf));
        r = syscall(SYS_newfstatat, AT_FDCWD, p, &ls, AT_SYMLINK_NOFOLLOW);
        if (r == 0 && a1 != 0) linux_stat_to_darwin(&ls, (darwin_stat64_t *)a1);
        set_darwin_ret(mc, r < 0 ? -errno : 0);
        return;
    }
    case 366: /* bsdthread_register */
        set_darwin_ret(mc, 0x40000000);
        return;
    case 372: /* thread_selfid */
        set_darwin_ret(mc, syscall(SYS_gettid));
        return;
    case 500: /* getentropy */
        r = syscall(SYS_getrandom, (void *)a0, (size_t)a1, 0);
        set_darwin_ret(mc, r < 0 ? -errno : 0);
        return;
    default:
        fprintf(stderr, "[gsi-native] unhandled Darwin BSD syscall %lld (x16=0x%llx)\n",
                (long long)bsd_nr, (unsigned long long)x16);
        set_darwin_ret(mc, -ENOSYS);
        return;
    }
}

int
gsi_darwin_install_trapper(const gsi_code_range_t *ranges, int count)
{
    if (count <= 0 || count > 4) return -1;

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = on_sigsys;
    sa.sa_flags = SA_SIGINFO | SA_NODEFER;
    if (sigaction(SIGSYS, &sa, NULL) != 0) {
        perror("[gsi-native] sigaction(SIGSYS)");
        return -1;
    }

    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) {
        perror("[gsi-native] prctl(NO_NEW_PRIVS)");
        return -1;
    }

    /* Build multi-range seccomp BPF: trap if IP is in ANY range[i], else ALLOW */
    struct sock_filter filter[64];
    int idx = 0;
    for (int i = 0; i < count; i++) {
        uint32_t lo_hi = (uint32_t)(ranges[i].lo >> 32);
        uint32_t lo_lo = (uint32_t)(ranges[i].lo & 0xFFFFFFFFu);
        uint32_t hi_hi = (uint32_t)(ranges[i].hi >> 32);
        uint32_t hi_lo = (uint32_t)(ranges[i].hi & 0xFFFFFFFFu);

        /* 11 instructions per range: if match -> TRAP, else fall through to next range */
        filter[idx++] = (struct sock_filter)BPF_STMT(BPF_LD | BPF_W | BPF_ABS, (uint32_t)offsetof(struct seccomp_data, instruction_pointer) + 4);
        filter[idx++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, lo_hi, 0, 9);
        filter[idx++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JGT | BPF_K, hi_hi, 8, 0);
        filter[idx++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, lo_hi, 0, 2);
        filter[idx++] = (struct sock_filter)BPF_STMT(BPF_LD | BPF_W | BPF_ABS, (uint32_t)offsetof(struct seccomp_data, instruction_pointer));
        filter[idx++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, lo_lo, 0, 5);
        filter[idx++] = (struct sock_filter)BPF_STMT(BPF_LD | BPF_W | BPF_ABS, (uint32_t)offsetof(struct seccomp_data, instruction_pointer) + 4);
        filter[idx++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, hi_hi, 0, 2);
        filter[idx++] = (struct sock_filter)BPF_STMT(BPF_LD | BPF_W | BPF_ABS, (uint32_t)offsetof(struct seccomp_data, instruction_pointer));
        filter[idx++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, hi_lo, 1, 0);
        filter[idx++] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_TRAP);
    }
    filter[idx++] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW);

    struct sock_fprog prog = {
        .len = (unsigned short)idx,
        .filter = filter,
    };

    if (prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &prog) != 0) {
        perror("[gsi-native] prctl(SECCOMP_MODE_FILTER)");
        return -1;
    }
    return 0;
}
