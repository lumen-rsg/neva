#include "virtio_gpu_internal.h"

static VirtioGpuDevice g_gpu;
static uint8_t g_fbcon_stack[8192] __attribute__((aligned(16)));
static uint8_t g_irq_stack[8192] __attribute__((aligned(16)));

static uint32_t startup_handle(const char* name, uint32_t type) {
    NevaStartupHandleV1 record;
    if (neva_startup_find(name, &record) != NEVA_STATUS_OK
        || (type != 0 && record.object_type != type)) {
        return NEVA_INVALID_HANDLE;
    }
    return record.handle;
}

static int fail_stage(const char* stage) {
    neva_log_kv(NEVA_LOG_ERR, "DRV_VIRTIO_GPU: stage=", stage);
    return -1;
}

static uint32_t reg_read(const VirtioGpuDevice* dev, uint32_t offset) {
    return dev->registers[offset / sizeof(uint32_t)];
}

static void reg_write(VirtioGpuDevice* dev, uint32_t offset, uint32_t value) {
    dev->registers[offset / sizeof(uint32_t)] = value;
}

static uint32_t transport_gpu_cfg_read32(const VirtioGpuDevice* dev,
                                         uint32_t cfg_offset) {
    if (dev->is_pci) {
        return *(const volatile uint32_t*)(dev->pci_device_cfg + cfg_offset);
    }
    return reg_read(dev, 0x100U + cfg_offset);
}

static void transport_gpu_cfg_write32(VirtioGpuDevice* dev,
                                      uint32_t cfg_offset, uint32_t value) {
    if (dev->is_pci) {
        *(volatile uint32_t*)(dev->pci_device_cfg + cfg_offset) = value;
        neva_memory_barrier();
    } else {
        reg_write(dev, 0x100U + cfg_offset, value);
    }
}

static void transport_notify_queue(VirtioGpuDevice* dev, uint32_t queue_index) {
    if (dev->is_pci) {
        if (queue_index >= 2U) return;
        uint32_t off = (uint32_t)dev->pci_queue_notify_off[queue_index]
            * dev->pci_notify_off_mult;
        if (off + sizeof(uint16_t) <= dev->pci_notify_bytes) {
            *(volatile uint16_t*)(dev->pci_notify_base + off) =
                (uint16_t)queue_index;
            neva_memory_barrier();
        }
    } else {
        reg_write(dev, VIRTIO_MMIO_QUEUE_NOTIFY, queue_index);
    }
}

static uint32_t transport_read_ack_isr(VirtioGpuDevice* dev) {
    if (dev->is_pci) {
        return (uint32_t)(*dev->pci_isr);
    }
    uint32_t status = reg_read(dev, VIRTIO_MMIO_INTERRUPT_STATUS);
    if (status) reg_write(dev, VIRTIO_MMIO_INTERRUPT_ACK, status);
    return status;
}

static uint8_t transport_get_status(const VirtioGpuDevice* dev) {
    if (dev->is_pci) {
        return dev->pci_common->device_status;
    }
    return (uint8_t)reg_read(dev, VIRTIO_MMIO_STATUS);
}

static void transport_set_status(VirtioGpuDevice* dev, uint8_t status) {
    if (dev->is_pci) {
        dev->pci_common->device_status = status;
        neva_memory_barrier();
        (void)dev->pci_common->device_status;
    } else {
        reg_write(dev, VIRTIO_MMIO_STATUS, status);
    }
}

static void transport_read_features(VirtioGpuDevice* dev,
                                    uint32_t* out_low, uint32_t* out_high) {
    if (dev->is_pci) {
        dev->pci_common->device_feature_select = 0U;
        neva_memory_barrier();
        *out_low = dev->pci_common->device_feature;
        dev->pci_common->device_feature_select = 1U;
        neva_memory_barrier();
        *out_high = dev->pci_common->device_feature;
    } else {
        reg_write(dev, VIRTIO_MMIO_DEVICE_FEATURES_SEL, 0U);
        *out_low = reg_read(dev, VIRTIO_MMIO_DEVICE_FEATURES);
        *out_high = 0U;
        if (dev->version == 2U) {
            reg_write(dev, VIRTIO_MMIO_DEVICE_FEATURES_SEL, 1U);
            *out_high = reg_read(dev, VIRTIO_MMIO_DEVICE_FEATURES);
        }
    }
}

static void transport_write_features(VirtioGpuDevice* dev, uint64_t accepted) {
    if (dev->is_pci) {
        dev->pci_common->driver_feature_select = 0U;
        dev->pci_common->driver_feature = (uint32_t)accepted;
        dev->pci_common->driver_feature_select = 1U;
        dev->pci_common->driver_feature = (uint32_t)(accepted >> 32);
        neva_memory_barrier();
    } else {
        reg_write(dev, VIRTIO_MMIO_DRIVER_FEATURES_SEL, 0U);
        reg_write(dev, VIRTIO_MMIO_DRIVER_FEATURES, (uint32_t)accepted);
        if (dev->version == 2U) {
            reg_write(dev, VIRTIO_MMIO_DRIVER_FEATURES_SEL, 1U);
            reg_write(dev, VIRTIO_MMIO_DRIVER_FEATURES,
                      (uint32_t)(accepted >> 32));
        }
    }
}

int vgpu_alloc_dma_chunk(VirtioGpuDevice* dev, uint32_t byte_length,
                         GpuDmaChunk* out) {
    NevaDmaAllocateV1 allocate = {
        .magic = NEVA_DMA_ALLOC_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(allocate),
        .byte_length = byte_length,
        .alignment = 4096U,
        .flags = NEVA_DMA_FLAGS_MASK,
    };
    int64_t buffer = (int64_t)sys_rpc(
        dev->dma_domain, DMA_DOMAIN_RPC_ALLOCATE,
        (uint64_t)(uintptr_t)&allocate, sizeof(allocate));
    if (buffer <= 0 || buffer > UINT32_MAX) return -1;

    NevaDmaBufferInfoV1 info;
    if ((NevaStatus)(int64_t)sys_rpc(
            (uint32_t)buffer, DMA_BUFFER_RPC_QUERY,
            (uint64_t)(uintptr_t)&info, sizeof(info)) != NEVA_STATUS_OK) {
        (void)sys_handle_close((uint32_t)buffer);
        return -1;
    }
    int64_t cpu = (int64_t)sys_rpc(
        (uint32_t)buffer, DMA_BUFFER_RPC_MAP_CPU, 0, 0);
    if (cpu <= 0) {
        (void)sys_handle_close((uint32_t)buffer);
        return -1;
    }

    *out = (GpuDmaChunk){
        .handle = (uint32_t)buffer,
        .cpu = (uint8_t*)(uintptr_t)cpu,
        .device_address = info.device_address,
        .byte_length = byte_length,
        .sync_generation = info.sync_generation,
        .coherent = (info.flags & NEVA_DMA_FLAG_COHERENT) != 0U ? 1U : 0U,
    };
    return 0;
}

static void free_dma_chunk(GpuDmaChunk* chunk) {
    if (!chunk || !chunk->handle) return;
    NevaResourceGenerationV1 unmap = {
        .magic = NEVA_RESOURCE_GENERATION_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(unmap),
        .expected_generation = chunk->sync_generation,
    };
    (void)sys_rpc(chunk->handle, DMA_BUFFER_RPC_UNMAP_CPU,
                  (uint64_t)(uintptr_t)&unmap, sizeof(unmap));
    (void)sys_handle_close(chunk->handle);
    memset(chunk, 0, sizeof(*chunk));
}

void vgpu_sync_dma_chunk(GpuDmaChunk* chunk, uint32_t offset, uint32_t len,
                         int to_cpu) {
    if (!chunk || !chunk->handle || len == 0) return;
    if (chunk->coherent) {
        neva_memory_barrier();
        return;
    }
    NevaDmaSyncV1 sync = {
        .magic = NEVA_DMA_SYNC_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(sync),
        .expected_generation = chunk->sync_generation,
        .offset = offset,
        .length = len,
        .flags = 0,
    };
    uint32_t method = to_cpu ? DMA_BUFFER_RPC_SYNC_FOR_CPU
                             : DMA_BUFFER_RPC_SYNC_FOR_DEVICE;
    if ((NevaStatus)(int64_t)sys_rpc(
            chunk->handle, method,
            (uint64_t)(uintptr_t)&sync, sizeof(sync)) == NEVA_STATUS_OK) {
        chunk->sync_generation++;
    }
}

static void sync_dma_chunk(GpuDmaChunk* chunk, uint32_t offset, uint32_t len) {
    vgpu_sync_dma_chunk(chunk, offset, len, 0);
}

static uint64_t virtio_gpu_now_ns(const VirtioGpuDevice* dev) {
    if (!dev || !dev->system_handle) return 0;
    if (dev->counter_freq != 0) {
        uint64_t ticks = 0;
#if defined(__aarch64__)
        uint64_t raw = 0;
        __asm__ volatile("mrs %0, cntpct_el0" : "=r"(raw));
        ticks = raw >= dev->counter_epoch ? (raw - dev->counter_epoch) : 0ULL;
#else
        ticks = sys_rpc(dev->system_handle, SYSTEM_RPC_COUNTER_TICKS, 0, 0);
#endif
        return (ticks / dev->counter_freq) * 1000000000ULL
            + ((ticks % dev->counter_freq) * 1000000000ULL)
                  / dev->counter_freq;
    }
    return sys_rpc(dev->system_handle, SYSTEM_RPC_UPTIME, 0, 0) * 1000000ULL;
}

static void complete_gpu_irq(VirtioGpuDevice* dev) {
    uint32_t status = transport_read_ack_isr(dev);
    dev->irq_count++;
    NevaIrqCompleteV1 complete = {
        .magic = NEVA_IRQ_COMPLETE_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(complete),
        .expected_generation = dev->irq_generation,
        .observed_count = dev->irq_count,
    };
    (void)sys_rpc(dev->irq_handle, IRQ_RPC_COMPLETE,
                  (uint64_t)(uintptr_t)&complete, sizeof(complete));

    if ((status & VIRTIO_MMIO_INT_CONFIG) != 0U) {
        uint32_t events = transport_gpu_cfg_read32(
            dev, VIRTIO_GPU_DEV_CFG_EVENTS_READ);
        if ((events & VIRTIO_GPU_EVENT_DISPLAY) != 0U) {
            transport_gpu_cfg_write32(dev, VIRTIO_GPU_DEV_CFG_EVENTS_CLEAR,
                                      events & VIRTIO_GPU_EVENT_DISPLAY);
            __atomic_store_n(&dev->config_changed, 1U, __ATOMIC_RELEASE);
            if (dev->display_event) (void)sys_event_signal(dev->display_event, 1);
            if (dev->wake_event) (void)sys_event_signal(dev->wake_event, 1);
        }
    }
    if ((status & VIRTIO_MMIO_INT_VRING) != 0U && dev->vring_event) {
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        if (__atomic_load_n(&dev->vring_waiters, __ATOMIC_SEQ_CST) != 0U) {
            (void)sys_event_signal(dev->vring_event, 1);
        }
    }
}

static void ack_irq_if_pending(VirtioGpuDevice* dev) {
    if (!dev->irq_handle
        || __atomic_load_n(&dev->irq_thread_started, __ATOMIC_ACQUIRE) != 0U
        || sys_event_wait(dev->irq_event, 0, EVENT_WAIT_NONBLOCK)
               != NEVA_STATUS_OK) {
        return;
    }
    complete_gpu_irq(dev);
}

static void gpu_irq_thread(uint64_t arg) {
    VirtioGpuDevice* dev = (VirtioGpuDevice*)(uintptr_t)arg;
    for (;;) {
        NevaStatus st = sys_event_wait(
            dev->irq_event, NEVA_DEADLINE_INFINITE, 0);
        if (st == NEVA_STATUS_OK) {
            complete_gpu_irq(dev);
        } else if (st != NEVA_STATUS_INTERRUPTED
                   && st != NEVA_STATUS_WOULD_BLOCK) {
            break;
        }
    }
    sys_thread_exit(0, 0, 0);
}

