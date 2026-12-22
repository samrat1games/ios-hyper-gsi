/*
 * runtime/gsi-native/gsi_native.c
 * Native ARM64 iOS Mach-O runner on Linux/Android (ZERO QEMU, ZERO VM).
 */
#include "darwin_dispatch.h"
#include "macho_loader.h"

#include <stdio.h>
#include <stdlib.h>

int
main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: gsi-native <ios-arm64-macho> [args...]\n");
        return 1;
    }

    gsi_macho_image_t img;
    if (gsi_macho_load(argv[1], &img) != 0) {
        fprintf(stderr, "[gsi-native] failed to load Mach-O: %s\n", argv[1]);
        return 1;
    }

    printf("[gsi-native] loaded iOS ARM64 Mach-O '%s'\n", argv[1]);
    printf("[gsi-native]   __TEXT : 0x%lx..0x%lx\n",
           (unsigned long)img.code_lo, (unsigned long)img.code_hi);
    printf("[gsi-native]   entry  : 0x%lx (native ARM64, NO QEMU)\n",
           (unsigned long)img.entry_addr);
    fflush(stdout);

    if (gsi_darwin_install_trapper(img.code_lo, img.code_hi) != 0) {
        fprintf(stderr, "[gsi-native] failed to install Darwin syscall trapper\n");
        return 1;
    }

    /* Jump directly into the iOS ARM64 Mach-O entry point on native Android CPU */
    int (*entry)(int, char **) = (int (*)(int, char **))img.entry_addr;
    return entry(argc - 1, argv + 1);
}
