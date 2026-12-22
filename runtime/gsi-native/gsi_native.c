/*
 * runtime/gsi-native/gsi_native.c
 * Stage 2 Native ARM64 iOS Mach-O + dyld runner on Android Linux (ZERO QEMU).
 * Usage: gsi-native [--root DIR] <ios-arm64-macho> [args...]
 */
#include "darwin_dispatch.h"
#include "macho_loader.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

static void
jump_with_darwin_stack(uintptr_t entry, uintptr_t mh, int argc, char **argv, const char *exec_path)
{
    /* Allocate 2 MB stack and lay out Darwin dyld initial stack:
     *   [sp+0]  mh_addr (for dyld)
     *   [sp+8]  argc
     *   [sp+16] argv[0..argc-1], NULL
     *           envp[0]=NULL
     *           apple[0]="executable_path=...", NULL
     */
    size_t stksz = 2 * 1024 * 1024;
    uint8_t *stk = mmap(NULL, stksz, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (stk == MAP_FAILED) {
        perror("[gsi-native] mmap stack");
        exit(1);
    }

    char apple_path[512];
    snprintf(apple_path, sizeof(apple_path), "executable_path=%s", exec_path);

    uintptr_t *sp = (uintptr_t *)(stk + stksz - 64);
    *--sp = 0;                       /* apple NULL */
    *--sp = (uintptr_t)apple_path;   /* apple[0] */
    *--sp = 0;                       /* envp NULL */
    *--sp = 0;                       /* argv NULL */
    for (int i = argc - 1; i >= 0; i--) {
        *--sp = (uintptr_t)argv[i];
    }
    *--sp = (uintptr_t)argc;
    *--sp = mh;
    /* Align SP to 16 bytes */
    if (((uintptr_t)sp & 0xF) != 0) {
        --sp;
    }

    __asm__ volatile(
        "mov sp, %0\n"
        "mov x0, %1\n"
        "mov x1, %2\n"
        "br %3\n"
        :
        : "r"(sp), "r"((uintptr_t)argc), "r"(argv), "r"(entry)
        : "x0", "x1", "memory"
    );
    __builtin_unreachable();
}

int
main(int argc, char **argv)
{
    const char *rootfs = NULL;
    int argi = 1;
    while (argi < argc && strcmp(argv[argi], "--root") == 0 && argi + 1 < argc) {
        rootfs = argv[argi + 1];
        argi += 2;
    }
    if (argi >= argc) {
        fprintf(stderr, "usage: gsi-native [--root DIR] <ios-arm64-macho> [args...]\n");
        return 1;
    }

    const char *bin_path = argv[argi];
    gsi_darwin_set_rootfs(rootfs);

    gsi_macho_image_t app;
    if (gsi_macho_load(bin_path, &app) != 0) {
        fprintf(stderr, "[gsi-native] failed to load Mach-O: %s\n", bin_path);
        return 1;
    }

    printf("[gsi-native] Stage 2 loaded '%s'\n", bin_path);
    printf("[gsi-native]   __TEXT : 0x%lx..0x%lx (16KB aligned)\n",
           (unsigned long)app.code_lo, (unsigned long)app.code_hi);

    uintptr_t trap_lo = app.code_lo;
    uintptr_t trap_hi = app.code_hi;
    uintptr_t entry = app.entry_addr;

    /* If dynamically linked and rootfs has /usr/lib/dyld, load dyld too */
    if (app.dylinker[0] != '\0' && rootfs != NULL) {
        char dyld_path[768];
        snprintf(dyld_path, sizeof(dyld_path), "%s%s", rootfs, app.dylinker);
        gsi_macho_image_t dyld;
        if (gsi_macho_load(dyld_path, &dyld) == 0) {
            printf("[gsi-native]   dyld   : '%s' -> 0x%lx..0x%lx (entry 0x%lx)\n",
                   dyld_path, (unsigned long)dyld.code_lo,
                   (unsigned long)dyld.code_hi, (unsigned long)dyld.entry_addr);
            if (dyld.code_lo < trap_lo) trap_lo = dyld.code_lo;
            if (dyld.code_hi > trap_hi) trap_hi = dyld.code_hi;
            entry = dyld.entry_addr;
        }
    }

    printf("[gsi-native]   entry  : 0x%lx (native ARM64, ZERO QEMU)\n", (unsigned long)entry);
    fflush(stdout);

    if (gsi_darwin_install_trapper(trap_lo, trap_hi) != 0) {
        fprintf(stderr, "[gsi-native] failed to install Darwin syscall trapper\n");
        return 1;
    }

    if (app.dylinker[0] != '\0' && entry != app.entry_addr) {
        jump_with_darwin_stack(entry, app.mh_addr, argc - argi, argv + argi, bin_path);
    }

    int (*fn)(int, char **) = (int (*)(int, char **))entry;
    return fn(argc - argi, argv + argi);
}