static int wait_for_queue_used(VirtioGpuDevice* dev,
                               GpuDmaChunk* dma,
                               uint32_t used_offset,
                               uint32_t used_bytes,
                               const uint16_t* used_seen,
                               uint16_t min_delta) {
    // VringUsed.index is at byte offset 2 regardless of ring size.
    const volatile uint16_t* used_idx =
        (const volatile uint16_t*)(dma->cpu + used_offset + sizeof(uint16_t));
    if (dma->coherent) {
        for (uint32_t spin = 0; spin < 256U; spin++) {
            neva_memory_barrier();
            if ((uint16_t)(*used_idx - *used_seen) >= min_delta) {
                if (__atomic_load_n(&dev->irq_thread_started, __ATOMIC_ACQUIRE) == 0U
                    && dev->irq_handle
                    && (dev->is_pci || reg_read(dev, VIRTIO_MMIO_INTERRUPT_STATUS) != 0)) {
                    ack_irq_if_pending(dev);
                }
                return 0;
            }
        }
    } else {
        vgpu_sync_dma_chunk(dma, used_offset, used_bytes, 1);
        neva_memory_barrier();
        if ((uint16_t)(*used_idx - *used_seen) >= min_delta) {
            if (__atomic_load_n(&dev->irq_thread_started, __ATOMIC_ACQUIRE) == 0U
                && dev->irq_handle
                && (dev->is_pci || reg_read(dev, VIRTIO_MMIO_INTERRUPT_STATUS) != 0)) {
                ack_irq_if_pending(dev);
            }
            return 0;
        }
    }
    if (__atomic_load_n(&dev->irq_thread_started, __ATOMIC_ACQUIRE) != 0U
        && dev->vring_event) {
        for (uint32_t rounds = 0; rounds < 64U; rounds++) {
            __atomic_store_n(&dev->vring_waiters, 1U, __ATOMIC_SEQ_CST);
            if (!dma->coherent) {
                vgpu_sync_dma_chunk(dma, used_offset, used_bytes, 1);
            }
            neva_memory_barrier();
            if ((uint16_t)(*used_idx - *used_seen) >= min_delta) {
                __atomic_store_n(&dev->vring_waiters, 0U, __ATOMIC_RELEASE);
                return 0;
            }
            uint64_t deadline = dev->system_handle
                ? (virtio_gpu_now_ns(dev) + 5000000000ULL)
                : NEVA_DEADLINE_INFINITE;
            NevaStatus st = sys_event_wait(dev->vring_event, deadline, 0);
            __atomic_store_n(&dev->vring_waiters, 0U, __ATOMIC_RELEASE);
            if (st != NEVA_STATUS_OK && st != NEVA_STATUS_TIMED_OUT
                && st != NEVA_STATUS_INTERRUPTED) {
                return -1;
            }
            if (!dma->coherent) {
                vgpu_sync_dma_chunk(dma, used_offset, used_bytes, 1);
            }
            neva_memory_barrier();
            if ((uint16_t)(*used_idx - *used_seen) >= min_delta) {
                return 0;
            }
            if (st == NEVA_STATUS_TIMED_OUT) break;
        }
        return -1;
    }
    if (dev->irq_handle) {
        for (uint32_t rounds = 0; rounds < 64U; rounds++) {
            uint64_t deadline = dev->system_handle
                ? (virtio_gpu_now_ns(dev) + 5000000000ULL)
                : NEVA_DEADLINE_INFINITE;
            NevaStatus st = sys_event_wait(dev->irq_event, deadline, 0);
            if (st != NEVA_STATUS_OK && st != NEVA_STATUS_TIMED_OUT) {
                return -1;
            }
            if (st == NEVA_STATUS_OK) {
                complete_gpu_irq(dev);
            }
            if (!dma->coherent) {
                vgpu_sync_dma_chunk(dma, used_offset, used_bytes, 1);
            }
            neva_memory_barrier();
            if ((uint16_t)(*used_idx - *used_seen) >= min_delta) {
                return 0;
            }
            if (st == NEVA_STATUS_TIMED_OUT) break;
        }
        return -1;
    }
    for (uint32_t spin = 0; spin < 2000000U; spin++) {
        if (!dma->coherent && (spin & 63U) == 0U) {
            vgpu_sync_dma_chunk(dma, used_offset, used_bytes, 1);
        }
        neva_memory_barrier();
        if ((uint16_t)(*used_idx - *used_seen) >= min_delta) {
            return 0;
        }
        if ((spin & 0xFFU) == 0) sys_yield();
    }
    return -1;
}

static void harvest_ctrl_used(VirtioGpuDevice* dev, uint32_t* sync_done_mask) {
    if (!dev || !dev->ctrl_dma.cpu) return;
    VringCtrlUsed* used =
        (VringCtrlUsed*)(dev->ctrl_dma.cpu + VGPU_CTRL_USED_OFFSET);
    vgpu_sync_dma_chunk(&dev->ctrl_dma, VGPU_CTRL_USED_OFFSET,
                        sizeof(VringCtrlUsed), 1);
    neva_memory_barrier();
    while (dev->ctrl_used != used->index) {
        VringUsedElement elem = used->ring[dev->ctrl_used % VGPU_CTRL_QUEUE_SIZE];
        dev->ctrl_used++;
        if (elem.id < VGPU_CTRL_ASYNC_DESC_BASE) {
            if (sync_done_mask && (elem.id & 1U) == 0U) {
                *sync_done_mask |= (1U << (elem.id >> 1));
            }
            continue;
        }
        for (uint32_t s = 0U; s < VGPU_CTRL_ASYNC_SLOTS; s++) {
            GpuAsyncFenceSlot* slot = &dev->async_fences[s];
            if (slot->active && slot->desc_head == (uint16_t)elem.id) {
                if (slot->fence_id > dev->completed_fence_id) {
                    dev->completed_fence_id = slot->fence_id;
                }
                memset(slot, 0, sizeof(*slot));
                if (dev->async_inflight > 0U) dev->async_inflight--;
                break;
            }
        }
    }
}

void vgpu_poll_ctrl_completions(VirtioGpuDevice* dev) {
    if (!dev || !dev->ctrl_dma.cpu || dev->async_inflight == 0U) return;
    harvest_ctrl_used(dev, NULL);
}

static int vgpu_fence_is_pending(const VirtioGpuDevice* dev,
                                 uint64_t target_fence, uint32_t ctx_id) {
    if (!dev || dev->async_inflight == 0U) return 0;
    for (uint32_t s = 0U; s < VGPU_CTRL_ASYNC_SLOTS; s++) {
        if (!dev->async_fences[s].active) continue;
        if (ctx_id != 0U && dev->async_fences[s].ctx_id != ctx_id) continue;
        if (target_fence == UINT64_MAX
            || dev->async_fences[s].fence_id <= target_fence) {
            return 1;
        }
    }
    return 0;
}

int vgpu_wait_fence(VirtioGpuDevice* dev, uint64_t target_fence,
                    uint32_t ctx_id) {
    if (!dev) return -1;
    vgpu_poll_ctrl_completions(dev);
    while (vgpu_fence_is_pending(dev, target_fence, ctx_id)) {
        if (wait_for_queue_used(dev, &dev->ctrl_dma, VGPU_CTRL_USED_OFFSET,
                                sizeof(VringCtrlUsed), &dev->ctrl_used, 1U) < 0) {
            return -1;
        }
        harvest_ctrl_used(dev, NULL);
    }
    return 0;
}

int vgpu_alloc_async_slot(VirtioGpuDevice* dev) {
    if (!dev) return -1;
    vgpu_poll_ctrl_completions(dev);
    for (uint32_t s = 0U; s < VGPU_CTRL_ASYNC_SLOTS; s++) {
        if (!dev->async_fences[s].active) return (int)s;
    }
    // All async slots busy: wait for the oldest in-flight fence to complete.
    uint64_t oldest = UINT64_MAX;
    for (uint32_t s = 0U; s < VGPU_CTRL_ASYNC_SLOTS; s++) {
        if (dev->async_fences[s].active
            && dev->async_fences[s].fence_id < oldest) {
            oldest = dev->async_fences[s].fence_id;
        }
    }
    if (oldest == UINT64_MAX || vgpu_wait_fence(dev, oldest, 0U) < 0) return -1;
    for (uint32_t s = 0U; s < VGPU_CTRL_ASYNC_SLOTS; s++) {
        if (!dev->async_fences[s].active) return (int)s;
    }
    return -1;
}

int vgpu_submit_ctrl_cmd_async(VirtioGpuDevice* dev, uint32_t slot,
                               const void* cmd, uint32_t cmd_len,
                               uint64_t extra_iova, uint32_t extra_len,
                               uint32_t ctx_id, uint32_t owner_pid,
                               uint64_t fence_id) {
    if (!dev || slot >= VGPU_CTRL_ASYNC_SLOTS || !cmd || cmd_len == 0U
        || cmd_len > VGPU_CTRL_ASYNC_STRIDE || dev->async_fences[slot].active) {
        return -1;
    }
    uint32_t cmd_off = VGPU_CTRL_ASYNC_CMD_BASE + slot * VGPU_CTRL_ASYNC_STRIDE;
    uint32_t resp_off = VGPU_CTRL_ASYNC_RESP_BASE + slot * VGPU_CTRL_ASYNC_STRIDE;
    uint16_t head = (uint16_t)(VGPU_CTRL_ASYNC_DESC_BASE + slot * 3U);

    memcpy(dev->ctrl_dma.cpu + cmd_off, cmd, cmd_len);
    memset(dev->ctrl_dma.cpu + resp_off, 0, sizeof(VirtioGpuCtrlHeader));
    sync_dma_chunk(&dev->ctrl_dma, cmd_off, cmd_len);

    VringDescriptor* desc = (VringDescriptor*)(
        dev->ctrl_dma.cpu + VGPU_CTRL_DESC_OFFSET);
    VringCtrlAvailable* avail = (VringCtrlAvailable*)(
        dev->ctrl_dma.cpu + VGPU_CTRL_AVAIL_OFFSET);

    if (extra_len > 0U && extra_iova != 0ULL) {
        desc[head] = (VringDescriptor){
            .address = dev->ctrl_dma.device_address + cmd_off,
            .length = cmd_len,
            .flags = VRING_DESC_F_NEXT,
            .next = (uint16_t)(head + 1U),
        };
        desc[head + 1U] = (VringDescriptor){
            .address = extra_iova,
            .length = extra_len,
            .flags = VRING_DESC_F_NEXT,
            .next = (uint16_t)(head + 2U),
        };
        desc[head + 2U] = (VringDescriptor){
            .address = dev->ctrl_dma.device_address + resp_off,
            .length = sizeof(VirtioGpuCtrlHeader),
            .flags = VRING_DESC_F_WRITE,
            .next = 0,
        };
    } else {
        desc[head] = (VringDescriptor){
            .address = dev->ctrl_dma.device_address + cmd_off,
            .length = cmd_len,
            .flags = VRING_DESC_F_NEXT,
            .next = (uint16_t)(head + 1U),
        };
        desc[head + 1U] = (VringDescriptor){
            .address = dev->ctrl_dma.device_address + resp_off,
            .length = sizeof(VirtioGpuCtrlHeader),
            .flags = VRING_DESC_F_WRITE,
            .next = 0,
        };
    }
    dev->async_fences[slot] = (GpuAsyncFenceSlot){
        .active = 1U,
        .desc_head = head,
        .ctx_id = ctx_id,
        .owner_pid = owner_pid,
        .fence_id = fence_id,
    };
    dev->async_inflight++;

    avail->ring[dev->ctrl_available % VGPU_CTRL_QUEUE_SIZE] = head;
    neva_memory_barrier();
    dev->ctrl_available++;
    avail->index = dev->ctrl_available;
    sync_dma_chunk(&dev->ctrl_dma, VGPU_CTRL_DESC_OFFSET,
                   VGPU_CTRL_AVAIL_OFFSET + sizeof(VringCtrlAvailable));
    neva_memory_barrier();
    transport_notify_queue(dev, 0U);
    return 0;
}

int vgpu_send_ctrl_cmd_ext(VirtioGpuDevice* dev, const void* cmd,
                           uint32_t cmd_len, uint64_t extra_iova,
                           uint32_t extra_len, void* resp, uint32_t resp_len) {
    if (!cmd || !resp || cmd_len == 0 || resp_len == 0
        || cmd_len > 4096U || resp_len > 4096U) {
        return -1;
    }
    uint8_t* dma_cmd = dev->ctrl_dma.cpu + VGPU_CTRL_CMD_OFFSET;
    uint8_t* dma_resp = dev->ctrl_dma.cpu + VGPU_CTRL_RESP_OFFSET;
    memcpy(dma_cmd, cmd, cmd_len);
    memset(dma_resp, 0, resp_len);
    sync_dma_chunk(&dev->ctrl_dma, VGPU_CTRL_CMD_OFFSET, cmd_len);

    VringDescriptor* desc = (VringDescriptor*)(
        dev->ctrl_dma.cpu + VGPU_CTRL_DESC_OFFSET);
    VringCtrlAvailable* avail = (VringCtrlAvailable*)(
        dev->ctrl_dma.cpu + VGPU_CTRL_AVAIL_OFFSET);

    if (extra_len > 0U && extra_iova != 0ULL) {
        desc[0] = (VringDescriptor){
            .address = dev->ctrl_dma.device_address + VGPU_CTRL_CMD_OFFSET,
            .length = cmd_len,
            .flags = VRING_DESC_F_NEXT,
            .next = 1,
        };
        desc[1] = (VringDescriptor){
            .address = extra_iova,
            .length = extra_len,
            .flags = VRING_DESC_F_NEXT,
            .next = 2,
        };
        desc[2] = (VringDescriptor){
            .address = dev->ctrl_dma.device_address + VGPU_CTRL_RESP_OFFSET,
            .length = resp_len,
            .flags = VRING_DESC_F_WRITE,
            .next = 0,
        };
    } else {
        desc[0] = (VringDescriptor){
            .address = dev->ctrl_dma.device_address + VGPU_CTRL_CMD_OFFSET,
            .length = cmd_len,
            .flags = VRING_DESC_F_NEXT,
            .next = 1,
        };
        desc[1] = (VringDescriptor){
            .address = dev->ctrl_dma.device_address + VGPU_CTRL_RESP_OFFSET,
            .length = resp_len,
            .flags = VRING_DESC_F_WRITE,
            .next = 0,
        };
    }
    avail->ring[dev->ctrl_available % VGPU_CTRL_QUEUE_SIZE] = 0;
    neva_memory_barrier();
    dev->ctrl_available++;
    avail->index = dev->ctrl_available;
    sync_dma_chunk(&dev->ctrl_dma, VGPU_CTRL_DESC_OFFSET,
                   VGPU_CTRL_AVAIL_OFFSET + sizeof(VringCtrlAvailable));
    neva_memory_barrier();
    transport_notify_queue(dev, 0U);

    uint32_t done_mask = 0U;
    while ((done_mask & 1U) == 0U) {
        if (wait_for_queue_used(dev, &dev->ctrl_dma, VGPU_CTRL_USED_OFFSET,
                                sizeof(VringCtrlUsed), &dev->ctrl_used, 1U) < 0) {
            return -1;
        }
        harvest_ctrl_used(dev, &done_mask);
    }
    vgpu_sync_dma_chunk(&dev->ctrl_dma, VGPU_CTRL_RESP_OFFSET, resp_len, 1);
    memcpy(resp, dma_resp, resp_len);
    return 0;
}

