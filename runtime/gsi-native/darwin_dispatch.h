/*
 * runtime/gsi-native/darwin_dispatch.h
 * Stage 2 Native Linux ARM64 -> Darwin/XNU syscall & Mach trap dispatcher.
 */
#ifndef GSI_DARWIN_DISPATCH_H
#define GSI_DARWIN_DISPATCH_H

#include <stdint.h>

void gsi_darwin_set_rootfs(const char *root_dir);
int  gsi_darwin_install_trapper(uintptr_t code_lo, uintptr_t code_hi);

#endif
