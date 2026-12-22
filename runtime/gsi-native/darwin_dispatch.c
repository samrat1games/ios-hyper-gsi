/*
 * runtime/gsi-native/darwin_dispatch.c
 * Intercepts Darwin ARM64 `svc #0x80` syscalls executed inside the mapped Mach-O
 * code region [code_lo, code_hi) via Linux seccomp BPF (SECCOMP_RET_TRAP -> SIGSYS)
 * and translates BSD syscalls & Mach traps natively onto Android's Linux kernel.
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
#include <sys/syscall.h>
#include <ucontext.h>
#include <unistd.h>

#define PSR_C_BIT (1ULL << 29) /* ARM64 carry flag: Darwin signals syscall error */

static uintptr_t g_code_lo;
static uintptr_t g_code_hi;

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

    /* Mach traps have negative x16 (-1..-128) */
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
        default:
            mc->regs[0] = 0;
            mc->pstate &= ~PSR_C_BIT;
            return;
        }
    }

    /* Strip Darwin BSD class prefix (0x2000000) if present */
    int64_t bsd_nr = x16 & 0xFFFF;
    long r = 0;

    switch (bsd_nr) {
    case 1: /* BSD exit */
        syscall(SYS_exit_group, (int)a0);
        __builtin_unreachable();
    case 3: /* BSD read */
        r = syscall(SYS_read, (int)a0, (void *)a1, (size_t)a2);
        set_darwin_ret(mc, r < 0 ? -errno : r);
        return;
    case 4: /* BSD write */
        r = syscall(SYS_write, (int)a0, (const void *)a1, (size_t)a2);
        set_darwin_ret(mc, r < 0 ? -errno : r);
        return;
    case 5: /* BSD open */
        r = syscall(SYS_openat, AT_FDCWD, (const char *)a0, (int)a1, (mode_t)a2);
        set_darwin_ret(mc, r < 0 ? -errno : r);
        return;
    case 6: /* BSD close */
        r = syscall(SYS_close, (int)a0);
        set_darwin_ret(mc, r < 0 ? -errno : r);
        return;
    case 20: /* BSD getpid */
        r = syscall(SYS_getpid);
        set_darwin_ret(mc, r);
        return;
    case 73: /* BSD munmap */
        r = syscall(SYS_munmap, (void *)a0, (size_t)a1);
        set_darwin_ret(mc, r < 0 ? -errno : r);
        return;
    case 197: /* BSD mmap */
        r = syscall(SYS_mmap, (void *)a0, (size_t)a1, (int)a2, (int)a3, (int)a4, (off_t)a5);
        set_darwin_ret(mc, r == -1 ? -errno : r);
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
    g_code_lo = code_lo;
    g_code_hi = code_hi;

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

    /*
     * BPF filter: trap ONLY syscalls whose instruction_pointer is inside [code_lo, code_hi).
     * All Linux syscalls made by gsi-native itself (outside [code_lo, code_hi)) pass straight through!
     */
    uint32_t lo_hi = (uint32_t)(code_lo >> 32);
    uint32_t lo_lo = (uint32_t)(code_lo & 0xFFFFFFFFu);
    uint32_t hi_hi = (uint32_t)(code_hi >> 32);
    uint32_t hi_lo = (uint32_t)(code_hi & 0xFFFFFFFFu);

    struct sock_filter filter[] = {
        /* 0: Load upper 32 bits of instruction_pointer */
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, (uint32_t)offsetof(struct seccomp_data, instruction_pointer) + 4),
        /* 1: If ip_hi < lo_hi -> ALLOW (idx 11) */
        BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, lo_hi, 0, 9),
        /* 2: If ip_hi > hi_hi -> ALLOW (idx 11) */
        BPF_JUMP(BPF_JMP | BPF_JGT | BPF_K, hi_hi, 8, 0),
        /* 3: If ip_hi == lo_hi, check ip_lo >= lo_lo; else jump to idx 6 */
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, lo_hi, 0, 2),
        /* 4: Load lower 32 bits */
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, (uint32_t)offsetof(struct seccomp_data, instruction_pointer)),
        /* 5: If ip_lo < lo_lo -> ALLOW (idx 11) */
        BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, lo_lo, 0, 5),
        /* 6: Reload upper 32 bits */
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, (uint32_t)offsetof(struct seccomp_data, instruction_pointer) + 4),
        /* 7: If ip_hi == hi_hi, check ip_lo < hi_lo; else jump to idx 10 (TRAP) */
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, hi_hi, 0, 2),
        /* 8: Load lower 32 bits */
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, (uint32_t)offsetof(struct seccomp_data, instruction_pointer)),
        /* 9: If ip_lo >= hi_lo -> ALLOW (idx 11) */
        BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, hi_lo, 1, 0),
        /* 10: Inside [code_lo, code_hi) -> TRAP to SIGSYS */
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_TRAP),
        /* 11: Outside -> ALLOW native Linux syscall */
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