static int send_ctrl_cmd(VirtioGpuDevice* dev, const void* cmd,
                         uint32_t cmd_len, void* resp, uint32_t resp_len) {
    return vgpu_send_ctrl_cmd_ext(dev, cmd, cmd_len, 0ULL, 0U, resp, resp_len);
}

int vgpu_send_ctrl_cmd_batch(VirtioGpuDevice* dev,
                             const GpuCtrlBatchItem* items, uint32_t count) {
    if (!dev || !items || count == 0U || count > VGPU_CTRL_BATCH_MAX) {
        return -1;
    }
    if (count == 1U) {
        return vgpu_send_ctrl_cmd_ext(dev, items[0].cmd, items[0].cmd_len,
                                      0ULL, 0U, items[0].resp,
                                      items[0].resp_len);
    }
    for (uint32_t i = 0U; i < count; i++) {
        if (!items[i].cmd || !items[i].resp
            || items[i].cmd_len == 0U || items[i].resp_len == 0U
            || items[i].cmd_len > VGPU_CTRL_BATCH_STRIDE
            || items[i].resp_len > VGPU_CTRL_BATCH_STRIDE) {
            return -1;
        }
    }

    VringDescriptor* desc = (VringDescriptor*)(
        dev->ctrl_dma.cpu + VGPU_CTRL_DESC_OFFSET);
    VringCtrlAvailable* avail = (VringCtrlAvailable*)(
        dev->ctrl_dma.cpu + VGPU_CTRL_AVAIL_OFFSET);

    uint32_t max_cmd_end = 0U;
    uint32_t max_resp_end = 0U;
    for (uint32_t i = 0U; i < count; i++) {
        uint32_t cmd_off = VGPU_CTRL_CMD_OFFSET + i * VGPU_CTRL_BATCH_STRIDE;
        uint32_t resp_off = VGPU_CTRL_RESP_OFFSET + i * VGPU_CTRL_BATCH_STRIDE;
        memcpy(dev->ctrl_dma.cpu + cmd_off, items[i].cmd, items[i].cmd_len);
        memset(dev->ctrl_dma.cpu + resp_off, 0, items[i].resp_len);
        uint32_t cmd_end = (i * VGPU_CTRL_BATCH_STRIDE) + items[i].cmd_len;
        uint32_t resp_end = (i * VGPU_CTRL_BATCH_STRIDE) + items[i].resp_len;
        if (cmd_end > max_cmd_end) max_cmd_end = cmd_end;
        if (resp_end > max_resp_end) max_resp_end = resp_end;

        uint16_t head = (uint16_t)(i * 2U);
        desc[head] = (VringDescriptor){
            .address = dev->ctrl_dma.device_address + cmd_off,
            .length = items[i].cmd_len,
            .flags = VRING_DESC_F_NEXT,
            .next = (uint16_t)(head + 1U),
        };
        desc[head + 1U] = (VringDescriptor){
            .address = dev->ctrl_dma.device_address + resp_off,
            .length = items[i].resp_len,
            .flags = VRING_DESC_F_WRITE,
            .next = 0,
        };
        avail->ring[(dev->ctrl_available + i) % VGPU_CTRL_QUEUE_SIZE] = head;
    }

    sync_dma_chunk(&dev->ctrl_dma, VGPU_CTRL_CMD_OFFSET, max_cmd_end);
    neva_memory_barrier();
    dev->ctrl_available = (uint16_t)(dev->ctrl_available + count);
    avail->index = dev->ctrl_available;
    sync_dma_chunk(&dev->ctrl_dma, VGPU_CTRL_DESC_OFFSET,
                   VGPU_CTRL_AVAIL_OFFSET + sizeof(VringCtrlAvailable));
    neva_memory_barrier();
    transport_notify_queue(dev, 0U);

    uint32_t expected_mask = (1U << count) - 1U;
    uint32_t done_mask = 0U;
    while ((done_mask & expected_mask) != expected_mask) {
        if (wait_for_queue_used(dev, &dev->ctrl_dma, VGPU_CTRL_USED_OFFSET,
                                sizeof(VringCtrlUsed), &dev->ctrl_used, 1U) < 0) {
            return -1;
        }
        harvest_ctrl_used(dev, &done_mask);
    }

    vgpu_sync_dma_chunk(&dev->ctrl_dma, VGPU_CTRL_RESP_OFFSET, max_resp_end, 1);
    for (uint32_t i = 0U; i < count; i++) {
        uint32_t resp_off = VGPU_CTRL_RESP_OFFSET + i * VGPU_CTRL_BATCH_STRIDE;
        memcpy(items[i].resp, dev->ctrl_dma.cpu + resp_off, items[i].resp_len);
    }
    return 0;
}

static void reap_cursor_completions(VirtioGpuDevice* dev) {
    if (!dev || !dev->cursor_dma.cpu || dev->cursor_inflight == 0U) return;
    VringCursorUsed* used =
        (VringCursorUsed*)(dev->cursor_dma.cpu + VGPU_CURSOR_USED_OFFSET);
    vgpu_sync_dma_chunk(&dev->cursor_dma, VGPU_CURSOR_USED_OFFSET,
                        sizeof(VringCursorUsed), 1);
    neva_memory_barrier();
    while (dev->cursor_used != used->index) {
        VringUsedElement elem =
            used->ring[dev->cursor_used % VGPU_CURSOR_QUEUE_SIZE];
        dev->cursor_used++;
        uint32_t slot = elem.id >> 1;
        if (slot < VGPU_CURSOR_ASYNC_SLOTS && dev->cursor_slot_busy[slot]) {
            dev->cursor_slot_busy[slot] = 0U;
            if (dev->cursor_inflight > 0U) dev->cursor_inflight--;
        }
    }
}

static int send_cursor_cmd(VirtioGpuDevice* dev, const VirtioGpuUpdateCursor* cmd) {
    if (!dev->cursor_ready || !cmd) return -1;
    reap_cursor_completions(dev);

    int free_slot = -1;
    for (uint32_t s = 0U; s < VGPU_CURSOR_ASYNC_SLOTS; s++) {
        if (!dev->cursor_slot_busy[s]) {
            free_slot = (int)s;
            break;
        }
    }
    if (free_slot < 0) {
        if (wait_for_queue_used(dev, &dev->cursor_dma, VGPU_CURSOR_USED_OFFSET,
                                sizeof(VringCursorUsed),
                                &dev->cursor_used, 1U) < 0) {
            return -1;
        }
        reap_cursor_completions(dev);
        for (uint32_t s = 0U; s < VGPU_CURSOR_ASYNC_SLOTS; s++) {
            if (!dev->cursor_slot_busy[s]) {
                free_slot = (int)s;
                break;
            }
        }
        if (free_slot < 0) return -1;
    }

    uint32_t slot = (uint32_t)free_slot;
    uint32_t cmd_off = VGPU_CURSOR_CMD_OFFSET + slot * VGPU_CURSOR_CMD_STRIDE;
    uint32_t resp_off = VGPU_CURSOR_RESP_OFFSET + slot * VGPU_CURSOR_RESP_STRIDE;
    uint16_t head = (uint16_t)(slot * 2U);

    memcpy(dev->cursor_dma.cpu + cmd_off, cmd, sizeof(*cmd));
    memset(dev->cursor_dma.cpu + resp_off, 0, sizeof(VirtioGpuCtrlHeader));
    sync_dma_chunk(&dev->cursor_dma, cmd_off, sizeof(*cmd));

    VringDescriptor* desc = (VringDescriptor*)(
        dev->cursor_dma.cpu + VGPU_CURSOR_DESC_OFFSET);
    VringCursorAvailable* avail = (VringCursorAvailable*)(
        dev->cursor_dma.cpu + VGPU_CURSOR_AVAIL_OFFSET);

    desc[head] = (VringDescriptor){
        .address = dev->cursor_dma.device_address + cmd_off,
        .length = sizeof(*cmd),
        .flags = VRING_DESC_F_NEXT,
        .next = (uint16_t)(head + 1U),
    };
    desc[head + 1U] = (VringDescriptor){
        .address = dev->cursor_dma.device_address + resp_off,
        .length = sizeof(VirtioGpuCtrlHeader),
        .flags = VRING_DESC_F_WRITE,
        .next = 0,
    };
    dev->cursor_slot_busy[slot] = 1U;
    dev->cursor_inflight++;

    avail->ring[dev->cursor_available % VGPU_CURSOR_QUEUE_SIZE] = head;
    neva_memory_barrier();
    dev->cursor_available++;
    avail->index = dev->cursor_available;
    sync_dma_chunk(&dev->cursor_dma, VGPU_CURSOR_DESC_OFFSET,
                   VGPU_CURSOR_AVAIL_OFFSET + sizeof(VringCursorAvailable));
    neva_memory_barrier();
    transport_notify_queue(dev, 1U);
    return 0;
}

static uint32_t pci_cfg_read32(const volatile uint8_t* cfg, uint32_t off) {
    return *(const volatile uint32_t*)(cfg + off);
}

static int open_and_map_mmio(VirtioGpuDevice* dev, uint32_t index,
                             uint32_t open_rights, uint32_t map_flags,
                             size_t map_bytes, uint32_t* out_handle,
                             NevaMmioInfoV1* out_info, int64_t* out_mapped) {
    NevaDeviceResourceOpenV1 res_open = {
        .magic = NEVA_DEVICE_RESOURCE_OPEN_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(res_open),
        .resource_index = index,
        .expected_reset_generation = dev->reset_generation,
        .requested_rights = open_rights,
    };
    int64_t h = (int64_t)sys_rpc(
        dev->device_handle, DEVICE_RPC_OPEN_MMIO,
        (uint64_t)(uintptr_t)&res_open, sizeof(res_open));
    if (h <= 0 || h > UINT32_MAX) return -1;

    NevaMmioInfoV1 info = {0};
    if ((NevaStatus)(int64_t)sys_rpc(
            (uint32_t)h, MMIO_RPC_QUERY,
            (uint64_t)(uintptr_t)&info, sizeof(info)) != NEVA_STATUS_OK
        || info.magic != NEVA_MMIO_INFO_MAGIC || info.byte_length == 0U) {
        (void)sys_handle_close((uint32_t)h);
        return -1;
    }

    size_t req_len = map_bytes ? map_bytes : (size_t)info.byte_length;
    if (req_len > info.byte_length) req_len = (size_t)info.byte_length;
    NevaMmioMapV1 map = {
        .magic = NEVA_MMIO_MAP_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(map),
        .length = req_len,
        .flags = map_flags,
    };
    int64_t mapped = (int64_t)sys_rpc(
        (uint32_t)h, MMIO_RPC_MAP, (uint64_t)(uintptr_t)&map, sizeof(map));
    if (mapped <= 0) {
        (void)sys_handle_close((uint32_t)h);
        return -1;
    }
    if (out_handle) *out_handle = (uint32_t)h;
    if (out_info) *out_info = info;
    if (out_mapped) *out_mapped = mapped;
    return 0;
}

