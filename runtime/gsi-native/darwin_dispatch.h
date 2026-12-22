/*
 * runtime/gsi-native/darwin_dispatch.h
 * Stage 3 Native Linux ARM64 -> Darwin/XNU syscall & Mach trap dispatcher.
 */
#ifndef GSI_DARWIN_DISPATCH_H
#define GSI_DARWIN_DISPATCH_H

#include <stdint.h>

typedef struct {
    uintptr_t lo;
    uintptr_t hi;
} gsi_code_range_t;

void gsi_darwin_set_rootfs(const char *root_dir);
void gsi_darwin_set_device_class(const char *device_class); /* "iPad" or "iPhone" */
int  gsi_darwin_install_trapper(const gsi_code_range_t *ranges, int count);

#endif
