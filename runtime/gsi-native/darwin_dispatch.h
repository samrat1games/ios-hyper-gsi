/*
 * runtime/gsi-native/darwin_dispatch.h
 * Native Linux ARM64 -> Darwin/XNU syscall & Mach trap dispatcher (no QEMU).
 */
#ifndef GSI_DARWIN_DISPATCH_H
#define GSI_DARWIN_DISPATCH_H

#include <stdint.h>

int gsi_darwin_install_trapper(uintptr_t code_lo, uintptr_t code_hi);

#endif
