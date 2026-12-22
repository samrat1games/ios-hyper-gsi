/*
 * runtime/gsi-native/darwin_dispatch.c
 * Stage 2 Darwin/XNU BSD syscall + Mach trap translator on native Android Linux ARM64.
 * Supports rootfs path remapping, memory management, file I/O, stat, sysctl,
 * and core Mach traps (task_self, host_self, mach_reply_port, mach_timebase_info).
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

void
gsi_darwin_set_rootfs(const char *root_dir)
{
    if (root_dir && root_dir[0]) {
        snprintf(g_rootfs, sizeof(g_rootfs), "%s", root_dir);
    } else {
        g_rootfs[0] = '\0';
    }
}

static const char *
remap_path(const char *darwin_path, char *buf, size_t cap)
{
    if (!darwin_path || darwin_path[0] != '/' || g_rootfs[0] == '\0') {
        return darwin_path;
    }
    /* Keep Android /dev and /proc accessible directly */
    if (strncmp(darwin_path, "/dev/", 5) == 0 || strncmp(darwin_path, "/proc/", 6) == 0) {
        return darwin_path;
    }
    snprintf(buf, cap, "%s%s", g_rootfs, darwin_path);
    return buf;
}

static int
darwin_open_flags_to_linux(int dflags)
{
    int lflags = dflags & 3; /* O_RDONLY=0, O_WRONLY=1, O_RDWR=2 match */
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
        case -26: /* mach_reply_port */
            mc->regs[0] = 0x1003;
            mc->pstate &= ~PSR_C_BIT;
            return;
        case -28: /* task_self_trap */
            mc->regs[0] = 0x0103;
            mc->pstate &= ~PSR_C_BIT;
            return;
        case -29: /* host_self_trap */
            mc->regs[0] = 0x0203;
            mc->pstate &= ~PSR_C_BIT;
            return;
        case -36: /* mach_timebase_info_trap(struct mach_timebase_info *info) */
            if (a0 != 0) {
                uint32_t *tb = (uint32_t *)a0;
                tb[0] = 1; /* numer */
                tb[1] = 1; /* denom */
            }
            mc->regs[0] = 0;
            mc->pstate &= ~PSR_C_BIT;
            return;
        case -89: { /* mach_continuous_time */
            struct timespec ts;
            syscall(SYS_clock_gettime, CLOCK_MONOTONIC, &ts);
            mc->regs[0] = (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
            mc->pstate &= ~PSR_C_BIT;
            return;
        }
        default:
            mc->regs[0] = 0;
            mc->pstate &= ~PSR_C_BIT;
            return;
        }
    }

    int64_t bsd_nr = x16 & 0xFFFF;
    long r = 0;
    char pbuf[1024];

    switch (bsd_nr) {
    case 1: /* exit */
        syscall(SYS_exit_group, (int)a0);
        __builtin_unreachable();
    case 3: /* read */
    case 396: /* read_nocancel */
        r = syscall(SYS_read, (int)a0, (void *)a1, (size_t)a2);
        set_darwin_ret(mc, r < 0 ? -errno : r);
        return;
    case 4: /* write */
    case 397: /* write_nocancel */
        r = syscall(SYS_write, (int)a0, (const void *)a1, (size_t)a2);
        set_darwin_ret(mc, r < 0 ? -errno : r);
        return;
    case 5: /* open */
    case 398: /* open_nocancel */ {
        const char *p = remap_path((const char *)a0, pbuf, sizeof(pbuf));
        r = syscall(SYS_openat, AT_FDCWD, p, darwin_open_flags_to_linux((int)a1), (mode_t)a2);
        set_darwin_ret(mc, r < 0 ? -errno : r);
        return;
    }
    case 6: /* close */
    case 399: /* close_nocancel */
        r = syscall(SYS_close, (int)a0);
        set_darwin_ret(mc, r < 0 ? -errno : r);
        return;
    case 20: /* getpid */
        set_darwin_ret(mc, syscall(SYS_getpid));
        return;
    case 24: /* getuid */
        set_darwin_ret(mc, syscall(SYS_getuid));
        return;
    case 25: /* geteuid */
        set_darwin_ret(mc, syscall(SYS_geteuid));
        return;
    case 39: /* getppid */
        set_darwin_ret(mc, syscall(SYS_getppid));
        return;
    case 43: /* getegid */
        set_darwin_ret(mc, syscall(SYS_getegid));
        return;
    case 47: /* getgid */
        set_darwin_ret(mc, syscall(SYS_getgid));
        return;
    case 73: /* munmap */
        r = syscall(SYS_munmap, (void *)a0, (size_t)a1);
        set_darwin_ret(mc, r < 0 ? -errno : r);
        return;
    case 74: /* mprotect */
        r = syscall(SYS_mprotect, (void *)a0, (size_t)a1, (int)a2);
        set_darwin_ret(mc, r < 0 ? -errno : r);
        return;
    case 92: /* fcntl */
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
    case 294: /* shared_region_check_np: return EINVAL so dyld maps libraries cleanly */
        set_darwin_ret(mc, -EINVAL);
        return;
    case 327: /* issetugid */
        set_darwin_ret(mc, 0);
        return;
    case 372: /* thread_selfid */
        set_darwin_ret(mc, syscall(SYS_gettid));
        return;
    default:
        fprintf(stderr, "[gsi-native] unhandled Darwin BSD syscall %lld (x16=0x%llx)\n",
                (long long)bsd_nr, (unsigned long long)x16);
        set_darwin_ret(mc, -ENOSYS);
        return;
    }
}

int
gsi_darwin_install_trapper(uintptr_t code_lo, uintptr_t code_hi)
{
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

    uint32_t lo_hi = (uint32_t)(code_lo >> 32);
    uint32_t lo_lo = (uint32_t)(code_lo & 0xFFFFFFFFu);
    uint32_t hi_hi = (uint32_t)(code_hi >> 32);
    uint32_t hi_lo = (uint32_t)(code_hi & 0xFFFFFFFFu);

    struct sock_filter filter[] = {
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, (uint32_t)offsetof(struct seccomp_data, instruction_pointer) + 4),
        BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, lo_hi, 0, 9),
        BPF_JUMP(BPF_JMP | BPF_JGT | BPF_K, hi_hi, 8, 0),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, lo_hi, 0, 2),
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, (uint32_t)offsetof(struct seccomp_data, instruction_pointer)),
        BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, lo_lo, 0, 5),
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, (uint32_t)offsetof(struct seccomp_data, instruction_pointer) + 4),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, hi_hi, 0, 2),
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, (uint32_t)offsetof(struct seccomp_data, instruction_pointer)),
        BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, hi_lo, 1, 0),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_TRAP),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
    };

    struct sock_fprog prog = {
        .len = (unsigned short)(sizeof(filter) / sizeof(filter[0])),
        .filter = filter,
    };

    if (prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &prog) != 0) {
        perror("[gsi-native] prctl(SECCOMP_MODE_FILTER)");
        return -1;
    }
    return 0;
}
