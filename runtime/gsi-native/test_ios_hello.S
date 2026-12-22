/*
 * runtime/gsi-native/test_ios_hello.S
 * Real freestanding iOS ARM64 Mach-O test binary using Darwin svc #0x80 syscalls:
 *   x16 = 20 (getpid), x16 = 4 (write), x16 = 1 (exit)
 */
.section __TEXT,__text,regular,pure_instructions
.globl _main
.p2align 2
_main:
    // Darwin BSD getpid() -> x16 = 20
    mov x16, #20
    svc #0x80

    // Darwin BSD write(1, msg, msg_len) -> x16 = 4
    mov x0, #1
    adrp x1, Lmsg@PAGE
    add x1, x1, Lmsg@PAGEOFF
    mov x2, #Lmsg_end - Lmsg
    mov x16, #4
    svc #0x80

    // Darwin BSD exit(0) -> x16 = 1
    mov x0, #0
    mov x16, #1
    svc #0x80

.section __TEXT,__const
Lmsg:
    .ascii "[iOS Mach-O] HELLO FROM REAL iOS ARM64 BINARY RUNNING NATIVELY ON ANDROID LINUX (NO QEMU)!\n"
Lmsg_end:
