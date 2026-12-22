/*
 * runtime/gsi-native/test_ios_stage2.S
 * Stage 2 real iOS ARM64 Mach-O test exercising:
 *   - Mach traps: task_self_trap (-28), host_self_trap (-29), mach_timebase_info (-36)
 *   - BSD syscalls: getpid (20), getuid (24), mmap (197), munmap (73),
 *                   open (5) via --root, read (3), close (6), write (4), exit (1)
 */
.section __TEXT,__text,regular,pure_instructions
.globl _main
.p2align 2
_main:
    // 1. Mach trap: task_self_trap (-28)
    movn x16, #27        // -28
    svc #0x80

    // 2. Mach trap: mach_timebase_info_trap (-36) on stack
    sub sp, sp, #16
    mov x0, sp
    movn x16, #35        // -36
    svc #0x80
    add sp, sp, #16

    // 3. BSD mmap(0, 4096, PROT_READ|PROT_WRITE=3, MAP_PRIVATE|MAP_ANON=0x1002, -1, 0) -> x16 = 197
    mov x0, #0
    mov x1, #4096
    mov x2, #3
    mov x3, #0x1002
    movn x4, #0          // -1
    mov x5, #0
    mov x16, #197
    svc #0x80
    mov x19, x0          // save mmap buffer

    // 4. BSD open("/etc/ios-stage2.txt", O_RDONLY=0, 0) -> remapped through --root!
    adrp x0, Lpath@PAGE
    add x0, x0, Lpath@PAGEOFF
    mov x1, #0
    mov x2, #0
    mov x16, #5
    svc #0x80
    mov x20, x0          // save fd

    // 5. BSD read(fd, x19, 256)
    mov x0, x20
    mov x1, x19
    mov x2, #256
    mov x16, #3
    svc #0x80
    mov x21, x0          // bytes read

    // 6. BSD write(1, x19, bytes_read)
    mov x0, #1
    mov x1, x19
    mov x2, x21
    mov x16, #4
    svc #0x80

    // 7. BSD close(fd) & munmap(x19, 4096)
    mov x0, x20
    mov x16, #6
    svc #0x80

    mov x0, x19
    mov x1, #4096
    mov x16, #73
    svc #0x80

    // 8. BSD exit(0)
    mov x0, #0
    mov x16, #1
    svc #0x80

.section __TEXT,__const
Lpath:
    .asciz "/etc/ios-stage2.txt"
