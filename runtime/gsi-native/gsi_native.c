/*
 * runtime/gsi-native/gsi_native.c
 * Stage 3 Native ARM64 iOS Mach-O + dyld runner on Android Linux (ZERO QEMU).
 * Usage: gsi-native [--root DIR] [--class iPad|iPhone] <ios-arm64-macho> [args...]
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
    *--sp = 0;
    *--sp = (uintptr_t)apple_path;
    *--sp = 0;
    *--sp = 0;
    for (int i = argc - 1; i >= 0; i--) {
        *--sp = (uintptr_t)argv[i];
    }
    *--sp = (uintptr_t)argc;
    *--sp = mh;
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
    const char *dev_class = getenv("MG_DEVICE_CLASS");
    int argi = 1;
    while (argi + 1 < argc) {
        if (strcmp(argv[argi], "--root") == 0) {
            rootfs = argv[argi + 1];
            argi += 2;
        } else if (strcmp(argv[argi], "--class") == 0) {
            dev_class = argv[argi + 1];
            argi += 2;
        } else {
            break;
        }
    }
    if (argi >= argc) {
        fprintf(stderr, "usage: gsi-native [--root DIR] [--class iPad|iPhone] <ios-arm64-macho> [args...]\n");
        return 1;
    }

    const char *bin_path = argv[argi];
    gsi_darwin_set_rootfs(rootfs);
    if (dev_class) gsi_darwin_set_device_class(dev_class);

    gsi_macho_image_t app;
    if (gsi_macho_load(bin_path, &app) != 0) {
        fprintf(stderr, "[gsi-native] failed to load Mach-O: %s\n", bin_path);
        return 1;
    }

    gsi_code_range_t ranges[2];
    int n_ranges = 0;
    ranges[n_ranges++] = (gsi_code_range_t){ .lo = app.code_lo, .hi = app.code_hi };

    uintptr_t entry = app.entry_addr;
    printf("[gsi-native] Stage 3 loaded '%s' (class=%s)\n", bin_path, dev_class ? dev_class : "iPhone");
    printf("[gsi-native]   __TEXT : 0x%lx..0x%lx (16KB aligned)\n",
           (unsigned long)app.code_lo, (unsigned long)app.code_hi);

    if (app.dylinker[0] != '\0' && rootfs != NULL) {
        char dyld_path[768];
        snprintf(dyld_path, sizeof(dyld_path), "%s%s", rootfs, app.dylinker);
        gsi_macho_image_t dyld;
        if (gsi_macho_load(dyld_path, &dyld) == 0) {
            printf("[gsi-native]   dyld   : '%s' -> 0x%lx..0x%lx\n",
                   dyld_path, (unsigned long)dyld.code_lo, (unsigned long)dyld.code_hi);
            ranges[n_ranges++] = (gsi_code_range_t){ .lo = dyld.code_lo, .hi = dyld.code_hi };
            entry = dyld.entry_addr;
        }
    }

    printf("[gsi-native]   entry  : 0x%lx (native ARM64, ZERO QEMU)\n", (unsigned long)entry);
    fflush(stdout);

    if (gsi_darwin_install_trapper(ranges, n_ranges) != 0) {
        fprintf(stderr, "[gsi-native] failed to install Darwin syscall trapper\n");
        return 1;
    }

    if (app.dylinker[0] != '\0' && entry != app.entry_addr) {
        jump_with_darwin_stack(entry, app.mh_addr, argc - argi, argv + argi, bin_path);
    }

    int (*fn)(int, char **) = (int (*)(int, char **))entry;
    return fn(argc - argi, argv + argi);
}