static int setup_pci_mmio_views(VirtioGpuDevice* dev, uint32_t mmio_count) {
    NevaMmioInfoV1 bar0_info = {0};
    int64_t bar0_mapped = 0;
    uint32_t bar0_h = NEVA_INVALID_HANDLE;
    uint32_t rw_rights = HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE
        | HANDLE_RIGHT_RPC | HANDLE_RIGHT_INSPECT;
    if (open_and_map_mmio(dev, 0U, rw_rights, NEVA_MMIO_FLAGS_MASK, 0U,
                          &bar0_h, &bar0_info, &bar0_mapped) < 0) {
        return fail_stage("pci-bar0-map");
    }
    dev->pci_bar0 = (volatile uint8_t*)(uintptr_t)bar0_mapped;
    dev->pci_bar0_bytes = (size_t)bar0_info.byte_length;

    if (mmio_count < 2U) return fail_stage("pci-cfg-missing");
    NevaMmioInfoV1 cfg_info = {0};
    int64_t cfg_mapped = 0;
    // MMIO_RPC_MAP requires HANDLE_RIGHT_WRITE on the handle; region flags
    // (NEVA_MMIO_FLAG_READ | NEVA_MMIO_FLAG_DIRECT) keep PCI config read-only.
    if (open_and_map_mmio(dev, 1U, rw_rights, NEVA_MMIO_FLAG_READ, 4096U,
                          &dev->pci_cfg_handle, &cfg_info, &cfg_mapped) < 0) {
        return fail_stage("pci-cfg-map");
    }
    dev->pci_cfg = (const volatile uint8_t*)(uintptr_t)cfg_mapped;

    uint16_t pci_status = *(const volatile uint16_t*)(dev->pci_cfg + 0x06U);
    if ((pci_status & 0x0010U) == 0U) return fail_stage("pci-no-caps");

    uint8_t common_bar = 0xFFU;
    uint8_t ptr = (uint8_t)(*(dev->pci_cfg + 0x34U) & 0xFCU);
    for (uint32_t step = 0; step < 48U && ptr >= 0x40U && ptr <= 0xECU; step++) {
        uint8_t cap_id = *(dev->pci_cfg + ptr);
        uint8_t next = (uint8_t)(*(dev->pci_cfg + ptr + 1U) & 0xFCU);
        uint8_t cap_len = *(dev->pci_cfg + ptr + 2U);
        if (cap_id == 0x09U && cap_len >= 16U) {
            uint8_t cfg_type = *(dev->pci_cfg + ptr + 3U);
            uint8_t cap_bar = *(dev->pci_cfg + ptr + 4U);
            uint32_t cap_off = pci_cfg_read32(dev->pci_cfg, ptr + 8U);
            if (cfg_type == VIRTIO_PCI_CAP_COMMON_CFG
                && common_bar == 0xFFU
                && cap_off <= dev->pci_bar0_bytes
                && sizeof(VirtioPciCommonCfg) <= dev->pci_bar0_bytes - cap_off) {
                common_bar = cap_bar;
                dev->pci_common =
                    (volatile VirtioPciCommonCfg*)(dev->pci_bar0 + cap_off);
            }
        }
        if (next == ptr) break;
        ptr = next;
    }
    if (common_bar == 0xFFU || !dev->pci_common) return fail_stage("pci-common");

    ptr = (uint8_t)(*(dev->pci_cfg + 0x34U) & 0xFCU);
    for (uint32_t step = 0; step < 48U && ptr >= 0x40U && ptr <= 0xECU; step++) {
        uint8_t cap_id = *(dev->pci_cfg + ptr);
        uint8_t next = (uint8_t)(*(dev->pci_cfg + ptr + 1U) & 0xFCU);
        uint8_t cap_len = *(dev->pci_cfg + ptr + 2U);
        if (cap_id == 0x09U && cap_len >= 16U) {
            uint8_t cfg_type = *(dev->pci_cfg + ptr + 3U);
            uint8_t cap_bar = *(dev->pci_cfg + ptr + 4U);
            uint32_t cap_off = pci_cfg_read32(dev->pci_cfg, ptr + 8U);
            if (cap_bar == common_bar && cap_off < dev->pci_bar0_bytes) {
                if (cfg_type == VIRTIO_PCI_CAP_NOTIFY_CFG && cap_len >= 20U) {
                    dev->pci_notify_base = dev->pci_bar0 + cap_off;
                    dev->pci_notify_bytes =
                        (uint32_t)(dev->pci_bar0_bytes - cap_off);
                    dev->pci_notify_off_mult =
                        pci_cfg_read32(dev->pci_cfg, ptr + 16U);
                } else if (cfg_type == VIRTIO_PCI_CAP_ISR_CFG
                           && cap_off + 1U <= dev->pci_bar0_bytes) {
                    dev->pci_isr = (const volatile uint8_t*)(dev->pci_bar0 + cap_off);
                } else if (cfg_type == VIRTIO_PCI_CAP_DEVICE_CFG
                           && cap_off + 16U <= dev->pci_bar0_bytes) {
                    dev->pci_device_cfg = dev->pci_bar0 + cap_off;
                }
            }
        }
        if (next == ptr) break;
        ptr = next;
    }
    if (!dev->pci_notify_base || !dev->pci_isr || !dev->pci_device_cfg) {
        return fail_stage("pci-caps");
    }

    if (mmio_count >= 3U) {
        NevaMmioInfoV1 hm_info = {0};
        int64_t hm_mapped = 0;
        size_t probe_len = 65536U;
        if (open_and_map_mmio(dev, 2U, rw_rights, NEVA_MMIO_FLAGS_MASK,
                              probe_len, &dev->hostmem_handle, &hm_info,
                              &hm_mapped) < 0) {
            return fail_stage("pci-hostmem-map");
        }
        const volatile uint32_t* probe =
            (const volatile uint32_t*)(uintptr_t)hm_mapped;
        (void)*probe;
        NevaResourceGenerationV1 unmap = {
            .magic = NEVA_RESOURCE_GENERATION_MAGIC,
            .version = NEVA_DEVICE_ABI_VERSION,
            .size = sizeof(unmap),
            .expected_generation = hm_info.mapping_generation,
        };
        if ((NevaStatus)(int64_t)sys_rpc(
                dev->hostmem_handle, MMIO_RPC_UNMAP,
                (uint64_t)(uintptr_t)&unmap, sizeof(unmap)) != NEVA_STATUS_OK) {
            return fail_stage("pci-hostmem-unmap");
        }
        dev->hostmem_bytes = hm_info.byte_length;
        uint64_t pages = hm_info.byte_length / VGPU_3D_PAGE_BYTES;
        if (pages > VGPU_HOSTMEM_MAX_PAGES) pages = VGPU_HOSTMEM_MAX_PAGES;
        dev->hostmem_total_pages = (uint32_t)pages;
        dev->hostmem_ready = 1U;
    }
    return 0;
}

static int open_device_resources(VirtioGpuDevice* dev) {
    dev->device_handle = startup_handle("device", NEVA_OBJECT_TYPE_DEVICE);
    if (!dev->device_handle) return fail_stage("device-handle");
    dev->system_handle = startup_handle("system", NEVA_OBJECT_SYSTEM);
    if (dev->system_handle) {
        dev->counter_freq = sys_rpc(
            dev->system_handle, SYSTEM_RPC_COUNTER_FREQUENCY, 0, 0);
        dev->counter_epoch = sys_rpc(
            dev->system_handle, SYSTEM_RPC_COUNTER_EPOCH, 0, 0);
    }

    NevaDeviceInfoV1 device_info;
    if ((NevaStatus)(int64_t)sys_rpc(
            dev->device_handle, DEVICE_RPC_QUERY,
            (uint64_t)(uintptr_t)&device_info, sizeof(device_info))
            != NEVA_STATUS_OK
        || device_info.device_class != NEVA_DEVICE_DISPLAY
        || device_info.irq_count != 1 || device_info.mmio_count == 0U) {
        return fail_stage("device-query");
    }
    dev->reset_generation = device_info.reset_generation;
    dev->is_pci = (device_info.hardware_id == NEVA_HW_ID_VIRTIO_GPU_PCI) ? 1U : 0U;

    NevaDeviceResourceOpenV1 resource = {
        .magic = NEVA_DEVICE_RESOURCE_OPEN_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(resource),
        .expected_reset_generation = device_info.reset_generation,
        .requested_rights = HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE
            | HANDLE_RIGHT_RPC | HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_ADMIN,
    };
    int64_t irq = (int64_t)sys_rpc(
        dev->device_handle, DEVICE_RPC_OPEN_IRQ,
        (uint64_t)(uintptr_t)&resource, sizeof(resource));
    if (irq <= 0 || irq > UINT32_MAX) return fail_stage("irq-open");
    dev->irq_handle = (uint32_t)irq;

    NevaIrqInfoV1 irq_info;
    if ((NevaStatus)(int64_t)sys_rpc(
            dev->irq_handle, IRQ_RPC_QUERY,
            (uint64_t)(uintptr_t)&irq_info, sizeof(irq_info))
            != NEVA_STATUS_OK) {
        return fail_stage("irq-query");
    }
    int64_t event = sys_event_create(0, 1);
    if (event <= 0 || event > UINT32_MAX) return fail_stage("irq-event");
    dev->irq_event = (uint32_t)event;

    int64_t vring_ev = sys_event_create(0, 1);
    int64_t disp_ev = sys_event_create(0, 1);
    if (vring_ev <= 0 || vring_ev > UINT32_MAX
        || disp_ev <= 0 || disp_ev > UINT32_MAX) {
        return fail_stage("gpu-events");
    }
    dev->vring_event = (uint32_t)vring_ev;
    dev->display_event = (uint32_t)disp_ev;

    NevaIrqBindV1 bind = {
        .magic = NEVA_IRQ_BIND_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(bind),
        .event_handle = dev->irq_event,
        .expected_generation = irq_info.generation,
        .flags = NEVA_IRQ_FLAG_MASK_ON_DELIVERY,
    };
    int64_t generation = (int64_t)sys_rpc(
        dev->irq_handle, IRQ_RPC_BIND_EVENT,
        (uint64_t)(uintptr_t)&bind, sizeof(bind));
    if (generation <= 0 || generation > UINT32_MAX) {
        return fail_stage("irq-bind");
    }
    dev->irq_generation = (uint32_t)generation;

    if (dev->is_pci) {
        if (setup_pci_mmio_views(dev, device_info.mmio_count) < 0) {
            return -1;
        }
    } else {
        resource.requested_rights = HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE
            | HANDLE_RIGHT_RPC | HANDLE_RIGHT_INSPECT;
        int64_t mmio = (int64_t)sys_rpc(
            dev->device_handle, DEVICE_RPC_OPEN_MMIO,
            (uint64_t)(uintptr_t)&resource, sizeof(resource));
        NevaMmioMapV1 map = {
            .magic = NEVA_MMIO_MAP_MAGIC,
            .version = NEVA_DEVICE_ABI_VERSION,
            .size = sizeof(map),
            .length = 0x200,
            .flags = NEVA_MMIO_FLAGS_MASK,
        };
        int64_t mapped = mmio > 0 ? (int64_t)sys_rpc(
            (uint32_t)mmio, MMIO_RPC_MAP,
            (uint64_t)(uintptr_t)&map, sizeof(map)) : -1;
        if (mapped <= 0) return fail_stage("mmio-map");
        dev->registers = (volatile uint32_t*)(uintptr_t)mapped;
    }

    NevaDmaDomainCreateV1 create = {
        .magic = NEVA_DMA_DOMAIN_CREATE_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(create),
        .mode_ceiling = NEVA_DMA_BOUNCE,
        .maximum_buffers = VGPU_DMA_DOMAIN_MAX_BUFFERS,
        .maximum_bytes = VGPU_DMA_DOMAIN_MAX_BYTES,
    };
    int64_t domain = (int64_t)sys_rpc(
        dev->device_handle, DEVICE_RPC_OPEN_DMA_DOMAIN,
        (uint64_t)(uintptr_t)&create, sizeof(create));
    if (domain <= 0 || domain > UINT32_MAX) return fail_stage("dma-domain");
    dev->dma_domain = (uint32_t)domain;

    if (vgpu_alloc_dma_chunk(dev, VGPU_CTRL_DMA_BYTES, &dev->ctrl_dma) < 0) {
        return fail_stage("ctrl-dma");
    }
    if (vgpu_alloc_dma_chunk(dev, VGPU_CURSOR_DMA_BYTES, &dev->cursor_dma) < 0) {
        return fail_stage("cursor-dma");
    }
    return 0;
}

static int setup_queue(VirtioGpuDevice* dev, uint32_t queue_index,
                       uint32_t queue_size, const GpuDmaChunk* dma,
                       uint32_t desc_offset, uint32_t avail_offset,
                       uint32_t used_offset) {
    uint64_t desc = dma->device_address + desc_offset;
    uint64_t avail = dma->device_address + avail_offset;
    uint64_t used = dma->device_address + used_offset;
    if (dev->is_pci) {
        dev->pci_common->queue_select = (uint16_t)queue_index;
        neva_memory_barrier();
        if (dev->pci_common->queue_size < queue_size) return -1;
        dev->pci_common->queue_size = (uint16_t)queue_size;
        dev->pci_common->queue_msix_vector = 0xFFFFU;
        dev->pci_common->queue_desc_lo = (uint32_t)desc;
        dev->pci_common->queue_desc_hi = (uint32_t)(desc >> 32);
        dev->pci_common->queue_avail_lo = (uint32_t)avail;
        dev->pci_common->queue_avail_hi = (uint32_t)(avail >> 32);
        dev->pci_common->queue_used_lo = (uint32_t)used;
        dev->pci_common->queue_used_hi = (uint32_t)(used >> 32);
        uint16_t noff = dev->pci_common->queue_notify_off;
        if (queue_index >= 2U
            || (uint32_t)noff * dev->pci_notify_off_mult + sizeof(uint16_t)
                > dev->pci_notify_bytes) {
            return -1;
        }
        dev->pci_queue_notify_off[queue_index] = noff;
        neva_memory_barrier();
        dev->pci_common->queue_enable = 1U;
        neva_memory_barrier();
        return 0;
    }

    reg_write(dev, VIRTIO_MMIO_QUEUE_SEL, queue_index);
    if (reg_read(dev, VIRTIO_MMIO_QUEUE_NUM_MAX) < queue_size) return -1;
    reg_write(dev, VIRTIO_MMIO_QUEUE_NUM, queue_size);
    if (dev->version == 1U) {
        reg_write(dev, VIRTIO_MMIO_GUEST_PAGE_SIZE, 4096U);
        reg_write(dev, VIRTIO_MMIO_QUEUE_ALIGN, 4096U);
        reg_write(dev, VIRTIO_MMIO_QUEUE_PFN,
                  (uint32_t)(dma->device_address >> 12));
    } else {
        reg_write(dev, VIRTIO_MMIO_QUEUE_DESC_LOW, (uint32_t)desc);
        reg_write(dev, VIRTIO_MMIO_QUEUE_DESC_HIGH, (uint32_t)(desc >> 32));
        reg_write(dev, VIRTIO_MMIO_QUEUE_AVAIL_LOW, (uint32_t)avail);
        reg_write(dev, VIRTIO_MMIO_QUEUE_AVAIL_HIGH, (uint32_t)(avail >> 32));
        reg_write(dev, VIRTIO_MMIO_QUEUE_USED_LOW, (uint32_t)used);
        reg_write(dev, VIRTIO_MMIO_QUEUE_USED_HIGH, (uint32_t)(used >> 32));
        reg_write(dev, VIRTIO_MMIO_QUEUE_READY, 1U);
    }
    return 0;
}

