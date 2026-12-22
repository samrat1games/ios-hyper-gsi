/*
 * runtime/gsi-native/macho_loader.c
 * Maps a real 64-bit ARM64 iOS Mach-O binary into Linux ARM64 virtual memory
 * with 16 KB page alignment (required for iOS adrp relocations) and LC_LOAD_DYLINKER parsing.
 */
#define _GNU_SOURCE
#include "macho_loader.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#define MH_MAGIC_64       0xfeedfacfu
#define CPU_TYPE_ARM64    0x0100000cu
#define LC_SEGMENT_64     0x19u
#define LC_UNIXTHREAD     0x05u
#define LC_LOAD_DYLINKER  0x0eu
#define LC_MAIN           0x80000028u

#define IOS_PAGE_SIZE     0x4000ULL /* 16 KB iOS ARM64 page size */

#define VM_PROT_READ      1
#define VM_PROT_WRITE     2
#define VM_PROT_EXECUTE   4

typedef struct {
    uint32_t magic;
    uint32_t cputype;
    uint32_t cpusubtype;
    uint32_t filetype;
    uint32_t ncmds;
    uint32_t sizeofcmds;
    uint32_t flags;
    uint32_t reserved;
} mach_header_64_t;

typedef struct {
    uint32_t cmd;
    uint32_t cmdsize;
} load_command_t;

typedef struct {
    uint32_t cmd;
    uint32_t cmdsize;
    char     segname[16];
    uint64_t vmaddr;
    uint64_t vmsize;
    uint64_t fileoff;
    uint64_t filesize;
    uint32_t maxprot;
    uint32_t initprot;
    uint32_t nsects;
    uint32_t flags;
} segment_command_64_t;

typedef struct {
    uint32_t cmd;
    uint32_t cmdsize;
    uint64_t entryoff;
    uint64_t stacksize;
} entry_point_command_t;

typedef struct {
    uint32_t cmd;
    uint32_t cmdsize;
    uint32_t name_offset;
} dylinker_command_t;

static int
vmprot_to_linux(uint32_t p)
{
    int out = 0;
    if (p & VM_PROT_READ)    out |= PROT_READ;
    if (p & VM_PROT_WRITE)   out |= PROT_WRITE;
    if (p & VM_PROT_EXECUTE) out |= PROT_EXEC;
    return out;
}

