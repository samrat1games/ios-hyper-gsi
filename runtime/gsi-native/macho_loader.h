/*
 * runtime/gsi-native/macho_loader.h
 * Stage 2 ARM64 Mach-O 64-bit loader: 16KB page alignment, LC_LOAD_DYLINKER,
 * Darwin initial stack (mh, argc, argv, envp, apple[]), and multi-image mapping.
 */
#ifndef GSI_MACHO_LOADER_H
#define GSI_MACHO_LOADER_H

#include <stdint.h>
#include <stddef.h>

typedef struct {
    uintptr_t load_bias;
    uintptr_t mh_addr;
    uintptr_t entry_addr;
    uintptr_t code_lo;
    uintptr_t code_hi;
    uintptr_t image_lo;
    uintptr_t image_hi;
    uint32_t  filetype;
    char      dylinker[256];
} gsi_macho_image_t;

int gsi_macho_load(const char *path, gsi_macho_image_t *out);

#endif