static void copy_fb_span(GpuScanoutBuffer* buf, uint64_t fb_off, uint32_t rem,
                         uint32_t dirty_min[VGPU_MAX_FB_CHUNKS],
                         uint32_t dirty_max[VGPU_MAX_FB_CHUNKS]) {
    const uint8_t* src = buf->cpu + fb_off;
    while (rem > 0) {
        uint32_t chunk_idx = (uint32_t)(fb_off / NEVA_DMA_BUFFER_MAX_BYTES);
        uint32_t chunk_off = (uint32_t)(fb_off % NEVA_DMA_BUFFER_MAX_BYTES);
        if (chunk_idx >= buf->chunk_count) break;
        uint32_t avail = buf->chunks[chunk_idx].byte_length - chunk_off;
        uint32_t take = rem < avail ? rem : avail;
        memcpy(buf->chunks[chunk_idx].cpu + chunk_off, src, take);
        if (chunk_off < dirty_min[chunk_idx]) {
            dirty_min[chunk_idx] = chunk_off;
        }
        if (chunk_off + take > dirty_max[chunk_idx]) {
            dirty_max[chunk_idx] = chunk_off + take;
        }
        src += take;
        fb_off += take;
        rem -= take;
    }
}

static int set_active_scanout(VirtioGpuDevice* dev, uint32_t resource_id,
                              uint32_t width, uint32_t height) {
    VirtioGpuSetScanout scanout = {
        .header = { .type = VIRTIO_GPU_CMD_SET_SCANOUT },
        .rect = { .x = 0, .y = 0, .width = width, .height = height },
        .scanout_id = 0,
        .resource_id = resource_id,
    };
    VirtioGpuCtrlHeader resp = {0};
    if (send_ctrl_cmd(dev, &scanout, sizeof(scanout),
                      &resp, sizeof(resp)) < 0
        || resp.type != VIRTIO_GPU_RESP_OK_NODATA) {
        return -1;
    }
    return 0;
}

static int present_scanout_slot(VirtioGpuDevice* dev, uint32_t slot,
                                uint32_t x, uint32_t y,
                                uint32_t w, uint32_t h,
                                int switch_scanout) {
    if (slot >= VGPU_SCANOUT_SLOTS || !dev->fb[slot].allocated) return -1;
    GpuScanoutBuffer* buf = &dev->fb[slot];
    int need_scanout = switch_scanout && dev->active_scanout_slot != slot;

    if (x >= dev->width || y >= dev->height || w == 0 || h == 0) {
        if (!need_scanout) return 0;
        VirtioGpuSetScanout scanout = {
            .header = { .type = VIRTIO_GPU_CMD_SET_SCANOUT },
            .rect = { .x = 0, .y = 0, .width = dev->width, .height = dev->height },
            .scanout_id = 0,
            .resource_id = buf->resource_id,
        };
        VirtioGpuResourceFlush flush = {
            .header = { .type = VIRTIO_GPU_CMD_RESOURCE_FLUSH },
            .rect = { .x = 0, .y = 0, .width = dev->width, .height = dev->height },
            .resource_id = buf->resource_id,
        };
        VirtioGpuCtrlHeader resp0 = {0};
        VirtioGpuCtrlHeader resp1 = {0};
        GpuCtrlBatchItem batch[2] = {
            { &scanout, sizeof(scanout), &resp0, sizeof(resp0) },
            { &flush, sizeof(flush), &resp1, sizeof(resp1) },
        };
        if (vgpu_send_ctrl_cmd_batch(dev, batch, 2U) < 0
            || resp0.type != VIRTIO_GPU_RESP_OK_NODATA
            || resp1.type != VIRTIO_GPU_RESP_OK_NODATA) {
            return -1;
        }
        dev->active_scanout_slot = slot;
        dev->flush_count++;
        return 0;
    }
    if (w > dev->width - x) w = dev->width - x;
    if (h > dev->height - y) h = dev->height - y;

    if (buf->zero_copy) {
        // Direct DMA-backed scanout (zero staging copy).
        uint32_t start_off = (uint32_t)((uint64_t)y * dev->stride + (uint64_t)x * 4U);
        uint32_t end_off = (uint32_t)((uint64_t)(y + h - 1U) * dev->stride
                                      + (uint64_t)(x + w) * 4U);
        if (end_off > start_off) {
            sync_dma_chunk(&buf->chunks[0], start_off, end_off - start_off);
        }
    } else if (buf->chunk_count == 1U) {
        uint8_t* dst_base = buf->chunks[0].cpu;
        const uint8_t* src_base = buf->cpu;
        uint32_t start_off = (uint32_t)((uint64_t)y * dev->stride + (uint64_t)x * 4U);
        uint32_t end_off = start_off;
        if (x == 0 && w == dev->width) {
            uint32_t span = h * dev->stride;
            memcpy(dst_base + start_off, src_base + start_off, span);
            end_off = start_off + span;
        } else {
            uint32_t row_bytes = w * 4U;
            uint8_t* d = dst_base + start_off;
            const uint8_t* s = src_base + start_off;
            for (uint32_t row = 0; row < h; row++) {
                memcpy(d, s, row_bytes);
                d += dev->stride;
                s += dev->stride;
            }
            end_off = (uint32_t)((uint64_t)(y + h - 1U) * dev->stride
                                 + (uint64_t)(x + w) * 4U);
        }
        if (end_off > start_off) {
            sync_dma_chunk(&buf->chunks[0], start_off, end_off - start_off);
        }
    } else {
        uint32_t dirty_min[VGPU_MAX_FB_CHUNKS];
        uint32_t dirty_max[VGPU_MAX_FB_CHUNKS];
        for (uint32_t i = 0; i < buf->chunk_count; i++) {
            dirty_min[i] = UINT32_MAX;
            dirty_max[i] = 0U;
        }
        if (x == 0 && w == dev->width) {
            uint64_t fb_off = (uint64_t)y * dev->stride;
            copy_fb_span(buf, fb_off, h * dev->stride, dirty_min, dirty_max);
        } else {
            uint32_t row_bytes = w * 4U;
            for (uint32_t row = 0; row < h; row++) {
                uint64_t fb_off = (uint64_t)(y + row) * dev->stride
                    + (uint64_t)x * 4U;
                copy_fb_span(buf, fb_off, row_bytes, dirty_min, dirty_max);
            }
        }
        for (uint32_t i = 0; i < buf->chunk_count; i++) {
            if (dirty_max[i] > dirty_min[i]) {
                sync_dma_chunk(&buf->chunks[i], dirty_min[i],
                               dirty_max[i] - dirty_min[i]);
            }
        }
    }

    VirtioGpuTransferToHost2D xfer = {
        .header = { .type = VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D },
        .rect = { .x = x, .y = y, .width = w, .height = h },
        .offset = (uint64_t)y * dev->stride + (uint64_t)x * 4U,
        .resource_id = buf->resource_id,
    };
    VirtioGpuResourceFlush flush = {
        .header = { .type = VIRTIO_GPU_CMD_RESOURCE_FLUSH },
        .rect = { .x = x, .y = y, .width = w, .height = h },
        .resource_id = buf->resource_id,
    };

    if (need_scanout) {
        VirtioGpuSetScanout scanout = {
            .header = { .type = VIRTIO_GPU_CMD_SET_SCANOUT },
            .rect = { .x = 0, .y = 0, .width = dev->width, .height = dev->height },
            .scanout_id = 0,
            .resource_id = buf->resource_id,
        };
        VirtioGpuCtrlHeader resp0 = {0};
        VirtioGpuCtrlHeader resp1 = {0};
        VirtioGpuCtrlHeader resp2 = {0};
        GpuCtrlBatchItem batch[3] = {
            { &xfer, sizeof(xfer), &resp0, sizeof(resp0) },
            { &scanout, sizeof(scanout), &resp1, sizeof(resp1) },
            { &flush, sizeof(flush), &resp2, sizeof(resp2) },
        };
        if (vgpu_send_ctrl_cmd_batch(dev, batch, 3U) < 0
            || resp0.type != VIRTIO_GPU_RESP_OK_NODATA
            || resp1.type != VIRTIO_GPU_RESP_OK_NODATA
            || resp2.type != VIRTIO_GPU_RESP_OK_NODATA) {
            return -1;
        }
        dev->active_scanout_slot = slot;
    } else {
        VirtioGpuCtrlHeader resp0 = {0};
        VirtioGpuCtrlHeader resp1 = {0};
        GpuCtrlBatchItem batch[2] = {
            { &xfer, sizeof(xfer), &resp0, sizeof(resp0) },
            { &flush, sizeof(flush), &resp1, sizeof(resp1) },
        };
        if (vgpu_send_ctrl_cmd_batch(dev, batch, 2U) < 0
            || resp0.type != VIRTIO_GPU_RESP_OK_NODATA
            || resp1.type != VIRTIO_GPU_RESP_OK_NODATA) {
            return -1;
        }
    }
    dev->flush_count++;
    return 0;
}

static void release_scanout_slot(VirtioGpuDevice* dev, uint32_t slot) {
    GpuScanoutBuffer* buf = &dev->fb[slot];
    if (buf->resource_id != 0U) {
        VirtioGpuCtrlHeader resp0 = {0};
        VirtioGpuCtrlHeader resp1 = {0};
        VirtioGpuResourceDetachBacking detach = {
            .header = { .type = VIRTIO_GPU_CMD_RESOURCE_DETACH_BACKING },
            .resource_id = buf->resource_id,
        };
        VirtioGpuResourceUnref unref = {
            .header = { .type = VIRTIO_GPU_CMD_RESOURCE_UNREF },
            .resource_id = buf->resource_id,
        };
        GpuCtrlBatchItem batch[2] = {
            { &detach, sizeof(detach), &resp0, sizeof(resp0) },
            { &unref, sizeof(unref), &resp1, sizeof(resp1) },
        };
        (void)vgpu_send_ctrl_cmd_batch(dev, batch, 2U);
    }
    if (buf->vmo != NEVA_INVALID_HANDLE && buf->cpu && dev->fb_bytes > 0U) {
        (void)sys_munmap(buf->cpu, dev->fb_bytes);
    }
    if (buf->vmo != NEVA_INVALID_HANDLE) {
        (void)sys_handle_close(buf->vmo);
    }
    for (uint32_t i = 0; i < buf->chunk_count; i++) {
        free_dma_chunk(&buf->chunks[i]);
    }
    memset(buf, 0, sizeof(*buf));
}

static void teardown_scanout_slots(VirtioGpuDevice* dev) {
    int any_allocated = 0;
    for (uint32_t s = 0; s < VGPU_SCANOUT_SLOTS; s++) {
        if (dev->fb[s].allocated) {
            any_allocated = 1;
            break;
        }
    }
    if (any_allocated) {
        (void)set_active_scanout(dev, 0U, 0U, 0U);
    }
    for (uint32_t s = 0; s < VGPU_SCANOUT_SLOTS; s++) {
        if (dev->fb[s].allocated || dev->fb[s].vmo || dev->fb[s].chunk_count) {
            release_scanout_slot(dev, s);
        }
    }
    dev->active_scanout_slot = VGPU_SCANOUT_SLOTS;
}

static void fill_bg_pixels(uint8_t* dst, uint64_t pixel_count) {
    const uint32_t bg32 = 0xFF10141AU;
    uint32_t bg8[8] = { bg32, bg32, bg32, bg32, bg32, bg32, bg32, bg32 };
    uint64_t i = 0;
    for (; i + 8ULL <= pixel_count; i += 8ULL) {
        memcpy(dst + i * 4ULL, bg8, sizeof(bg8));
    }
    for (; i < pixel_count; i++) {
        memcpy(dst + i * 4ULL, &bg32, sizeof(bg32));
    }
}

