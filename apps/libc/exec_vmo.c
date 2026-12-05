//
// apps/libc/exec_vmo.c — Executable VMO pre-touch helper
//

#include "libneva.h"

typedef struct {
    uint8_t ident[16];
    uint16_t type;
    uint16_t machine;
    uint32_t version;
    uint64_t entry;
    uint64_t phoff;
    uint64_t shoff;
    uint32_t flags;
    uint16_t ehsize;
    uint16_t phentsize;
    uint16_t phnum;
    uint16_t shentsize;
    uint16_t shnum;
    uint16_t shstrndx;
} NevaExecElfHeader;

typedef struct {
    uint32_t type;
    uint32_t flags;
    uint64_t offset;
    uint64_t vaddr;
    uint64_t paddr;
    uint64_t filesz;
    uint64_t memsz;
    uint64_t align;
} NevaExecProgramHeader;

#define NEVA_EXEC_PT_LOAD 1U
#define NEVA_EXEC_PF_WRITE 2U
#define NEVA_EXEC_MAX_PROGRAM_HEADERS 64U

static int exec_touch_vmo_page(uint32_t executable, uint64_t offset) {
    int64_t mapping = sys_mmap_raw(
        NULL, USER_PAGE_SIZE, VM_PROT_READ,
        VM_MAP_PRIVATE | VM_MAP_DONTFORK, executable, offset);
    if (mapping < (int64_t)USER_MMAP_BASE) return -1;
    (void)*(const volatile uint8_t*)(uintptr_t)mapping;
    return sys_munmap((void*)(uintptr_t)mapping, USER_PAGE_SIZE)
        == NEVA_STATUS_OK ? 0 : -1;
}

int neva_prepare_exec_vmo(uint32_t executable) {
    NevaVmObjectInfoV1 info = { 0 };
    NevaStatus queried = (NevaStatus)(int64_t)sys_rpc(
        executable, VM_OBJECT_RPC_QUERY,
        (uint64_t)(uintptr_t)&info, sizeof(info));
    if (queried != NEVA_STATUS_OK || info.magic != NEVA_VM_OBJECT_INFO_MAGIC) {
        return -1;
    }
    if ((info.flags & (VM_OBJECT_FLAG_PAGER_BACKED
                          | VM_OBJECT_FLAG_EXECUTABLE))
            != (VM_OBJECT_FLAG_PAGER_BACKED | VM_OBJECT_FLAG_EXECUTABLE)
        || info.size_bytes < USER_PAGE_SIZE) {
        return -1;
    }

    int64_t mapping = sys_mmap_raw(
        NULL, USER_PAGE_SIZE, VM_PROT_READ,
        VM_MAP_PRIVATE | VM_MAP_DONTFORK, executable, 0);
    if (mapping < (int64_t)USER_MMAP_BASE) return -1;
    const uint8_t* metadata = (const uint8_t*)(uintptr_t)mapping;
    NevaExecElfHeader header;
    memcpy(&header, metadata, sizeof(header));
    NevaExecProgramHeader segments[NEVA_EXEC_MAX_PROGRAM_HEADERS];
    int valid = header.ident[0] == 0x7FU && header.ident[1] == 'E'
        && header.ident[2] == 'L' && header.ident[3] == 'F'
        && header.phentsize == sizeof(NevaExecProgramHeader)
        && header.phnum > 0 && header.phnum <= NEVA_EXEC_MAX_PROGRAM_HEADERS
        && header.phoff <= USER_PAGE_SIZE
        && (uint64_t)header.phnum * sizeof(NevaExecProgramHeader)
            <= USER_PAGE_SIZE - header.phoff;
    if (valid) {
        memcpy(segments, metadata + header.phoff,
               (size_t)header.phnum * sizeof(NevaExecProgramHeader));
    }
    NevaStatus unmapped = sys_munmap(
        (void*)(uintptr_t)mapping, USER_PAGE_SIZE);
    if (!valid || unmapped != NEVA_STATUS_OK) return -1;

    for (uint16_t index = 0; index < header.phnum; index++) {
        const NevaExecProgramHeader* segment = &segments[index];
        if (segment->type != NEVA_EXEC_PT_LOAD
            || (segment->flags & NEVA_EXEC_PF_WRITE) == 0
            || segment->filesz == 0) {
            continue;
        }
        if (((segment->offset ^ segment->vaddr)
                & (USER_PAGE_SIZE - 1U)) != 0
            || segment->offset > info.size_bytes
            || segment->filesz > info.size_bytes - segment->offset) {
            return -1;
        }
        uint64_t page_start = segment->offset & ~(uint64_t)(USER_PAGE_SIZE - 1U);
        uint64_t end_raw = segment->offset + segment->filesz;
        if (end_raw > UINT64_MAX - (USER_PAGE_SIZE - 1U)) return -1;
        uint64_t page_end = (end_raw + USER_PAGE_SIZE - 1U)
            & ~(uint64_t)(USER_PAGE_SIZE - 1U);
        for (uint64_t off = page_start; off < page_end;
             off += USER_PAGE_SIZE) {
            if (exec_touch_vmo_page(executable, off) < 0) {
                return -1;
            }
        }
    }
    // Metadata is touched last so the kernel never parses an evicted page.
    return exec_touch_vmo_page(executable, 0);
}
