/*
 * runtime/gsi-native/test_ios_stage3.S
 * Stage 3 real iOS ARM64 Mach-O test:
 *   Calls Darwin sysctlbyname("hw.machine") (x16=274) + getentropy (x16=500) + write (x16=4) + exit (x16=1)
 *   Prints the MobileGestalt/Darwin hw.machine ("iPad13,4" on tablet or "iPhone12,1" on phone)!
 */
.section __TEXT,__text,regular,pure_instructions
.globl _main
.p2align 2
_main:
    sub sp, sp, #64

    // 1. Darwin sysctlbyname("hw.machine", 0, buf, &len, 0, 0) -> x16 = 274
    mov x9, #32
    str x9, [sp, #48]       // len = 32
    adrp x0, Lkey@PAGE
    add x0, x0, Lkey@PAGEOFF
    mov x1, #0
    mov x2, sp              // oldp = sp
    add x3, sp, #48         // oldlenp = &len
    mov x4, #0
    mov x5, #0
    mov x16, #274
    svc #0x80

    // 2. Darwin getentropy(sp+32, 8) -> x16 = 500
    add x0, sp, #32
    mov x1, #8
    mov x16, #500
    svc #0x80

    // 3. write(1, prefix, len)
    mov x0, #1
    adrp x1, Lpre@PAGE
    add x1, x1, Lpre@PAGEOFF
    mov x2, #Lpre_end - Lpre
    mov x16, #4
    svc #0x80

    // 4. write(1, hw_machine_buf, len-1)
    mov x0, #1
    mov x1, sp
    ldr x2, [sp, #48]
    sub x2, x2, #1
    mov x16, #4
    svc #0x80

    // 5. write(1, "\n", 1)
    mov x0, #1
    adrp x1, Lnl@PAGE
    add x1, x1, Lnl@PAGEOFF
    mov x2, #1
    mov x16, #4
    svc #0x80

    // 6. exit(0)
    mov x0, #0
    mov x16, #1
    svc #0x80

.section __TEXT,__const
Lkey:
    .asciz "hw.machine"
Lpre:
    .ascii "[Stage 3 Native iOS] Darwin sysctl hw.machine = "
Lpre_end:
Lnl:
    .ascii "\n"