static int ensure_scanout_vmo(VirtioGpuDevice* dev, uint32_t slot) {
    GpuScanoutBuffer* buf = &dev->fb[slot];
    if (buf->vmo != NEVA_INVALID_HANDLE) return 0;

    int64_t vmo = sys_vmo_create_anonymous(
        dev->fb_bytes, VM_PROT_READ | VM_PROT_WRITE, 0);
    if (vmo <= 0 || vmo > UINT32_MAX) return -1;
    void* mapped = sys_mmap(0, dev->fb_bytes, VM_PROT_READ | VM_PROT_WRITE,
                            VM_MAP_SHARED | VM_MAP_DONTFORK, (uint32_t)vmo, 0);
    if (!mapped || mapped == NEVA_MAP_FAILED) {
        (void)sys_handle_close((uint32_t)vmo);
        return -1;
    }
    if (buf->zero_copy && buf->chunk_count == 1U && buf->chunks[0].cpu) {
        memcpy(mapped, buf->chunks[0].cpu, buf->chunks[0].byte_length);
    } else {
        fill_bg_pixels((uint8_t*)mapped, (uint64_t)dev->width * dev->height);
    }
    buf->vmo = (uint32_t)vmo;
    buf->cpu = (uint8_t*)mapped;
    buf->zero_copy = 0U;
    if (slot == 0U && dev->fbcon
        && __atomic_load_n(&dev->fbcon_active, __ATOMIC_ACQUIRE) != 0U) {
        dev->fbcon->pixels = (uint32_t*)buf->cpu;
    }
    return 0;
}

static int alloc_scanout_slot(VirtioGpuDevice* dev, uint32_t slot,
                              int need_client_vmo) {
    if (slot >= VGPU_SCANOUT_SLOTS) return -1;
    GpuScanoutBuffer* buf = &dev->fb[slot];
    if (buf->allocated) {
        return need_client_vmo ? ensure_scanout_vmo(dev, slot) : 0;
    }

    memset(buf, 0, sizeof(*buf));
    buf->resource_id = (slot == 0U)
        ? VIRTIO_GPU_SCANOUT0_RESOURCE_ID
        : VIRTIO_GPU_SCANOUT1_RESOURCE_ID;

    uint64_t remaining = dev->fb_bytes;
    while (remaining > 0U) {
        if (buf->chunk_count >= VGPU_MAX_FB_CHUNKS) {
            release_scanout_slot(dev, slot);
            return -1;
        }
        uint32_t chunk_len = remaining > NEVA_DMA_BUFFER_MAX_BYTES
            ? NEVA_DMA_BUFFER_MAX_BYTES : (uint32_t)remaining;
        if (vgpu_alloc_dma_chunk(dev, chunk_len, &buf->chunks[buf->chunk_count]) < 0) {
            release_scanout_slot(dev, slot);
            return -1;
        }
        buf->chunk_count++;
        remaining -= chunk_len;
    }

    uint64_t px_count = (uint64_t)dev->width * dev->height;
    if (!need_client_vmo && buf->chunk_count == 1U) {
        // Boot / fbcon zero-copy mode: render directly into the DMA backing buffer
        // without allocating a duplicate anonymous framebuffer VMO.
        buf->zero_copy = 1U;
        buf->cpu = buf->chunks[0].cpu;
        fill_bg_pixels(buf->cpu, px_count);
    } else if (ensure_scanout_vmo(dev, slot) < 0) {
        release_scanout_slot(dev, slot);
        return -1;
    }

    VirtioGpuResourceCreate2D create2d = {
        .header = { .type = VIRTIO_GPU_CMD_RESOURCE_CREATE_2D },
        .resource_id = buf->resource_id,
        .format = VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM,
        .width = dev->width,
        .height = dev->height,
    };
    struct {
        VirtioGpuResourceAttachBacking hdr;
        VirtioGpuMemEntry entries[VGPU_MAX_FB_CHUNKS];
    } attach = {
        .hdr = {
            .header = { .type = VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING },
            .resource_id = buf->resource_id,
            .nr_entries = buf->chunk_count,
        },
    };
    for (uint32_t i = 0; i < buf->chunk_count; i++) {
        attach.entries[i] = (VirtioGpuMemEntry){
            .addr = buf->chunks[i].device_address,
            .length = buf->chunks[i].byte_length,
        };
    }
    uint32_t attach_len = (uint32_t)(
        sizeof(attach.hdr) + buf->chunk_count * sizeof(VirtioGpuMemEntry));
    VirtioGpuCtrlHeader resp0 = {0};
    VirtioGpuCtrlHeader resp1 = {0};
    GpuCtrlBatchItem batch[2] = {
        { &create2d, sizeof(create2d), &resp0, sizeof(resp0) },
        { &attach, attach_len, &resp1, sizeof(resp1) },
    };
    if (vgpu_send_ctrl_cmd_batch(dev, batch, 2U) < 0
        || resp0.type != VIRTIO_GPU_RESP_OK_NODATA
        || resp1.type != VIRTIO_GPU_RESP_OK_NODATA) {
        if (resp0.type != VIRTIO_GPU_RESP_OK_NODATA) {
            buf->resource_id = 0U;
        }
        release_scanout_slot(dev, slot);
        return -1;
    }

    buf->allocated = 1U;
    return 0;
}

static uint32_t clamp_dim(uint32_t val, uint32_t min_v, uint32_t max_v) {
    if (val < min_v) return min_v;
    if (val > max_v) return max_v;
    return val;
}

static int query_preferred_mode(VirtioGpuDevice* dev,
                                uint32_t* out_w, uint32_t* out_h) {
    VirtioGpuCtrlHeader info_cmd = {
        .type = VIRTIO_GPU_CMD_GET_DISPLAY_INFO,
    };
    VirtioGpuRespDisplayInfo info_resp = {0};
    if (send_ctrl_cmd(dev, &info_cmd, sizeof(info_cmd),
                      &info_resp, sizeof(info_resp)) < 0
        || info_resp.header.type != VIRTIO_GPU_RESP_OK_DISPLAY_INFO) {
        return -1;
    }

    uint32_t w = info_resp.pmodes[0].enabled ? info_resp.pmodes[0].r.width : 0U;
    uint32_t h = info_resp.pmodes[0].enabled ? info_resp.pmodes[0].r.height : 0U;
    if (w == 0U || h == 0U) {
        w = VGPU_DEFAULT_WIDTH;
        h = VGPU_DEFAULT_HEIGHT;
    }
    *out_w = clamp_dim(w, VGPU_MIN_WIDTH, VGPU_MAX_WIDTH);
    *out_h = clamp_dim(h, VGPU_MIN_HEIGHT, VGPU_MAX_HEIGHT);
    return 0;
}

static int configure_scanout_mode(VirtioGpuDevice* dev,
                                  uint32_t req_w, uint32_t req_h) {
    uint32_t w = 0U;
    uint32_t h = 0U;
    if (req_w == 0U || req_h == 0U) {
        if (query_preferred_mode(dev, &w, &h) < 0) return -1;
    } else {
        w = clamp_dim(req_w, VGPU_MIN_WIDTH, VGPU_MAX_WIDTH);
        h = clamp_dim(req_h, VGPU_MIN_HEIGHT, VGPU_MAX_HEIGHT);
    }

    teardown_scanout_slots(dev);

    dev->width = w;
    dev->height = h;
    dev->stride = w * 4U;
    uint64_t raw_bytes = (uint64_t)dev->stride * dev->height;
    dev->fb_bytes = (raw_bytes + 4095ULL) & ~4095ULL;
    dev->generation++;
    if (dev->generation == 0U) dev->generation = 1U;
    __atomic_store_n(&dev->config_changed, 0U, __ATOMIC_RELEASE);

    if (alloc_scanout_slot(dev, 0U, 0) < 0) {
        return -1;
    }
    dev->active_scanout_slot = VGPU_SCANOUT_SLOTS;
    if (present_scanout_slot(dev, 0U, 0U, 0U, dev->width, dev->height, 1) < 0) {
        return -1;
    }
    return 0;
}

static int ensure_cursor_vmo(VirtioGpuDevice* dev) {
    if (dev->cursor_vmo != NEVA_INVALID_HANDLE && dev->cursor_cpu) return 0;
    int64_t vmo = sys_vmo_create_anonymous(
        VGPU_CURSOR_BYTES, VM_PROT_READ | VM_PROT_WRITE, 0);
    if (vmo <= 0 || vmo > UINT32_MAX) return -1;
    void* mapped = sys_mmap(0, VGPU_CURSOR_BYTES, VM_PROT_READ | VM_PROT_WRITE,
                            VM_MAP_SHARED | VM_MAP_DONTFORK,
                            (uint32_t)vmo, 0);
    if (!mapped || mapped == NEVA_MAP_FAILED) {
        (void)sys_handle_close((uint32_t)vmo);
        return -1;
    }
    dev->cursor_vmo = (uint32_t)vmo;
    dev->cursor_cpu = (uint8_t*)mapped;
    return 0;
}

static void setup_cursor_resource(VirtioGpuDevice* dev) {
    if (setup_queue(dev, 1U, VGPU_CURSOR_QUEUE_SIZE, &dev->cursor_dma,
                    VGPU_CURSOR_DESC_OFFSET,
                    VGPU_CURSOR_AVAIL_OFFSET,
                    VGPU_CURSOR_USED_OFFSET) < 0) {
        return;
    }

    VirtioGpuResourceCreate2D create2d = {
        .header = { .type = VIRTIO_GPU_CMD_RESOURCE_CREATE_2D },
        .resource_id = VIRTIO_GPU_CURSOR_RESOURCE_ID,
        .format = VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM,
        .width = NEVA_DISPLAY_CURSOR_WIDTH,
        .height = NEVA_DISPLAY_CURSOR_HEIGHT,
    };
    struct {
        VirtioGpuResourceAttachBacking hdr;
        VirtioGpuMemEntry entry;
    } attach = {
        .hdr = {
            .header = { .type = VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING },
            .resource_id = VIRTIO_GPU_CURSOR_RESOURCE_ID,
            .nr_entries = 1U,
        },
        .entry = {
            .addr = dev->cursor_dma.device_address + VGPU_CURSOR_PIXELS_OFFSET,
            .length = VGPU_CURSOR_BYTES,
        },
    };
    VirtioGpuCtrlHeader resp0 = {0};
    VirtioGpuCtrlHeader resp1 = {0};
    GpuCtrlBatchItem batch[2] = {
        { &create2d, sizeof(create2d), &resp0, sizeof(resp0) },
        { &attach, sizeof(attach), &resp1, sizeof(resp1) },
    };
    if (vgpu_send_ctrl_cmd_batch(dev, batch, 2U) < 0
        || resp0.type != VIRTIO_GPU_RESP_OK_NODATA
        || resp1.type != VIRTIO_GPU_RESP_OK_NODATA) {
        return;
    }

    dev->cursor_ready = 1U;
}

static int setup_device(VirtioGpuDevice* dev) {
    if (dev->is_pci) {
        dev->version = 2U;
    } else {
        if (reg_read(dev, VIRTIO_MMIO_MAGIC_VALUE) != VIRTIO_MAGIC
            || reg_read(dev, VIRTIO_MMIO_DEVICE_ID) != VIRTIO_DEVICE_GPU) {
            return fail_stage("magic");
        }
        dev->version = reg_read(dev, VIRTIO_MMIO_VERSION);
        if (dev->version != 1U && dev->version != 2U) {
            return fail_stage("version");
        }
    }

    transport_set_status(dev, 0U);
    transport_set_status(dev, VIRTIO_STATUS_ACKNOWLEDGE | VIRTIO_STATUS_DRIVER);

    uint32_t low32 = 0U;
    uint32_t high32 = 0U;
    transport_read_features(dev, &low32, &high32);
    uint64_t low = low32;
    uint64_t high = high32;
    dev->host_features = low | (high << 32);

    uint64_t accepted = 0ULL;
    if ((low & VIRTIO_GPU_F_VIRGL) != 0ULL) {
        accepted |= VIRTIO_GPU_F_VIRGL;
        dev->virgl_3d = 1U;
    }
    if ((low & VIRTIO_GPU_F_EDID) != 0ULL) {
        accepted |= VIRTIO_GPU_F_EDID;
        dev->edid_supported = 1U;
    }
    if (dev->is_pci) {
        if ((low & VIRTIO_GPU_F_RESOURCE_BLOB) != 0ULL) {
            accepted |= VIRTIO_GPU_F_RESOURCE_BLOB;
            dev->blob_supported = 1U;
        }
        if ((low & VIRTIO_GPU_F_CONTEXT_INIT) != 0ULL) {
            accepted |= VIRTIO_GPU_F_CONTEXT_INIT;
            dev->context_init_supported = 1U;
        }
    }
    if ((high & 1ULL) != 0ULL) {
        accepted |= VIRTIO_F_VERSION_1;
    }

    transport_write_features(dev, accepted);
    if (dev->version == 2U) {
        transport_set_status(dev, VIRTIO_STATUS_ACKNOWLEDGE | VIRTIO_STATUS_DRIVER
                                  | VIRTIO_STATUS_FEATURES_OK);
        if ((transport_get_status(dev) & VIRTIO_STATUS_FEATURES_OK) == 0U) {
            transport_set_status(dev, VIRTIO_STATUS_FAILED);
            return fail_stage("features");
        }
    }

    if (setup_queue(dev, 0U, VGPU_CTRL_QUEUE_SIZE, &dev->ctrl_dma,
                    VGPU_CTRL_DESC_OFFSET,
                    VGPU_CTRL_AVAIL_OFFSET,
                    VGPU_CTRL_USED_OFFSET) < 0) {
        return fail_stage("queue0");
    }
    transport_set_status(dev, VIRTIO_STATUS_ACKNOWLEDGE | VIRTIO_STATUS_DRIVER
                              | VIRTIO_STATUS_FEATURES_OK
                              | VIRTIO_STATUS_DRIVER_OK);

    if (dev->edid_supported) {
        VirtioGpuGetEdid edid_cmd = {
            .header = { .type = VIRTIO_GPU_CMD_GET_EDID },
            .scanout = 0U,
        };
        VirtioGpuRespEdid edid_resp = {0};
        if (send_ctrl_cmd(dev, &edid_cmd, sizeof(edid_cmd),
                          &edid_resp, sizeof(edid_resp)) < 0
            || edid_resp.header.type != VIRTIO_GPU_RESP_OK_EDID
            || edid_resp.size == 0U) {
            dev->edid_supported = 0U;
        }
    }

    if (configure_scanout_mode(dev, 0U, 0U) < 0) {
        return fail_stage("configure-mode");
    }

    setup_cursor_resource(dev);
    if (dev->virgl_3d || dev->context_init_supported) {
        dev->num_capsets = transport_gpu_cfg_read32(
            dev, VIRTIO_GPU_DEV_CFG_NUM_CAPSETS);
        vgpu_3d_probe_capsets(dev);
    }
    return 0;
}

