/*
 * runtime/gsi-native/macho_loader.h
 * Original lightweight ARM64 Mach-O 64-bit loader for ios-hyper-gsi native Android runtime.
 */
#ifndef GSI_MACHO_LOADER_H
#define GSI_MACHO_LOADER_H

#include <stdint.h>
#include <stddef.h>

typedef struct {
    uintptr_t load_bias;
    uintptr_t entry_addr;
    uintptr_t code_lo;
    uintptr_t code_hi;
    uintptr_t image_lo;
    uintptr_t image_hi;
    uint32_t  filetype;
} gsi_macho_image_t;

int gsi_macho_load(const char *path, gsi_macho_image_t *out);

#endif
