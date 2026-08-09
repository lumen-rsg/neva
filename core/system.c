//
// Created by cv2 on 27.03.2026.
//

#include <stddef.h>

#include "object.h"
#include "thread.h"
#include "cpulocal.h"
#include "debug.h"
#include "system.h"
#include "user_access.h"
#include "process_authority.h"
#include <stdint.h>

// Process info entry: 24 bytes
typedef struct {
    uint32_t pid;
    uint32_t state;
    uint32_t parent_pid;
    uint32_t uid;
    uint32_t gid;
    uint32_t _pad;
} ProcInfoEntry;

static int system_copy_to_caller(const NevaMessage* msg, uintptr_t destination,
                                 const void* source, size_t size) {
    return copy_to_rpc(msg, destination, source, size);
}

static uint64_t system_rpc(NevaObject* self, const NevaMessage* msg) {
    (void)self;
    if (msg->method == SYSTEM_RPC_GET_CPU_ID) {
        return cpulocal_get()->cpu_id;
    }
    if (msg->method == SYSTEM_RPC_UPTIME) {
        extern uint64_t scheduler_uptime_ms(void);
        return scheduler_uptime_ms();
    }
    if (msg->method == SYSTEM_RPC_PROC_LIST) {
        NevaThread* caller = msg->caller;
        if (!caller) return (uint64_t)-1;
        uintptr_t user_buf = (uintptr_t)msg->arg0;
        size_t buf_size = (size_t)msg->arg1;
        if (buf_size < sizeof(ProcInfoEntry)) return 0;

        ProcInfoEntry entries[32];
        size_t max_entries = buf_size / sizeof(ProcInfoEntry);
        if (max_entries > 32) max_entries = 32;
        int count = 0;
        extern NevaThread* scheduler_get_thread(int idx);
        for (int i = 0; i < 32 && (size_t)count < max_entries; i++) {
            NevaThread* t = scheduler_get_thread(i);
            if (!t) continue;
            if (!process_may_inspect(caller, t)) {
                scheduler_thread_release(t);
                continue;
            }

            ProcInfoEntry* entry = &entries[count];
            entry->pid = t->id;
            entry->state = (uint32_t)t->state;
            entry->parent_pid = t->parent_pid;
            entry->uid = (uint32_t)t->euid;
            entry->gid = (uint32_t)t->egid;
            entry->_pad = 0;
            count++;
            scheduler_thread_release(t);
        }
        if (count > 0 && system_copy_to_caller(msg, user_buf, entries,
                                               (size_t)count * sizeof(ProcInfoEntry)) < 0) {
            return (uint64_t)-1;
        }
        return (uint64_t)count;
    }
    if (msg->method == SYSTEM_RPC_MEM_INFO) {
        extern size_t kmalloc_get_used(void);
        extern size_t kmalloc_get_size(void);
        extern size_t pmm_free_count(void);
        extern size_t pmm_total_count(void);

        uint64_t info[4];
        info[0] = (uint64_t)kmalloc_get_used();
        info[1] = (uint64_t)kmalloc_get_size();
        info[2] = (uint64_t)pmm_free_count();
        info[3] = (uint64_t)pmm_total_count();

        if (system_copy_to_caller(msg, (uintptr_t)msg->arg0,
                                  info, sizeof(info)) < 0) {
            return (uint64_t)-1;
        }
        return 4;
    }
    if (msg->method == SYSTEM_RPC_KBD_DEBUG) {
        // layout: info[0]=irq_count, info[1]=key_count, info[2]=g_input_dev
        //         info[3]=used_idx(driver), info[4]=used_idx(device), info[5]=spi
        //         info[6]=transport_idx, info[7]=mmio_base
        //         info[8]=GIC ISENABLER readback, info[9]=GIC ITARGETSR readback
        extern volatile uint32_t g_irq_count;
        extern volatile uint32_t g_key_count;
        extern void* g_input_dev;
        extern void* g_debug_dev;
        extern uint32_t g_debug_spi;

        // Forward-declare the virtio-input debug struct (matches VirtioInputDev layout)
        struct {
            void* iface[2];    // IInputDevice base (vtable + ref_count)
            uintptr_t mmio_base;
            uint32_t version;
            uint32_t transport_idx;
            void* vring_mem;
            void* desc;
            void* avail;
            void* used;        // eventq_used
            uint16_t avail_idx;
            uint16_t used_idx; // eventq_used_idx (driver's view)
            uint32_t queue_size;
        } *dev = (void*)g_debug_dev;

        uint64_t info[20] = { 0 };

        info[0] = (uint64_t)g_irq_count;
        info[1] = (uint64_t)g_key_count;
        info[2] = (uint64_t)(uintptr_t)g_input_dev;

        // Read VirtioInputDev fields — offsets from start of struct:
        //   used_idx at offset 2*8 + 3*4 + 5*8 + 2*2 = 16+12+40+4 = 72... too fragile
        // Instead, just read the used ring idx directly from the stored pointers.
        // g_debug_dev layout: ... eventq_used (void*) at offset 2*8+3*4+1*8 = 32
        //                     ... used_idx (uint16_t) at offset 32+8+2 = 42
        // This is fragile. Better approach: expose a helper function.
        info[3] = 0;  // driver used_idx — filled below
        info[4] = 0;  // device used->idx — filled below
        info[5] = (uint64_t)g_debug_spi;

        // Read VirtioInputDev internals via byte offsets
        if (dev) {
            // Layout: interface(16), mmio_base(8), version(4), transport_idx(4),
            //         vring_mem(8), desc(8), avail(8), used(8),
            //         avail_idx(2), used_idx(2), queue_size(4), ...
            uintptr_t base = (uintptr_t)(void*)dev;
            uintptr_t* used_ptr = (uintptr_t*)(base + 56);
            uint16_t* used_idx_ptr = (uint16_t*)(base + 66);

            info[3] = (uint64_t)*used_idx_ptr;      // driver's used_idx (was reading avail_idx before)
            info[4] = 0;
            if (*used_ptr) {
                uint16_t* dev_idx = (uint16_t*)(*used_ptr + 2);
                info[4] = (uint64_t)*dev_idx;       // device's used->idx
            }
            info[5] = (uint64_t)g_debug_spi;

            // Read version and transport_idx from VirtioInputDev
            uint32_t* ver_ptr = (uint32_t*)(base + 24);
            uint32_t* tidx_ptr = (uint32_t*)(base + 28);
            info[12] = (uint64_t)*ver_ptr;
            info[13] = (uint64_t)*tidx_ptr;
        }

        // Read back GIC config for this SPI
        if (g_debug_spi >= 32) {
            uint32_t reg_n = g_debug_spi / 32;
            volatile uint32_t* isenabler = (volatile uint32_t*)(0x08000000UL + 0x0100 + reg_n * 4);
            volatile uint32_t* itargetsr = (volatile uint32_t*)(0x08000000UL + 0x0800 + (g_debug_spi / 4) * 4);
            volatile uint32_t* gicd_ctlr = (volatile uint32_t*)(0x08000000UL + 0x0000);
            volatile uint64_t* irouter = (volatile uint64_t*)(0x08000000UL + 0x6000 + (uint64_t)g_debug_spi * 8);
            volatile uint32_t* ispendr = (volatile uint32_t*)(0x08000000UL + 0x0200 + reg_n * 4);
            volatile uint32_t* isactiver = (volatile uint32_t*)(0x08000000UL + 0x0300 + reg_n * 4);
            info[6] = (uint64_t)*isenabler;
            info[7] = (uint64_t)*itargetsr;
            info[2] = ((uint64_t)*gicd_ctlr << 32) | (info[2] & 0xFFFFFFFF);
            info[1] = (*irouter << 32) | (info[1] & 0xFFFFFFFF);
            info[8] = (uint64_t)*ispendr;    // GICD_ISPENDR for this SPI's register
            info[9] = (uint64_t)*isactiver;  // GICD_ISACTIVER for this SPI's register

            // Read GICD_IGROUPR and GICD_ICFGR for this SPI
            volatile uint32_t* igroupr = (volatile uint32_t*)(0x08000000UL + 0x0080 + reg_n * 4);
            volatile uint32_t* icfgr = (volatile uint32_t*)(0x08000000UL + 0x0C00 + ((g_debug_spi / 16) * 4));
            // Pack: igroupr in upper 32, icfgr in lower 32
            info[9] = ((uint64_t)*igroupr << 32) | (uint64_t)*icfgr;
        }

        // Read virtio-mmio device status and interrupt status registers
        if (dev) {
            uintptr_t mmio = (uintptr_t)(void*)dev;
            // mmio_base is at offset 16 (after 16-byte IInputDevice)
            uintptr_t base = *(uintptr_t*)(mmio + 16);
            // VIRTIO_MMIO_STATUS at offset 0x070
            // VIRTIO_MMIO_INTERRUPT_STATUS at offset 0x060
            volatile uint32_t* dev_status = (volatile uint32_t*)(base + 0x070);
            volatile uint32_t* int_status = (volatile uint32_t*)(base + 0x060);
            info[10] = (uint64_t)*dev_status;
            info[11] = (uint64_t)*int_status;

            // Read VIRTIO_MMIO_VERSION directly from hardware (offset 0x004)
            volatile uint32_t* hw_version = (volatile uint32_t*)(base + 0x004);
            info[14] = (uint64_t)*hw_version;
        }

        // Scan ALL GICD_ISPENDR registers (SPIs 32-159)
        // Regs at offsets 0x0200 + n*4, each covers 32 SPIs
        volatile uint32_t* ispendr0 = (volatile uint32_t*)(0x08000000UL + 0x0200 + 0*4); // SPIs 32-63
        volatile uint32_t* ispendr1 = (volatile uint32_t*)(0x08000000UL + 0x0200 + 1*4); // SPIs 64-95
        volatile uint32_t* ispendr2 = (volatile uint32_t*)(0x08000000UL + 0x0200 + 2*4); // SPIs 96-127
        info[15] = (uint64_t)*ispendr0;
        info[16] = (uint64_t)*ispendr1;
        info[17] = (uint64_t)*ispendr2;

        // Scan ALL virtio-mmio transports for device_id=18 (find keyboard vs mouse)
        // Packed: upper 16 bits = count, then pairs of (transport_idx) packed in uint64_t
        uint32_t input_count = 0;
        uint32_t input_transports[4];
        for (uint32_t i = 0; i < 32 && input_count < 4; i++) {
            uintptr_t probe = 0x0A000000UL + i * 0x200UL;
            uint32_t magic = *(volatile uint32_t*)(probe + 0x000);
            if (magic != 0x74726976UL) continue;
            uint32_t did = *(volatile uint32_t*)(probe + 0x008);
            if (did == 18) {
                input_transports[input_count++] = i;
            }
        }
        // Pack into info[18..19]
        info[18] = (uint64_t)input_count;
        if (input_count >= 1) info[18] |= ((uint64_t)input_transports[0] << 16);
        if (input_count >= 2) info[18] |= ((uint64_t)input_transports[1] << 32);
        if (input_count >= 3) info[18] |= ((uint64_t)input_transports[2] << 48);
        if (input_count >= 4) info[19] = (uint64_t)input_transports[3];

        // Read handle_irq diagnostic counters
        extern volatile uint32_t g_irq_nontimer;
        extern volatile uint32_t g_unhandled_irq_count;
        extern volatile uint32_t g_last_unknown_intid;
        info[19] = ((uint64_t)g_irq_nontimer << 32) |
                   ((uint64_t)g_unhandled_irq_count << 16) | (uint64_t)g_last_unknown_intid;

        if (system_copy_to_caller(msg, (uintptr_t)msg->arg0,
                                  info, sizeof(info)) < 0) {
            return (uint64_t)-1;
        }
        return 20;
    }
    if (msg->method == SYSTEM_RPC_RANDOM) {
        extern uint64_t prng_next(void);
        return prng_next();
    }
    return 0;
}

static const INevaObjectVTable system_vtable = {
    .rpc = system_rpc,
    .get_type = NULL, .destroy = NULL
};

static NevaObject global_system_obj;

NevaObject* system_init(void) {
    object_init_typed(&global_system_obj, &system_vtable,
                      NEVA_OBJECT_SYSTEM);
    return &global_system_obj;
}