static int notify_ready(void) {
    uint32_t control = startup_handle(
        "control", NEVA_OBJECT_TYPE_REMOTE_OBJECT);
    if (!control) return 1;
    const NevaStartupInfoV1* startup =
        (const NevaStartupInfoV1*)(uintptr_t)USER_STARTUP_INFO_BASE;
    NevaServiceResult res = sys_service_call(
        control, INITD_CONTROL_READY, startup->unit_id,
        startup->instance_generation, 0, 0, NEVA_DEADLINE_INFINITE);
    return res.status == NEVA_STATUS_OK;
}

static uint32_t display_info_flags(const VirtioGpuDevice* dev) {
    uint32_t flags = NEVA_DISPLAY_INFO_FLAG_MODESET
        | NEVA_DISPLAY_INFO_FLAG_PAGE_FLIP;
    if (dev->cursor_ready) flags |= NEVA_DISPLAY_INFO_FLAG_CURSOR;
    if (dev->edid_supported) flags |= NEVA_DISPLAY_INFO_FLAG_EDID;
    if (__atomic_load_n(&dev->config_changed, __ATOMIC_ACQUIRE) != 0U) {
        flags |= NEVA_DISPLAY_INFO_FLAG_CONFIG_CHANGED;
    }
    return flags;
}

static uint64_t logical_display_caps(const VirtioGpuDevice* dev) {
    uint64_t caps = NEVA_DISPLAY_CAP_FRAMEBUFFER
        | NEVA_DISPLAY_CAP_MODESET
        | NEVA_DISPLAY_CAP_PAGE_FLIP;
    if (dev->cursor_ready) caps |= NEVA_DISPLAY_CAP_CURSOR;
    return caps;
}

static void fill_display_info(const VirtioGpuDevice* dev,
                              NevaDisplayInfoV1* out) {
    *out = (NevaDisplayInfoV1){
        .magic = NEVA_DISPLAY_INFO_MAGIC,
        .version = NEVA_DISPLAY_SERVICE_ABI_VERSION,
        .size = sizeof(*out),
        .width = dev->width,
        .height = dev->height,
        .stride = dev->stride,
        .format = NEVA_PIXEL_FORMAT_XRGB8888,
        .fb_bytes = dev->fb_bytes,
        .generation = dev->generation,
        .flags = display_info_flags(dev),
        .flush_count = dev->flush_count,
    };
}

#define VGPU_FBCON_MMAP_BYTES \
    ((sizeof(Fbcon) + 4095U) & ~4095U)

static void stop_fbcon(VirtioGpuDevice* dev) {
    if (__atomic_load_n(&dev->fbcon_active, __ATOMIC_ACQUIRE) != 0U) {
        __atomic_store_n(&dev->fbcon_active, 0U, __ATOMIC_RELEASE);
        if (dev->stop_event) (void)sys_event_signal(dev->stop_event, 1);
    }
    dev->fbcon_dirty_pending = 0U;
    if (dev->fbcon) {
        (void)sys_munmap(dev->fbcon, VGPU_FBCON_MMAP_BYTES);
        dev->fbcon = NULL;
    }
}

static NevaStatus serve_call(VirtioGpuDevice* dev,
                             const NevaServiceInvocation* call,
                             uint32_t* out_handle) {
    *out_handle = NEVA_INVALID_HANDLE;
    if (call->interface_id == NEVA_LOGICAL_DEVICE_INTERFACE_ID
        && call->method == LDEV_RPC_QUERY) {
        if (call->payload_length != sizeof(NevaLogicalDeviceInfoV1)) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        NevaLogicalDeviceInfoV1 info = {
            .magic = NEVA_LOGICAL_DEVICE_INFO_MAGIC,
            .version = NEVA_LOGICAL_DEVICE_ABI_VERSION,
            .size = sizeof(info),
            .name = "disp0",
            .logical_id = 1ULL,
            .interface_id = NEVA_DISPLAY_DRIVER_INTERFACE_ID,
            .capabilities = logical_display_caps(dev),
            .device_class = NEVA_DEVICE_DISPLAY,
            .state = NEVA_LDEV_STATE_ONLINE,
            .generation = dev->generation,
        };
        memcpy((void*)(uintptr_t)call->arg0, &info, sizeof(info));
        return NEVA_STATUS_OK;
    }
    if (call->method == DISPLAY_DRIVER_RPC_QUERY) {
        if (call->payload_length != sizeof(NevaDisplayInfoV1)) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        NevaDisplayInfoV1 info;
        fill_display_info(dev, &info);
        memcpy((void*)(uintptr_t)call->arg0, &info, sizeof(info));
        return NEVA_STATUS_OK;
    }
    if (call->method == DISPLAY_DRIVER_RPC_OPEN_FB) {
        if (call->payload_length != sizeof(NevaDisplayInfoV1)) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        uint32_t slot = (uint32_t)call->arg1;
        if (slot >= VGPU_SCANOUT_SLOTS) return NEVA_STATUS_INVALID_ARGUMENT;
        if (alloc_scanout_slot(dev, slot, 1) < 0) {
            return NEVA_STATUS_NO_MEMORY;
        }
        uint32_t dup = sys_handle_dup(
            dev->fb[slot].vmo,
            HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE
                | HANDLE_RIGHT_RPC | HANDLE_RIGHT_TRANSFER);
        if (!dup) return NEVA_STATUS_BAD_HANDLE;
        NevaDisplayInfoV1 info;
        fill_display_info(dev, &info);
        memcpy((void*)(uintptr_t)call->arg0, &info, sizeof(info));
        *out_handle = dup;
        return NEVA_STATUS_OK;
    }
    if (call->method == DISPLAY_DRIVER_RPC_FLUSH) {
        if (call->payload_length != sizeof(NevaDisplayFlushV1)) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        const NevaDisplayFlushV1* req =
            (const NevaDisplayFlushV1*)(uintptr_t)call->arg0;
        if (req->magic != NEVA_DISPLAY_FLUSH_MAGIC
            || req->version != NEVA_DISPLAY_SERVICE_ABI_VERSION
            || req->size != sizeof(*req)) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        if (req->generation != dev->generation) {
            return NEVA_STATUS_STALE;
        }
        stop_fbcon(dev);
        if (present_scanout_slot(dev, 0U, req->x, req->y,
                                 req->width, req->height, 1) < 0) {
            return NEVA_STATUS_IO;
        }
        return NEVA_STATUS_OK;
    }
    if (call->method == DISPLAY_DRIVER_RPC_DUP_EVENT) {
        if (call->payload_length != 0U) return NEVA_STATUS_INVALID_ARGUMENT;
        if (!dev->display_event) return NEVA_STATUS_BAD_STATE;
        uint32_t dup = sys_handle_dup(
            dev->display_event,
            HANDLE_RIGHT_READ | HANDLE_RIGHT_RPC | HANDLE_RIGHT_TRANSFER);
        if (!dup) return NEVA_STATUS_BAD_HANDLE;
        *out_handle = dup;
        return NEVA_STATUS_OK;
    }
    if (call->method == DISPLAY_DRIVER_RPC_MODESET) {
        if (call->payload_length != sizeof(NevaDisplayModesetV1)) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        const NevaDisplayModesetV1* req =
            (const NevaDisplayModesetV1*)(uintptr_t)call->arg0;
        if (req->magic != NEVA_DISPLAY_MODESET_MAGIC
            || req->version != NEVA_DISPLAY_SERVICE_ABI_VERSION
            || req->size != sizeof(*req)
            || req->flags != 0U) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        if (req->expected_generation != 0U
            && req->expected_generation != dev->generation) {
            return NEVA_STATUS_STALE;
        }
        stop_fbcon(dev);
        if (configure_scanout_mode(dev, req->width, req->height) < 0) {
            return NEVA_STATUS_IO;
        }
        return NEVA_STATUS_OK;
    }
    if (call->method == DISPLAY_DRIVER_RPC_PAGE_FLIP) {
        if (call->payload_length != sizeof(NevaDisplayPageFlipV1)) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        const NevaDisplayPageFlipV1* req =
            (const NevaDisplayPageFlipV1*)(uintptr_t)call->arg0;
        if (req->magic != NEVA_DISPLAY_PAGE_FLIP_MAGIC
            || req->version != NEVA_DISPLAY_SERVICE_ABI_VERSION
            || req->size != sizeof(*req)
            || req->buffer_index >= VGPU_SCANOUT_SLOTS) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        if (req->generation != dev->generation) {
            return NEVA_STATUS_STALE;
        }
        if (!dev->fb[req->buffer_index].allocated) {
            return NEVA_STATUS_BAD_STATE;
        }
        stop_fbcon(dev);
        if (present_scanout_slot(dev, req->buffer_index, req->x, req->y,
                                 req->width, req->height, 1) < 0) {
            return NEVA_STATUS_IO;
        }
        return NEVA_STATUS_OK;
    }
    if (call->method == DISPLAY_DRIVER_RPC_OPEN_CURSOR) {
        if (call->payload_length != 0U) return NEVA_STATUS_INVALID_ARGUMENT;
        if (!dev->cursor_ready) {
            return NEVA_STATUS_NOT_SUPPORTED;
        }
        if (ensure_cursor_vmo(dev) < 0) {
            return NEVA_STATUS_NO_MEMORY;
        }
        uint32_t dup = sys_handle_dup(
            dev->cursor_vmo,
            HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE
                | HANDLE_RIGHT_RPC | HANDLE_RIGHT_TRANSFER);
        if (!dup) return NEVA_STATUS_BAD_HANDLE;
        *out_handle = dup;
        return NEVA_STATUS_OK;
    }
    if (call->method == DISPLAY_DRIVER_RPC_CURSOR_UPDATE) {
        if (call->payload_length != sizeof(NevaDisplayCursorV1)) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        if (!dev->cursor_ready) return NEVA_STATUS_NOT_SUPPORTED;
        const NevaDisplayCursorV1* req =
            (const NevaDisplayCursorV1*)(uintptr_t)call->arg0;
        if (req->magic != NEVA_DISPLAY_CURSOR_MAGIC
            || req->version != NEVA_DISPLAY_SERVICE_ABI_VERSION
            || req->size != sizeof(*req)) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        if (req->generation != 0U && req->generation != dev->generation) {
            return NEVA_STATUS_STALE;
        }

        uint32_t hot_x = req->hot_x < NEVA_DISPLAY_CURSOR_WIDTH
            ? req->hot_x : (NEVA_DISPLAY_CURSOR_WIDTH - 1U);
        uint32_t hot_y = req->hot_y < NEVA_DISPLAY_CURSOR_HEIGHT
            ? req->hot_y : (NEVA_DISPLAY_CURSOR_HEIGHT - 1U);
        uint32_t cx = req->x < 0 ? 0U : (uint32_t)req->x;
        uint32_t cy = req->y < 0 ? 0U : (uint32_t)req->y;

        if ((req->flags & NEVA_DISPLAY_CURSOR_FLAG_ENABLE) == 0U) {
            VirtioGpuUpdateCursor hide = {
                .header = { .type = VIRTIO_GPU_CMD_UPDATE_CURSOR },
                .pos = { .scanout_id = 0U, .x = cx, .y = cy },
                .resource_id = 0U,
            };
            return send_cursor_cmd(dev, &hide) == 0
                ? NEVA_STATUS_OK : NEVA_STATUS_IO;
        }

        if ((req->flags & NEVA_DISPLAY_CURSOR_FLAG_UPDATE_IMAGE) != 0U) {
            if (!dev->cursor_cpu && ensure_cursor_vmo(dev) < 0) {
                return NEVA_STATUS_NO_MEMORY;
            }
            memcpy(dev->cursor_dma.cpu + VGPU_CURSOR_PIXELS_OFFSET,
                   dev->cursor_cpu, VGPU_CURSOR_BYTES);
            sync_dma_chunk(&dev->cursor_dma, VGPU_CURSOR_PIXELS_OFFSET,
                           VGPU_CURSOR_BYTES);
            VirtioGpuTransferToHost2D xfer = {
                .header = { .type = VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D },
                .rect = {
                    .x = 0U,
                    .y = 0U,
                    .width = NEVA_DISPLAY_CURSOR_WIDTH,
                    .height = NEVA_DISPLAY_CURSOR_HEIGHT,
                },
                .offset = 0ULL,
                .resource_id = VIRTIO_GPU_CURSOR_RESOURCE_ID,
            };
            VirtioGpuCtrlHeader resp = {0};
            if (send_ctrl_cmd(dev, &xfer, sizeof(xfer),
                              &resp, sizeof(resp)) < 0
                || resp.type != VIRTIO_GPU_RESP_OK_NODATA) {
                return NEVA_STATUS_IO;
            }
            VirtioGpuUpdateCursor upd = {
                .header = { .type = VIRTIO_GPU_CMD_UPDATE_CURSOR },
                .pos = { .scanout_id = 0U, .x = cx, .y = cy },
                .resource_id = VIRTIO_GPU_CURSOR_RESOURCE_ID,
                .hot_x = hot_x,
                .hot_y = hot_y,
            };
            return send_cursor_cmd(dev, &upd) == 0
                ? NEVA_STATUS_OK : NEVA_STATUS_IO;
        }

        VirtioGpuUpdateCursor move = {
            .header = { .type = VIRTIO_GPU_CMD_MOVE_CURSOR },
            .pos = { .scanout_id = 0U, .x = cx, .y = cy },
            .resource_id = VIRTIO_GPU_CURSOR_RESOURCE_ID,
            .hot_x = hot_x,
            .hot_y = hot_y,
        };
        return send_cursor_cmd(dev, &move) == 0
            ? NEVA_STATUS_OK : NEVA_STATUS_IO;
    }
    if (call->method >= GPU_DRIVER_RPC_QUERY
        && call->method <= GPU_DRIVER_RPC_RESOURCE_CREATE_BLOB) {
        return vgpu_3d_serve_call(dev, call, out_handle);
    }
    return NEVA_STATUS_NOT_SUPPORTED;
}