int
gsi_macho_load(const char *path, gsi_macho_image_t *out)
{
    memset(out, 0, sizeof(*out));
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        fprintf(stderr, "[gsi-native] open(%s): %s\n", path, strerror(errno));
        return -1;
    }

    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < (off_t)sizeof(mach_header_64_t)) {
        close(fd);
        return -1;
    }

    uint8_t *filebuf = malloc((size_t)st.st_size);
    if (!filebuf) {
        close(fd);
        return -1;
    }
    if (read(fd, filebuf, (size_t)st.st_size) != st.st_size) {
        free(filebuf);
        close(fd);
        return -1;
    }
    close(fd);

    const mach_header_64_t *hdr = (const mach_header_64_t *)filebuf;
    if (hdr->magic != MH_MAGIC_64 || hdr->cputype != CPU_TYPE_ARM64) {
        fprintf(stderr, "[gsi-native] not an ARM64 Mach-O (magic=0x%x cpu=0x%x)\n",
                hdr->magic, hdr->cputype);
        free(filebuf);
        return -1;
    }
    out->filetype = hdr->filetype;

    uint64_t min_va = UINT64_MAX, max_va = 0;
    uint64_t text_va = 0, text_size = 0;
    uint64_t entry_off = 0, entry_va = 0;
    int has_entry_off = 0, has_entry_va = 0;

    const uint8_t *cursor = filebuf + sizeof(mach_header_64_t);
    for (uint32_t i = 0; i < hdr->ncmds; i++) {
        const load_command_t *lc = (const load_command_t *)cursor;
        if (lc->cmd == LC_SEGMENT_64) {
            const segment_command_64_t *seg = (const segment_command_64_t *)cursor;
            if (strcmp(seg->segname, "__PAGEZERO") != 0 && seg->vmsize > 0) {
                if (seg->vmaddr < min_va) min_va = seg->vmaddr;
                if (seg->vmaddr + seg->vmsize > max_va) max_va = seg->vmaddr + seg->vmsize;
                if (strcmp(seg->segname, "__TEXT") == 0) {
                    text_va = seg->vmaddr;
                    text_size = seg->vmsize;
                }
            }
        } else if (lc->cmd == LC_MAIN) {
            const entry_point_command_t *ep = (const entry_point_command_t *)cursor;
            entry_off = ep->entryoff;
            has_entry_off = 1;
        } else if (lc->cmd == LC_UNIXTHREAD && lc->cmdsize >= 16 + 33 * 8) {
            const uint64_t *regs = (const uint64_t *)(cursor + 16);
            entry_va = regs[32];
            has_entry_va = 1;
        } else if (lc->cmd == LC_LOAD_DYLINKER) {
            const dylinker_command_t *dl = (const dylinker_command_t *)cursor;
            if (dl->name_offset < lc->cmdsize) {
                size_t maxlen = lc->cmdsize - dl->name_offset;
                if (maxlen >= sizeof(out->dylinker)) maxlen = sizeof(out->dylinker) - 1;
                memcpy(out->dylinker, cursor + dl->name_offset, maxlen);
                out->dylinker[maxlen] = '\0';
            }
        }
        cursor += lc->cmdsize;
    }

    if (min_va >= max_va) {
        fprintf(stderr, "[gsi-native] no loadable segments found\n");
        free(filebuf);
        return -1;
    }

    size_t host_pagesz = (size_t)sysconf(_SC_PAGESIZE);
    uint64_t aligned_min = min_va & ~(IOS_PAGE_SIZE - 1);
    uint64_t aligned_max = (max_va + IOS_PAGE_SIZE - 1) & ~(IOS_PAGE_SIZE - 1);
    size_t span = (size_t)(aligned_max - aligned_min);

    /* Over-allocate by 16 KB so we can guarantee 16 KB alignment for iOS adrp */
    void *raw = mmap(NULL, span + IOS_PAGE_SIZE, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (raw == MAP_FAILED) {
        perror("[gsi-native] mmap image");
        free(filebuf);
        return -1;
    }

    uintptr_t aligned_base = ((uintptr_t)raw + IOS_PAGE_SIZE - 1) & ~(uintptr_t)(IOS_PAGE_SIZE - 1);
    uintptr_t bias = aligned_base - (uintptr_t)aligned_min;
    out->load_bias = bias;
    out->image_lo = aligned_base;
    out->image_hi = aligned_base + span;

    cursor = filebuf + sizeof(mach_header_64_t);
    for (uint32_t i = 0; i < hdr->ncmds; i++) {
        const load_command_t *lc = (const load_command_t *)cursor;
        if (lc->cmd == LC_SEGMENT_64) {
            const segment_command_64_t *seg = (const segment_command_64_t *)cursor;
            if (strcmp(seg->segname, "__PAGEZERO") == 0 || seg->vmsize == 0) {
                cursor += lc->cmdsize;
                continue;
            }
            uintptr_t dst = bias + (uintptr_t)seg->vmaddr;
            if (seg->filesize > 0 && seg->fileoff + seg->filesize <= (uint64_t)st.st_size) {
                memcpy((void *)dst, filebuf + seg->fileoff, (size_t)seg->filesize);
            }
            uintptr_t p_lo = dst & ~(host_pagesz - 1);
            uintptr_t p_hi = (dst + (size_t)seg->vmsize + host_pagesz - 1) & ~(host_pagesz - 1);
            int prot = vmprot_to_linux(seg->initprot);
            if (prot & PROT_EXEC) {
                __builtin___clear_cache((char *)p_lo, (char *)p_hi);
            }
            mprotect((void *)p_lo, p_hi - p_lo, prot);
        }
        cursor += lc->cmdsize;
    }

    out->code_lo = bias + (uintptr_t)text_va;
    out->code_hi = out->code_lo + (size_t)text_size;
    out->mh_addr = out->code_lo;
    if (has_entry_off) {
        out->entry_addr = out->code_lo + (uintptr_t)entry_off;
    } else if (has_entry_va) {
        out->entry_addr = bias + (uintptr_t)entry_va;
    } else if (out->dylinker[0] == '\0') {
        fprintf(stderr, "[gsi-native] no entry point and no LC_LOAD_DYLINKER\n");
        free(filebuf);
        return -1;
    }

    free(filebuf);
    return 0;
}