static void fbcon_watch_thread(uint64_t arg) {
    VirtioGpuDevice* dev = (VirtioGpuDevice*)(uintptr_t)arg;
    uint32_t handles[2] = { dev->stop_event, dev->log_event };
    while (__atomic_load_n(&dev->fbcon_active, __ATOMIC_ACQUIRE) != 0U) {
        NevaStatus st = sys_event_wait_any(
            handles, 2U, NEVA_DEADLINE_INFINITE, 0);
        if (__atomic_load_n(&dev->fbcon_active, __ATOMIC_ACQUIRE) == 0U) break;
        if (st == NEVA_STATUS_OK) {
            if (dev->wake_event) (void)sys_event_signal(dev->wake_event, 1);
        } else if (st != NEVA_STATUS_INTERRUPTED
                   && st != NEVA_STATUS_WOULD_BLOCK) {
            break;
        }
    }
    sys_thread_exit(0, 0, 0);
}

static uint32_t bind_port_with_event(uint32_t receive_event) {
    uint32_t port = startup_handle("activation", NEVA_OBJECT_TYPE_SERVICE_PORT);
    uint32_t domain = startup_handle("domain", NEVA_OBJECT_TYPE_SERVICE_DOMAIN);
    NevaServicePortInfoV1 info;
    if (!port || !domain
        || (NevaStatus)(int64_t)sys_rpc(
               port, SERVICE_PORT_RPC_QUERY,
               (uint64_t)(uintptr_t)&info, sizeof(info)) != NEVA_STATUS_OK) {
        return NEVA_INVALID_HANDLE;
    }
    NevaServicePortBindV1 bind = {
        .magic = NEVA_SERVICE_BIND_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .size = sizeof(bind),
        .expected_generation = info.generation,
        .domain_handle = domain,
        .receive_event_handle = receive_event,
    };
    int64_t binding = (int64_t)sys_rpc(
        port, SERVICE_PORT_RPC_BIND, (uint64_t)(uintptr_t)&bind, sizeof(bind));
    return (binding > 0 && binding <= UINT32_MAX) ? (uint32_t)binding
                                                  : NEVA_INVALID_HANDLE;
}

static void drain_console_and_flush(VirtioGpuDevice* dev, int force_flush) {
    if (__atomic_load_n(&dev->fbcon_active, __ATOMIC_ACQUIRE) == 0U
        || !dev->console_handle || !dev->fbcon || !dev->fb[0].allocated) {
        return;
    }
    char buf[1024];
    for (uint32_t pass = 0; pass < 64U; pass++) {
        int64_t n = (int64_t)sys_rpc5(
            dev->console_handle, CONSOLE_RPC_READ_OUTPUT,
            (uint64_t)(uintptr_t)buf, sizeof(buf), dev->log_offset);
        if (n <= 0) break;
        dev->log_offset += (uint64_t)n;
        fbcon_write(dev->fbcon, buf, (size_t)n);
        if ((size_t)n < 512U) break;
    }
    if (dev->fbcon->dirty_min_row < dev->fbcon->dirty_max_row) {
        dev->fbcon_dirty_pending = 1U;
    }
    if (!dev->fbcon_dirty_pending) return;

    uint64_t now = virtio_gpu_now_ns(dev);
    if (!force_flush && dev->fbcon_last_flush_ns != 0ULL
        && now >= dev->fbcon_last_flush_ns
        && (now - dev->fbcon_last_flush_ns) < 16000000ULL) {
        return;
    }

    uint32_t dirty_y = 0;
    uint32_t dirty_h = 0;
    fbcon_render_dirty(dev->fbcon, &dirty_y, &dirty_h);
    dev->fbcon_dirty_pending = 0U;
    if (dirty_h > 0
        && __atomic_load_n(&dev->fbcon_active, __ATOMIC_ACQUIRE) != 0U) {
        (void)present_scanout_slot(
            dev, 0U, 0U, dirty_y, dev->width, dirty_h, 0);
        dev->fbcon_last_flush_ns = virtio_gpu_now_ns(dev);
    }
}

static void fbcon_start(VirtioGpuDevice* dev) {
    dev->console_handle = startup_handle("console", 0);
    if (!dev->console_handle || !dev->fb[0].allocated) return;
    void* fbcon_mem = sys_mmap(NULL, VGPU_FBCON_MMAP_BYTES,
                               VM_PROT_READ | VM_PROT_WRITE,
                               VM_MAP_PRIVATE | VM_MAP_ANONYMOUS
                                   | VM_MAP_DONTFORK,
                               0, 0ULL);
    if (!fbcon_mem || fbcon_mem == NEVA_MAP_FAILED) return;
    dev->fbcon = (Fbcon*)fbcon_mem;
    fbcon_init(dev->fbcon, (uint32_t*)dev->fb[0].cpu,
               dev->width, dev->height, dev->stride);

    int64_t log_ev = (int64_t)sys_rpc(
        dev->console_handle, CONSOLE_RPC_DUP_OUTPUT_EVENT, 0, 0);
    int64_t wake_ev = sys_event_create(0, 1);
    int64_t stop_ev = sys_event_create(0, 1);
    if (log_ev <= 0 || log_ev > UINT32_MAX
        || wake_ev <= 0 || wake_ev > UINT32_MAX
        || stop_ev <= 0 || stop_ev > UINT32_MAX) {
        if (log_ev > 0 && log_ev <= UINT32_MAX) (void)sys_handle_close((uint32_t)log_ev);
        if (wake_ev > 0 && wake_ev <= UINT32_MAX) (void)sys_handle_close((uint32_t)wake_ev);
        if (stop_ev > 0 && stop_ev <= UINT32_MAX) (void)sys_handle_close((uint32_t)stop_ev);
        (void)sys_munmap(dev->fbcon, VGPU_FBCON_MMAP_BYTES);
        dev->fbcon = NULL;
        return;
    }
    dev->log_event = (uint32_t)log_ev;
    dev->wake_event = (uint32_t)wake_ev;
    dev->stop_event = (uint32_t)stop_ev;
    __atomic_store_n(&dev->fbcon_active, 1U, __ATOMIC_RELEASE);

    drain_console_and_flush(dev, 1);

    NevaThreadCreateV1 watch_req = {
        .magic = NEVA_THREAD_CREATE_MAGIC,
        .version = NEVA_THREAD_CREATE_VERSION,
        .size = sizeof(watch_req),
        .entry = (uint64_t)(uintptr_t)fbcon_watch_thread,
        .stack = (uint64_t)(uintptr_t)(g_fbcon_stack + sizeof(g_fbcon_stack)),
        .arg = (uint64_t)(uintptr_t)dev,
    };
    if (sys_thread_create(&watch_req) > 0) {
        dev->watch_thread_started = 1;
    }
}

static void start_irq_thread(VirtioGpuDevice* dev) {
    if (!dev->irq_handle || !dev->irq_event) return;
    NevaThreadCreateV1 irq_req = {
        .magic = NEVA_THREAD_CREATE_MAGIC,
        .version = NEVA_THREAD_CREATE_VERSION,
        .size = sizeof(irq_req),
        .entry = (uint64_t)(uintptr_t)gpu_irq_thread,
        .stack = (uint64_t)(uintptr_t)(g_irq_stack + sizeof(g_irq_stack)),
        .arg = (uint64_t)(uintptr_t)dev,
    };
    if (sys_thread_create(&irq_req) > 0) {
        __atomic_store_n(&dev->irq_thread_started, 1U, __ATOMIC_RELEASE);
    }
}

static void format_hex_u64(char out[19], uint64_t val) {
    static const char hex[] = "0123456789abcdef";
    out[0] = '0';
    out[1] = 'x';
    for (int i = 0; i < 16; i++) {
        out[2 + i] = hex[(val >> ((15 - i) * 4)) & 0xFULL];
    }
    out[18] = '\0';
}

void main(void) {
    if (open_device_resources(&g_gpu) < 0 || setup_device(&g_gpu) < 0) {
        sys_exit(1);
    }
    start_irq_thread(&g_gpu);
    fbcon_start(&g_gpu);
    uint32_t binding = g_gpu.wake_event
        ? bind_port_with_event(g_gpu.wake_event) : NEVA_INVALID_HANDLE;
    if (!binding) binding = neva_activation_bind();
    if (!binding || !notify_ready()) sys_exit(1);
    neva_log_ok("DRV_VIRTIO_GPU: ready");
    if (g_gpu.is_pci) {
        neva_log_info("DRV_VIRTIO_GPU: pci transport ready");
        if (g_gpu.hostmem_ready) {
            neva_log_u64(NEVA_LOG_INFO, "DRV_VIRTIO_GPU: hostmem_mb=",
                         g_gpu.hostmem_bytes >> 20U);
        }
        char mask_buf[19];
        format_hex_u64(mask_buf, g_gpu.supported_capset_mask);
        neva_log_kv(NEVA_LOG_INFO, "DRV_VIRTIO_GPU: capset_mask=", mask_buf);
    }
    if (g_gpu.virgl_3d) {
        neva_log_info("DRV_VIRTIO_GPU: virgl 3d enabled");
    }
    drain_console_and_flush(&g_gpu, 1);

    while (1) {
        drain_console_and_flush(&g_gpu, 0);
        uint64_t deadline = NEVA_DEADLINE_INFINITE;
        if (__atomic_load_n(&g_gpu.fbcon_active, __ATOMIC_ACQUIRE) != 0U
            && g_gpu.fbcon_dirty_pending && g_gpu.system_handle) {
            uint64_t now = virtio_gpu_now_ns(&g_gpu);
            uint64_t target = g_gpu.fbcon_last_flush_ns + 16000000ULL;
            deadline = target > now ? target : now;
        }
        NevaServiceInvocation call = sys_service_recv_or_wake(
            binding, deadline);
        if (call.status == NEVA_STATUS_WOULD_BLOCK
            || call.status == NEVA_STATUS_TIMED_OUT
            || call.status == NEVA_STATUS_CANCELLED) {
            continue;
        }
        if (call.status != NEVA_STATUS_OK) sys_exit(1);
        uint32_t reply_handle = NEVA_INVALID_HANDLE;
        NevaStatus status = serve_call(&g_gpu, &call, &reply_handle);
        if (call.handle != NEVA_INVALID_HANDLE) {
            (void)sys_handle_close(call.handle);
        }
        if (call.second_handle != NEVA_INVALID_HANDLE) {
            (void)sys_handle_close(call.second_handle);
        }
        if (sys_service_reply(binding, call.invocation,
                              (uint64_t)(int64_t)status, reply_handle)
            != NEVA_STATUS_OK) {
            if (reply_handle) (void)sys_handle_close(reply_handle);
            sys_exit(1);
        }
    }
}
