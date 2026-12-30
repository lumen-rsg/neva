#include "virtio_gpu_internal.h"

static uint32_t align_page_u32(uint32_t n) {
    return (n + (VGPU_3D_PAGE_BYTES - 1U)) & ~(VGPU_3D_PAGE_BYTES - 1U);
}

typedef struct {
    uint32_t pid;
    uint32_t state;
    uint32_t parent_pid;
    uint32_t uid;
    uint32_t gid;
    uint32_t reserved;
} GpuProcInfoEntry;

static int gpu_process_alive(const VirtioGpuDevice* dev, uint32_t pid) {
    if (!dev || !dev->system_handle || pid == 0U) return 1;
    GpuProcInfoEntry entries[64];
    int64_t count = (int64_t)sys_rpc(
        dev->system_handle, SYSTEM_RPC_PROC_LIST,
        (uint64_t)(uintptr_t)entries, sizeof(entries));
    if (count < 0 || count > 64) return 1;
    for (int64_t i = 0; i < count; i++) {
        if (entries[i].pid == pid) return 1;
    }
    return 0;
}

// Synchronously revoke the hostmem aperture VMO via VM_OBJECT_RPC_REVOKE so
// all client PTEs are zapped and TLBI'd before recycling BAR pages (NI-SEC-P02).
// Falls back to quarantine if revocation returns an error.
static int vgpu_try_revoke_hostmem_vmo(uint32_t vmo_handle) {
    if (!vmo_handle) return 0;
    int64_t rc = (int64_t)sys_rpc(
        vmo_handle, VM_OBJECT_RPC_REVOKE, 0, 0);
    return (NevaStatus)rc == NEVA_STATUS_OK ? 1 : 0;
}

static void hostmem_quarantine_pages(VirtioGpuDevice* dev, uint32_t owner_pid,
                                     uint32_t start_page, uint32_t page_count,
                                     uint32_t vmo_handle) {
    if (page_count == 0U) {
        if (vmo_handle) (void)sys_handle_close(vmo_handle);
        return;
    }
    if (vmo_handle && vgpu_try_revoke_hostmem_vmo(vmo_handle)) {
        (void)sys_handle_close(vmo_handle);
        for (uint32_t i = 0U; i < page_count; i++) {
            uint32_t p = start_page + i;
            if (p < dev->hostmem_total_pages) {
                dev->hostmem_used_bits[p / 64U] &= ~(1ULL << (p % 64U));
            }
        }
        return;
    }
    for (uint32_t i = 0U; i < VGPU_HOSTMEM_QUARANTINE_MAX; i++) {
        if (!dev->hostmem_quarantine[i].active) {
            dev->hostmem_quarantine[i] = (GpuHostmemQuarantine){
                .active = 1U,
                .owner_pid = owner_pid,
                .start_page = start_page,
                .page_count = page_count,
                .vmo_handle = vmo_handle,
            };
            return;
        }
    }
    // Fail closed if quarantine table is full: keep hostmem_used_bits set so
    // these BAR pages can never be exposed to a different client.
    if (vmo_handle) (void)sys_handle_close(vmo_handle);
}

static void hostmem_reclaim_quarantined(VirtioGpuDevice* dev) {
    for (uint32_t i = 0U; i < VGPU_HOSTMEM_QUARANTINE_MAX; i++) {
        GpuHostmemQuarantine* q = &dev->hostmem_quarantine[i];
        if (!q->active) continue;
        if (gpu_process_alive(dev, q->owner_pid)) continue;
        if (q->vmo_handle) (void)sys_handle_close(q->vmo_handle);
        for (uint32_t k = 0U; k < q->page_count; k++) {
            uint32_t p = q->start_page + k;
            if (p < dev->hostmem_total_pages) {
                dev->hostmem_used_bits[p / 64U] &= ~(1ULL << (p % 64U));
            }
        }
        memset(q, 0, sizeof(*q));
    }
}

static Gpu3DContext* find_ctx_owned(VirtioGpuDevice* dev, uint32_t ctx_id,
                                    uint32_t caller_pid,
                                    NevaStatus* status_out) {
    if (ctx_id == 0U || ctx_id > VGPU_3D_MAX_CONTEXTS) {
        if (status_out) *status_out = NEVA_STATUS_NOT_FOUND;
        return NULL;
    }
    Gpu3DContext* ctx = &dev->contexts[ctx_id - 1U];
    if (!ctx->active) {
        if (status_out) *status_out = NEVA_STATUS_NOT_FOUND;
        return NULL;
    }
    if (ctx->owner_pid != caller_pid) {
        if (status_out) *status_out = NEVA_STATUS_ACCESS_DENIED;
        return NULL;
    }
    if (status_out) *status_out = NEVA_STATUS_OK;
    return ctx;
}

static Gpu3DResource* find_res(VirtioGpuDevice* dev, uint32_t ctx_id,
                               uint32_t res_id) {
    if (res_id == 0U) return NULL;
    for (uint32_t i = 0; i < VGPU_3D_MAX_RESOURCES; i++) {
        Gpu3DResource* r = &dev->resources[i];
        if (r->active && r->res_id == res_id
            && (ctx_id == 0U || r->ctx_id == ctx_id)) {
            return r;
        }
    }
    return NULL;
}

static Gpu3DResource* find_res_owned(VirtioGpuDevice* dev, uint32_t ctx_id,
                                     uint32_t res_id, uint32_t caller_pid,
                                     NevaStatus* status_out) {
    Gpu3DResource* r = find_res(dev, ctx_id, res_id);
    if (!r) {
        if (status_out) *status_out = NEVA_STATUS_NOT_FOUND;
        return NULL;
    }
    if (r->owner_pid != caller_pid) {
        if (status_out) *status_out = NEVA_STATUS_ACCESS_DENIED;
        return NULL;
    }
    if (status_out) *status_out = NEVA_STATUS_OK;
    return r;
}

static int slab_bit_get(const Gpu3DSlab* slab, uint32_t page) {
    return (int)((slab->used_bits[page >> 6] >> (page & 63U)) & 1ULL);
}

static void slab_bit_set(Gpu3DSlab* slab, uint32_t page, int used) {
    uint64_t mask = 1ULL << (page & 63U);
    if (used) slab->used_bits[page >> 6] |= mask;
    else slab->used_bits[page >> 6] &= ~mask;
}

static void slab_free_extents(VirtioGpuDevice* dev, const Gpu3DExtent* extents,
                              uint32_t extent_count) {
    for (uint32_t e = 0; e < extent_count; e++) {
        if (extents[e].slab_idx >= VGPU_3D_MAX_SLABS) continue;
        Gpu3DSlab* slab = &dev->slabs[extents[e].slab_idx];
        if (!slab->allocated) continue;
        for (uint32_t p = 0; p < extents[e].page_count; p++) {
            uint32_t idx = extents[e].start_page + p;
            if (idx < VGPU_3D_SLAB_PAGES) slab_bit_set(slab, idx, 0);
        }
    }
}

static uint32_t slab_alloc_run(Gpu3DSlab* slab, uint32_t max_pages,
                               uint16_t* start_out) {
    // Prefer a contiguous run long enough for max_pages, or the largest free run.
    uint32_t best_start = 0U;
    uint32_t best_len = 0U;
    uint32_t cur_start = 0U;
    uint32_t cur_len = 0U;

    for (uint32_t p = 0; p < VGPU_3D_SLAB_PAGES; p++) {
        if (!slab_bit_get(slab, p)) {
            if (cur_len == 0U) cur_start = p;
            cur_len++;
            if (cur_len >= max_pages) {
                for (uint32_t k = 0; k < max_pages; k++) {
                    slab_bit_set(slab, cur_start + k, 1);
                }
                *start_out = (uint16_t)cur_start;
                return max_pages;
            }
            if (cur_len > best_len) {
                best_start = cur_start;
                best_len = cur_len;
            }
        } else {
            cur_len = 0U;
        }
    }
    if (best_len > 0U) {
        for (uint32_t k = 0; k < best_len; k++) {
            slab_bit_set(slab, best_start + k, 1);
        }
        *start_out = (uint16_t)best_start;
    }
    return best_len;
}

static int alloc_resource_pages(VirtioGpuDevice* dev, uint32_t total_pages,
                                Gpu3DExtent extents[VGPU_3D_MAX_RESOURCE_EXTENTS],
                                uint32_t* extent_count_out) {
    uint32_t rem = total_pages;
    uint32_t ecount = 0U;

    while (rem > 0U) {
        if (ecount >= VGPU_3D_MAX_RESOURCE_EXTENTS) {
            slab_free_extents(dev, extents, ecount);
            return -1;
        }
        uint16_t start = 0U;
        uint32_t got = 0U;
        uint32_t picked_slab = UINT32_MAX;

        // First look for a contiguous fit in already-allocated slabs.
        for (uint32_t s = 0; s < VGPU_3D_MAX_SLABS; s++) {
            if (!dev->slabs[s].allocated) continue;
            got = slab_alloc_run(&dev->slabs[s], rem, &start);
            if (got == rem) {
                picked_slab = s;
                break;
            }
            if (got > 0U) {
                // Undo partial fit while still looking for full contiguous run.
                Gpu3DExtent tmp = {
                    .slab_idx = (uint8_t)s,
                    .start_page = start,
                    .page_count = (uint16_t)got,
                };
                slab_free_extents(dev, &tmp, 1U);
                got = 0U;
            }
        }

        // If no existing slab could fit rem contiguously, try allocating a new slab.
        if (got == 0U) {
            for (uint32_t s = 0; s < VGPU_3D_MAX_SLABS; s++) {
                if (dev->slabs[s].allocated) continue;
                if (vgpu_alloc_dma_chunk(dev, VGPU_3D_SLAB_BYTES,
                                         &dev->slabs[s].dma) == 0) {
                    dev->slabs[s].allocated = 1U;
                    memset(dev->slabs[s].used_bits, 0,
                           sizeof(dev->slabs[s].used_bits));
                    uint32_t want = rem < VGPU_3D_SLAB_PAGES
                        ? rem : VGPU_3D_SLAB_PAGES;
                    got = slab_alloc_run(&dev->slabs[s], want, &start);
                    picked_slab = s;
                }
                break;
            }
        }

        // Otherwise take the largest available chunk across existing slabs.
        if (got == 0U) {
            for (uint32_t s = 0; s < VGPU_3D_MAX_SLABS; s++) {
                if (!dev->slabs[s].allocated) continue;
                got = slab_alloc_run(&dev->slabs[s], rem, &start);
                if (got > 0U) {
                    picked_slab = s;
                    break;
                }
            }
        }

        if (got == 0U || picked_slab == UINT32_MAX) {
            slab_free_extents(dev, extents, ecount);
            return -1;
        }
        extents[ecount++] = (Gpu3DExtent){
            .slab_idx = (uint8_t)picked_slab,
            .start_page = start,
            .page_count = (uint16_t)got,
        };
        rem -= got;
    }

    *extent_count_out = ecount;
    return 0;
}

static int copy_resource_backing(VirtioGpuDevice* dev, Gpu3DResource* res,
                                 uint32_t backing_offset, uint8_t* client_buf,
                                 uint32_t len, int from_backing) {
    if (len == 0U) return 0;
    if (len > res->byte_size || backing_offset > res->byte_size - len) {
        return -1;
    }

    uint32_t cur_res_off = 0U;
    uint32_t rem = len;
    uint32_t target_end = backing_offset + len;

    for (uint32_t e = 0; e < res->extent_count && rem > 0U; e++) {
        const Gpu3DExtent* ext = &res->extents[e];
        uint32_t ext_bytes = (uint32_t)ext->page_count * VGPU_3D_PAGE_BYTES;
        uint32_t ext_end = cur_res_off + ext_bytes;

        if (target_end > cur_res_off && backing_offset < ext_end) {
            uint32_t local_start = backing_offset > cur_res_off
                ? (backing_offset - cur_res_off) : 0U;
            uint32_t local_end = target_end < ext_end
                ? (target_end - cur_res_off) : ext_bytes;
            uint32_t chunk_len = local_end - local_start;
            GpuDmaChunk* dma = &dev->slabs[ext->slab_idx].dma;
            uint32_t dma_off = (uint32_t)ext->start_page * VGPU_3D_PAGE_BYTES
                + local_start;

            if (from_backing) {
                vgpu_sync_dma_chunk(dma, dma_off, chunk_len, 1);
                memcpy(client_buf, dma->cpu + dma_off, chunk_len);
            } else {
                memcpy(dma->cpu + dma_off, client_buf, chunk_len);
                vgpu_sync_dma_chunk(dma, dma_off, chunk_len, 0);
            }
            client_buf += chunk_len;
            rem -= chunk_len;
        }
        cur_res_off = ext_end;
    }
    return rem == 0U ? 0 : -1;
}

static void destroy_resource_entry(VirtioGpuDevice* dev, Gpu3DResource* res) {
    if (!dev || !res || !res->active) return;

    VirtioGpuCtrlHeader resp = {0};
    if (res->is_blob) {
        if (res->blob_mapped) {
            VirtioGpuResourceUnmapBlob unmap = {
                .header = {
                    .type = VIRTIO_GPU_CMD_RESOURCE_UNMAP_BLOB,
                    .ctx_id = res->ctx_id,
                },
                .resource_id = res->res_id,
            };
            (void)vgpu_send_ctrl_cmd_ext(
                dev, &unmap, sizeof(unmap), 0ULL, 0U, &resp, sizeof(resp));
            // Do not immediately recycle hostmem BAR slots while the owning
            // client may still hold live R/W aperture PTEs (NI-SEC-P02).
            hostmem_quarantine_pages(dev, res->owner_pid,
                                     res->hostmem_start_page,
                                     res->hostmem_page_count,
                                     res->hostmem_vmo);
            res->hostmem_vmo = NEVA_INVALID_HANDLE;
        } else if (res->hostmem_vmo) {
            (void)sys_handle_close(res->hostmem_vmo);
            res->hostmem_vmo = NEVA_INVALID_HANDLE;
        }
        VirtioGpuCtxResource detach_ctx = {
            .header = {
                .type = VIRTIO_GPU_CMD_CTX_DETACH_RESOURCE,
                .ctx_id = res->ctx_id,
            },
            .resource_id = res->res_id,
        };
        memset(&resp, 0, sizeof(resp));
        (void)vgpu_send_ctrl_cmd_ext(
            dev, &detach_ctx, sizeof(detach_ctx), 0ULL, 0U, &resp, sizeof(resp));

        VirtioGpuResourceUnref unref = {
            .header = {
                .type = VIRTIO_GPU_CMD_RESOURCE_UNREF,
                .ctx_id = res->ctx_id,
            },
            .resource_id = res->res_id,
        };
        memset(&resp, 0, sizeof(resp));
        (void)vgpu_send_ctrl_cmd_ext(
            dev, &unref, sizeof(unref), 0ULL, 0U, &resp, sizeof(resp));
        memset(res, 0, sizeof(*res));
        return;
    }

    VirtioGpuCtxResource detach_ctx = {
        .header = {
            .type = VIRTIO_GPU_CMD_CTX_DETACH_RESOURCE,
            .ctx_id = res->ctx_id,
        },
        .resource_id = res->res_id,
    };
    (void)vgpu_send_ctrl_cmd_ext(
        dev, &detach_ctx, sizeof(detach_ctx), 0ULL, 0U, &resp, sizeof(resp));

    VirtioGpuResourceDetachBacking detach_bak = {
        .header = {
            .type = VIRTIO_GPU_CMD_RESOURCE_DETACH_BACKING,
            .ctx_id = res->ctx_id,
        },
        .resource_id = res->res_id,
    };
    memset(&resp, 0, sizeof(resp));
    (void)vgpu_send_ctrl_cmd_ext(
        dev, &detach_bak, sizeof(detach_bak), 0ULL, 0U, &resp, sizeof(resp));

    VirtioGpuResourceUnref unref = {
        .header = {
            .type = VIRTIO_GPU_CMD_RESOURCE_UNREF,
            .ctx_id = res->ctx_id,
        },
        .resource_id = res->res_id,
    };
    memset(&resp, 0, sizeof(resp));
    (void)vgpu_send_ctrl_cmd_ext(
        dev, &unref, sizeof(unref), 0ULL, 0U, &resp, sizeof(resp));

    slab_free_extents(dev, res->extents, res->extent_count);
    memset(res, 0, sizeof(*res));
}

static uint32_t alloc_next_res_id(VirtioGpuDevice* dev) {
    if (dev->next_res_id < VGPU_3D_FIRST_RESOURCE_ID) {
        dev->next_res_id = VGPU_3D_FIRST_RESOURCE_ID;
    }
    for (uint32_t attempt = 0; attempt < VGPU_3D_MAX_RESOURCES * 2U; attempt++) {
        uint32_t candidate = dev->next_res_id++;
        if (dev->next_res_id < VGPU_3D_FIRST_RESOURCE_ID) {
            dev->next_res_id = VGPU_3D_FIRST_RESOURCE_ID;
        }
        if (candidate >= VGPU_3D_FIRST_RESOURCE_ID
            && !find_res(dev, 0U, candidate)) {
            return candidate;
        }
    }
    return 0U;
}

void vgpu_3d_probe_capsets(VirtioGpuDevice* dev) {
    if (!dev || !dev->virgl_3d) return;

    uint32_t count = dev->num_capsets;
    if (count > VGPU_3D_MAX_CAPSETS) count = VGPU_3D_MAX_CAPSETS;
    dev->supported_capset_mask = 0ULL;

    for (uint32_t i = 0; i < count; i++) {
        VirtioGpuGetCapsetInfo req = {
            .header = { .type = VIRTIO_GPU_CMD_GET_CAPSET_INFO },
            .capset_index = i,
        };
        VirtioGpuRespCapsetInfo resp = {0};
        if (vgpu_send_ctrl_cmd_ext(dev, &req, sizeof(req), 0ULL, 0U,
                                   &resp, sizeof(resp)) == 0
            && resp.header.type == VIRTIO_GPU_RESP_OK_CAPSET_INFO) {
            dev->capsets[i] = (GpuCapsetDesc){
                .capset_id = resp.capset_id,
                .max_version = resp.capset_max_version,
                .max_size = resp.capset_max_size,
                .valid = 1U,
            };
            if (resp.capset_id < 64U) {
                dev->supported_capset_mask |= (1ULL << resp.capset_id);
            }
        }
    }
}

static NevaStatus handle_query(const VirtioGpuDevice* dev,
                               const NevaServiceInvocation* call) {
    if (call->payload_length != sizeof(NevaGpuInfoV1)) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    uint32_t flags = 0U;
    if (dev->blob_supported) flags |= NEVA_GPU_INFO_FLAG_RESOURCE_BLOB;
    if (dev->context_init_supported) flags |= NEVA_GPU_INFO_FLAG_CONTEXT_INIT;
    if (dev->hostmem_ready) flags |= NEVA_GPU_INFO_FLAG_HOST_VISIBLE;
    NevaGpuInfoV1 info = {
        .magic = NEVA_GPU_INFO_MAGIC,
        .version = NEVA_DISPLAY_SERVICE_ABI_VERSION,
        .size = sizeof(info),
        .virgl_3d = dev->virgl_3d ? 1U : 0U,
        .num_capsets = dev->num_capsets,
        .supported_capset_mask = dev->supported_capset_mask,
        .cmd_vmo_bytes = VGPU_3D_CMD_VMO_BYTES,
        .max_resource_bytes = VGPU_3D_MAX_RESOURCE_BYTES,
        .flags = flags,
    };
    memcpy((void*)(uintptr_t)call->arg0, &info, sizeof(info));
    return NEVA_STATUS_OK;
}

static NevaStatus handle_get_capset(VirtioGpuDevice* dev,
                                    const NevaServiceInvocation* call) {
    if (call->payload_length != sizeof(NevaGpuCapsetV1)) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    NevaGpuCapsetV1* req = (NevaGpuCapsetV1*)(uintptr_t)call->arg0;
    if (req->magic != NEVA_GPU_CAPSET_MAGIC
        || req->version != NEVA_DISPLAY_SERVICE_ABI_VERSION
        || req->size != sizeof(*req)
        || req->data_length > NEVA_GPU_CAPSET_DATA_MAX) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }

    const GpuCapsetDesc* desc = NULL;
    for (uint32_t i = 0; i < VGPU_3D_MAX_CAPSETS; i++) {
        if (dev->capsets[i].valid && dev->capsets[i].capset_id == req->capset_id) {
            desc = &dev->capsets[i];
            break;
        }
    }
    if (!desc || desc->max_size == 0U) return NEVA_STATUS_NOT_FOUND;

    uint32_t query_len = desc->max_size;
    if (query_len > NEVA_GPU_CAPSET_DATA_MAX) {
        query_len = NEVA_GPU_CAPSET_DATA_MAX;
    }
    uint32_t wire_ver = req->capset_version;
    if (wire_ver > desc->max_version) wire_ver = desc->max_version;

    VirtioGpuGetCapset wire_req = {
        .header = { .type = VIRTIO_GPU_CMD_GET_CAPSET },
        .capset_id = req->capset_id,
        .capset_version = wire_ver,
    };
    VirtioGpuRespCapset wire_resp = {0};
    uint32_t resp_bytes = (uint32_t)sizeof(VirtioGpuCtrlHeader) + query_len;
    if (vgpu_send_ctrl_cmd_ext(dev, &wire_req, sizeof(wire_req), 0ULL, 0U,
                               &wire_resp, resp_bytes) < 0
        || wire_resp.header.type != VIRTIO_GPU_RESP_OK_CAPSET) {
        return NEVA_STATUS_IO;
    }

    uint32_t copy_len = req->data_length < query_len
        ? req->data_length : query_len;
    if (copy_len > 0U) {
        memcpy(req->data, wire_resp.capset_data, copy_len);
    }
    req->capset_version = wire_ver;
    req->data_length = query_len;
    return NEVA_STATUS_OK;
}

static NevaStatus handle_ctx_create(VirtioGpuDevice* dev,
                                    const NevaServiceInvocation* call,
                                    uint32_t* out_handle) {
    if (call->payload_length != sizeof(NevaGpuCtxCreateV1)) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    NevaGpuCtxCreateV1* req = (NevaGpuCtxCreateV1*)(uintptr_t)call->arg0;
    if (req->magic != NEVA_GPU_CTX_MAGIC
        || req->version != NEVA_DISPLAY_SERVICE_ABI_VERSION
        || req->size != sizeof(*req)
        || req->name_len > NEVA_GPU_CTX_NAME_MAX) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }

    int free_slot = -1;
    for (uint32_t i = 0; i < VGPU_3D_MAX_CONTEXTS; i++) {
        if (!dev->contexts[i].active) {
            free_slot = (int)i;
            break;
        }
    }
    if (free_slot < 0) return NEVA_STATUS_NO_MEMORY;

    uint32_t ctx_id = (uint32_t)(free_slot + 1);
    int64_t vmo_res = sys_vmo_create_anonymous(
        VGPU_3D_CMD_VMO_BYTES, VM_PROT_READ | VM_PROT_WRITE, 0);
    if (vmo_res <= 0 || vmo_res > UINT32_MAX) return NEVA_STATUS_NO_MEMORY;
    uint32_t cmd_vmo = (uint32_t)vmo_res;

    void* cmd_map = sys_mmap(NULL, VGPU_3D_CMD_VMO_BYTES,
                             VM_PROT_READ | VM_PROT_WRITE,
                             VM_MAP_SHARED | VM_MAP_DONTFORK, cmd_vmo, 0ULL);
    if (!cmd_map || cmd_map == NEVA_MAP_FAILED) {
        (void)sys_handle_close(cmd_vmo);
        return NEVA_STATUS_NO_MEMORY;
    }

    uint32_t nlen = req->name_len;
    char dbg[64];
    memset(dbg, 0, sizeof(dbg));
    if (nlen == 0U) {
        memcpy(dbg, "silt-virgl", 10U);
        nlen = 10U;
    } else {
        memcpy(dbg, req->name, nlen);
    }

    VirtioGpuCtxCreate wire = {
        .header = {
            .type = VIRTIO_GPU_CMD_CTX_CREATE,
            .ctx_id = ctx_id,
        },
        .nlen = nlen,
        .context_init = req->context_init,
    };
    memcpy(wire.debug_name, dbg, sizeof(dbg));

    VirtioGpuCtrlHeader resp = {0};
    if (vgpu_send_ctrl_cmd_ext(dev, &wire, sizeof(wire), 0ULL, 0U,
                               &resp, sizeof(resp)) < 0
        || resp.type != VIRTIO_GPU_RESP_OK_NODATA) {
        (void)sys_munmap(cmd_map, VGPU_3D_CMD_VMO_BYTES);
        (void)sys_handle_close(cmd_vmo);
        return NEVA_STATUS_IO;
    }

    uint32_t dup_vmo = sys_handle_dup(
        cmd_vmo,
        HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE
            | HANDLE_RIGHT_RPC | HANDLE_RIGHT_TRANSFER);
    if (!dup_vmo) {
        VirtioGpuCtxDestroy destroy = {
            .header = {
                .type = VIRTIO_GPU_CMD_CTX_DESTROY,
                .ctx_id = ctx_id,
            },
        };
        memset(&resp, 0, sizeof(resp));
        (void)vgpu_send_ctrl_cmd_ext(dev, &destroy, sizeof(destroy), 0ULL, 0U,
                                     &resp, sizeof(resp));
        (void)sys_munmap(cmd_map, VGPU_3D_CMD_VMO_BYTES);
        (void)sys_handle_close(cmd_vmo);
        return NEVA_STATUS_NO_MEMORY;
    }

    dev->contexts[free_slot] = (Gpu3DContext){
        .active = 1U,
        .owner_pid = call->caller_pid,
        .ctx_id = ctx_id,
        .cmd_vmo = cmd_vmo,
        .cmd_cpu = (uint8_t*)cmd_map,
    };
    req->ctx_id = ctx_id;
    req->cmd_vmo_bytes = VGPU_3D_CMD_VMO_BYTES;
    *out_handle = dup_vmo;
    return NEVA_STATUS_OK;
}

static NevaStatus handle_ctx_destroy(VirtioGpuDevice* dev,
                                     const NevaServiceInvocation* call) {
    if (call->payload_length != sizeof(NevaGpuCtxDestroyV1)) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    const NevaGpuCtxDestroyV1* req =
        (const NevaGpuCtxDestroyV1*)(uintptr_t)call->arg0;
    if (req->magic != NEVA_GPU_CTX_DESTROY_MAGIC
        || req->version != NEVA_DISPLAY_SERVICE_ABI_VERSION
        || req->size != sizeof(*req)) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    NevaStatus ctx_status = NEVA_STATUS_OK;
    Gpu3DContext* ctx = find_ctx_owned(dev, req->ctx_id, call->caller_pid,
                                       &ctx_status);
    if (!ctx) return ctx_status;

    for (uint32_t i = 0; i < VGPU_3D_MAX_RESOURCES; i++) {
        if (dev->resources[i].active && dev->resources[i].ctx_id == ctx->ctx_id) {
            destroy_resource_entry(dev, &dev->resources[i]);
        }
    }

    VirtioGpuCtxDestroy wire = {
        .header = {
            .type = VIRTIO_GPU_CMD_CTX_DESTROY,
            .ctx_id = ctx->ctx_id,
        },
    };
    VirtioGpuCtrlHeader resp = {0};
    (void)vgpu_send_ctrl_cmd_ext(dev, &wire, sizeof(wire), 0ULL, 0U,
                                 &resp, sizeof(resp));

    if (ctx->cmd_cpu) {
        (void)sys_munmap(ctx->cmd_cpu, VGPU_3D_CMD_VMO_BYTES);
    }
    if (ctx->cmd_vmo) {
        (void)sys_handle_close(ctx->cmd_vmo);
    }
    memset(ctx, 0, sizeof(*ctx));
    return NEVA_STATUS_OK;
}

static NevaStatus handle_resource_create_3d(VirtioGpuDevice* dev,
                                            const NevaServiceInvocation* call) {
    if (call->payload_length != sizeof(NevaGpuResourceCreate3DV1)) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    NevaGpuResourceCreate3DV1* req =
        (NevaGpuResourceCreate3DV1*)(uintptr_t)call->arg0;
    if (req->magic != NEVA_GPU_RES_CREATE_MAGIC
        || req->version != NEVA_DISPLAY_SERVICE_ABI_VERSION
        || req->size != sizeof(*req)) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    NevaStatus ctx_status = NEVA_STATUS_OK;
    if (!find_ctx_owned(dev, req->ctx_id, call->caller_pid, &ctx_status)) {
        return ctx_status;
    }

    int res_slot = -1;
    for (uint32_t i = 0; i < VGPU_3D_MAX_RESOURCES; i++) {
        if (!dev->resources[i].active) {
            res_slot = (int)i;
            break;
        }
    }
    if (res_slot < 0) return NEVA_STATUS_NO_MEMORY;

    uint64_t raw_size = req->byte_size;
    if (raw_size == 0ULL) {
        uint64_t w = req->width ? req->width : 1U;
        uint64_t h = req->height ? req->height : 1U;
        uint64_t d = req->depth ? req->depth : 1U;
        uint64_t tmp = 0ULL;
        if (__builtin_mul_overflow(w, h, &tmp)
            || __builtin_mul_overflow(tmp, d, &tmp)
            || __builtin_mul_overflow(tmp, 4ULL, &raw_size)) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
    }
    if (raw_size > VGPU_3D_MAX_RESOURCE_BYTES || req->width > UINT32_MAX / 4U) {
        return NEVA_STATUS_NO_MEMORY;
    }
    uint32_t alloc_bytes = align_page_u32((uint32_t)raw_size);
    if (alloc_bytes < VGPU_3D_PAGE_BYTES) alloc_bytes = VGPU_3D_PAGE_BYTES;
    uint32_t npages = alloc_bytes / VGPU_3D_PAGE_BYTES;

    uint32_t res_id = alloc_next_res_id(dev);
    if (res_id == 0U) return NEVA_STATUS_NO_MEMORY;

    Gpu3DExtent extents[VGPU_3D_MAX_RESOURCE_EXTENTS] = {0};
    uint32_t extent_count = 0U;
    if (alloc_resource_pages(dev, npages, extents, &extent_count) < 0) {
        return NEVA_STATUS_NO_MEMORY;
    }

    VirtioGpuResourceCreate3D create3d = {
        .header = {
            .type = VIRTIO_GPU_CMD_RESOURCE_CREATE_3D,
            .ctx_id = req->ctx_id,
        },
        .resource_id = res_id,
        .target = req->target,
        .format = req->format,
        .bind = req->bind,
        .width = req->width,
        .height = req->height,
        .depth = req->depth,
        .array_size = req->array_size,
        .last_level = req->last_level,
        .nr_samples = req->nr_samples,
        .flags = req->flags,
    };
    VirtioGpuCtrlHeader resp = {0};
    if (vgpu_send_ctrl_cmd_ext(dev, &create3d, sizeof(create3d), 0ULL, 0U,
                               &resp, sizeof(resp)) < 0
        || resp.type != VIRTIO_GPU_RESP_OK_NODATA) {
        slab_free_extents(dev, extents, extent_count);
        return NEVA_STATUS_IO;
    }

    struct {
        VirtioGpuResourceAttachBacking hdr;
        VirtioGpuMemEntry entries[VGPU_3D_MAX_RESOURCE_EXTENTS];
    } attach = {
        .hdr = {
            .header = {
                .type = VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING,
                .ctx_id = req->ctx_id,
            },
            .resource_id = res_id,
            .nr_entries = extent_count,
        },
    };
    for (uint32_t i = 0; i < extent_count; i++) {
        attach.entries[i] = (VirtioGpuMemEntry){
            .addr = dev->slabs[extents[i].slab_idx].dma.device_address
                + (uint64_t)extents[i].start_page * VGPU_3D_PAGE_BYTES,
            .length = (uint32_t)extents[i].page_count * VGPU_3D_PAGE_BYTES,
        };
    }
    uint32_t attach_len = (uint32_t)(
        sizeof(attach.hdr) + extent_count * sizeof(VirtioGpuMemEntry));
    memset(&resp, 0, sizeof(resp));
    if (vgpu_send_ctrl_cmd_ext(dev, &attach, attach_len, 0ULL, 0U,
                               &resp, sizeof(resp)) < 0
        || resp.type != VIRTIO_GPU_RESP_OK_NODATA) {
        VirtioGpuResourceUnref unref = {
            .header = { .type = VIRTIO_GPU_CMD_RESOURCE_UNREF, .ctx_id = req->ctx_id },
            .resource_id = res_id,
        };
        memset(&resp, 0, sizeof(resp));
        (void)vgpu_send_ctrl_cmd_ext(dev, &unref, sizeof(unref), 0ULL, 0U,
                                     &resp, sizeof(resp));
        slab_free_extents(dev, extents, extent_count);
        return NEVA_STATUS_IO;
    }

    VirtioGpuCtxResource attach_ctx = {
        .header = {
            .type = VIRTIO_GPU_CMD_CTX_ATTACH_RESOURCE,
            .ctx_id = req->ctx_id,
        },
        .resource_id = res_id,
    };
    memset(&resp, 0, sizeof(resp));
    if (vgpu_send_ctrl_cmd_ext(dev, &attach_ctx, sizeof(attach_ctx), 0ULL, 0U,
                               &resp, sizeof(resp)) < 0
        || resp.type != VIRTIO_GPU_RESP_OK_NODATA) {
        VirtioGpuResourceDetachBacking detach_bak = {
            .header = { .type = VIRTIO_GPU_CMD_RESOURCE_DETACH_BACKING, .ctx_id = req->ctx_id },
            .resource_id = res_id,
        };
        VirtioGpuResourceUnref unref = {
            .header = { .type = VIRTIO_GPU_CMD_RESOURCE_UNREF, .ctx_id = req->ctx_id },
            .resource_id = res_id,
        };
        memset(&resp, 0, sizeof(resp));
        (void)vgpu_send_ctrl_cmd_ext(dev, &detach_bak, sizeof(detach_bak),
                                     0ULL, 0U, &resp, sizeof(resp));
        memset(&resp, 0, sizeof(resp));
        (void)vgpu_send_ctrl_cmd_ext(dev, &unref, sizeof(unref),
                                     0ULL, 0U, &resp, sizeof(resp));
        slab_free_extents(dev, extents, extent_count);
        return NEVA_STATUS_IO;
    }

    uint32_t stride = req->width * 4U;
    Gpu3DResource* res = &dev->resources[res_slot];
    *res = (Gpu3DResource){
        .active = 1U,
        .owner_pid = call->caller_pid,
        .res_id = res_id,
        .ctx_id = req->ctx_id,
        .byte_size = alloc_bytes,
        .stride = stride,
        .extent_count = extent_count,
    };
    memcpy(res->extents, extents, extent_count * sizeof(extents[0]));

    req->res_id = res_id;
    req->stride = stride;
    req->allocated_bytes = alloc_bytes;
    return NEVA_STATUS_OK;
}

static int hostmem_alloc_pages(VirtioGpuDevice* dev, uint32_t npages,
                               uint32_t* start_out) {
    if (!dev->hostmem_ready || npages == 0U
        || npages > dev->hostmem_total_pages) {
        return -1;
    }
    hostmem_reclaim_quarantined(dev);
    uint32_t run_start = 0U;
    uint32_t run_len = 0U;
    for (uint32_t p = 0U; p < dev->hostmem_total_pages; p++) {
        uint64_t word = dev->hostmem_used_bits[p / 64U];
        if ((word & (1ULL << (p % 64U))) == 0ULL) {
            if (run_len == 0U) run_start = p;
            run_len++;
            if (run_len == npages) {
                for (uint32_t k = 0U; k < npages; k++) {
                    uint32_t idx = run_start + k;
                    dev->hostmem_used_bits[idx / 64U] |= (1ULL << (idx % 64U));
                }
                *start_out = run_start;
                return 0;
            }
        } else {
            run_len = 0U;
        }
    }
    return -1;
}

static void hostmem_free_pages(VirtioGpuDevice* dev, uint32_t start,
                               uint32_t npages) {
    for (uint32_t k = 0U; k < npages; k++) {
        uint32_t idx = start + k;
        if (idx < dev->hostmem_total_pages) {
            dev->hostmem_used_bits[idx / 64U] &= ~(1ULL << (idx % 64U));
        }
    }
}

static NevaStatus handle_resource_create_blob(VirtioGpuDevice* dev,
                                              const NevaServiceInvocation* call,
                                              uint32_t* out_handle) {
    if (!dev->blob_supported) return NEVA_STATUS_NOT_SUPPORTED;
    if (call->payload_length != sizeof(NevaGpuResourceCreateBlobV1)) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    NevaGpuResourceCreateBlobV1* req =
        (NevaGpuResourceCreateBlobV1*)(uintptr_t)call->arg0;
    if (req->magic != NEVA_GPU_BLOB_CREATE_MAGIC
        || req->version != NEVA_DISPLAY_SERVICE_ABI_VERSION
        || req->size != sizeof(*req)
        || req->blob_mem != VIRTIO_GPU_BLOB_MEM_HOST3D
        || req->byte_size == 0ULL
        || req->byte_size > (64ULL * 1024ULL * 1024ULL)) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    NevaStatus ctx_status = NEVA_STATUS_OK;
    if (!find_ctx_owned(dev, req->ctx_id, call->caller_pid, &ctx_status)) {
        return ctx_status;
    }

    int res_slot = -1;
    for (uint32_t i = 0U; i < VGPU_3D_MAX_RESOURCES; i++) {
        if (!dev->resources[i].active) {
            res_slot = (int)i;
            break;
        }
    }
    if (res_slot < 0) return NEVA_STATUS_NO_MEMORY;

    uint32_t alloc_bytes = align_page_u32((uint32_t)req->byte_size);
    if (alloc_bytes < VGPU_3D_PAGE_BYTES) alloc_bytes = VGPU_3D_PAGE_BYTES;
    uint32_t npages = alloc_bytes / VGPU_3D_PAGE_BYTES;

    uint32_t res_id = alloc_next_res_id(dev);
    if (res_id == 0U) return NEVA_STATUS_NO_MEMORY;

    VirtioGpuResourceCreateBlob create_blob = {
        .header = {
            .type = VIRTIO_GPU_CMD_RESOURCE_CREATE_BLOB,
            .ctx_id = req->ctx_id,
        },
        .resource_id = res_id,
        .blob_mem = req->blob_mem,
        .blob_flags = req->blob_flags,
        .nr_entries = 0U,
        .blob_id = req->blob_id,
        .size = alloc_bytes,
    };
    VirtioGpuCtrlHeader resp = {0};
    if (vgpu_send_ctrl_cmd_ext(dev, &create_blob, sizeof(create_blob),
                               0ULL, 0U, &resp, sizeof(resp)) < 0
        || resp.type != VIRTIO_GPU_RESP_OK_NODATA) {
        return NEVA_STATUS_IO;
    }

    VirtioGpuCtxResource attach_ctx = {
        .header = {
            .type = VIRTIO_GPU_CMD_CTX_ATTACH_RESOURCE,
            .ctx_id = req->ctx_id,
        },
        .resource_id = res_id,
    };
    memset(&resp, 0, sizeof(resp));
    if (vgpu_send_ctrl_cmd_ext(dev, &attach_ctx, sizeof(attach_ctx), 0ULL, 0U,
                               &resp, sizeof(resp)) < 0
        || resp.type != VIRTIO_GPU_RESP_OK_NODATA) {
        VirtioGpuResourceUnref unref = {
            .header = { .type = VIRTIO_GPU_CMD_RESOURCE_UNREF, .ctx_id = req->ctx_id },
            .resource_id = res_id,
        };
        memset(&resp, 0, sizeof(resp));
        (void)vgpu_send_ctrl_cmd_ext(
            dev, &unref, sizeof(unref), 0ULL, 0U, &resp, sizeof(resp));
        return NEVA_STATUS_IO;
    }

    int mapped = 0;
    uint32_t hm_start = 0U;
    uint32_t map_info = 0U;
    uint32_t vmo_handle = NEVA_INVALID_HANDLE;
    uint32_t retained_vmo = NEVA_INVALID_HANDLE;

    if ((req->blob_flags & VIRTIO_GPU_BLOB_FLAG_USE_MAPPABLE) != 0U) {
        if (hostmem_alloc_pages(dev, npages, &hm_start) < 0) {
            VirtioGpuCtxResource detach_ctx = {
                .header = { .type = VIRTIO_GPU_CMD_CTX_DETACH_RESOURCE, .ctx_id = req->ctx_id },
                .resource_id = res_id,
            };
            VirtioGpuResourceUnref unref = {
                .header = { .type = VIRTIO_GPU_CMD_RESOURCE_UNREF, .ctx_id = req->ctx_id },
                .resource_id = res_id,
            };
            (void)vgpu_send_ctrl_cmd_ext(dev, &detach_ctx, sizeof(detach_ctx), 0ULL, 0U, &resp, sizeof(resp));
            (void)vgpu_send_ctrl_cmd_ext(dev, &unref, sizeof(unref), 0ULL, 0U, &resp, sizeof(resp));
            return NEVA_STATUS_NO_MEMORY;
        }
        uint64_t hm_off = (uint64_t)hm_start * VGPU_3D_PAGE_BYTES;
        VirtioGpuResourceMapBlob map_blob = {
            .header = {
                .type = VIRTIO_GPU_CMD_RESOURCE_MAP_BLOB,
                .ctx_id = req->ctx_id,
            },
            .resource_id = res_id,
            .offset = hm_off,
        };
        VirtioGpuRespMapInfo map_resp = {0};
        if (vgpu_send_ctrl_cmd_ext(dev, &map_blob, sizeof(map_blob), 0ULL, 0U,
                                   &map_resp, sizeof(map_resp)) < 0
            || map_resp.header.type != VIRTIO_GPU_RESP_OK_MAP_INFO) {
            hostmem_free_pages(dev, hm_start, npages);
            VirtioGpuCtxResource detach_ctx = {
                .header = { .type = VIRTIO_GPU_CMD_CTX_DETACH_RESOURCE, .ctx_id = req->ctx_id },
                .resource_id = res_id,
            };
            VirtioGpuResourceUnref unref = {
                .header = { .type = VIRTIO_GPU_CMD_RESOURCE_UNREF, .ctx_id = req->ctx_id },
                .resource_id = res_id,
            };
            (void)vgpu_send_ctrl_cmd_ext(dev, &detach_ctx, sizeof(detach_ctx), 0ULL, 0U, &resp, sizeof(resp));
            (void)vgpu_send_ctrl_cmd_ext(dev, &unref, sizeof(unref), 0ULL, 0U, &resp, sizeof(resp));
            return NEVA_STATUS_IO;
        }
        map_info = map_resp.map_info;

        NevaMmioMapV1 vmo_req = {
            .magic = NEVA_MMIO_MAP_MAGIC,
            .version = NEVA_DEVICE_ABI_VERSION,
            .size = sizeof(vmo_req),
            .offset = hm_off,
            .length = alloc_bytes,
            .flags = NEVA_MMIO_FLAGS_MASK,
        };
        int64_t created = (int64_t)sys_rpc(
            dev->hostmem_handle, MMIO_RPC_CREATE_VMO,
            (uint64_t)(uintptr_t)&vmo_req, sizeof(vmo_req));
        if (created <= 0 || created > UINT32_MAX) {
            VirtioGpuResourceUnmapBlob unmap = {
                .header = { .type = VIRTIO_GPU_CMD_RESOURCE_UNMAP_BLOB, .ctx_id = req->ctx_id },
                .resource_id = res_id,
            };
            (void)vgpu_send_ctrl_cmd_ext(dev, &unmap, sizeof(unmap), 0ULL, 0U, &resp, sizeof(resp));
            hostmem_free_pages(dev, hm_start, npages);
            VirtioGpuCtxResource detach_ctx = {
                .header = { .type = VIRTIO_GPU_CMD_CTX_DETACH_RESOURCE, .ctx_id = req->ctx_id },
                .resource_id = res_id,
            };
            VirtioGpuResourceUnref unref = {
                .header = { .type = VIRTIO_GPU_CMD_RESOURCE_UNREF, .ctx_id = req->ctx_id },
                .resource_id = res_id,
            };
            (void)vgpu_send_ctrl_cmd_ext(dev, &detach_ctx, sizeof(detach_ctx), 0ULL, 0U, &resp, sizeof(resp));
            (void)vgpu_send_ctrl_cmd_ext(dev, &unref, sizeof(unref), 0ULL, 0U, &resp, sizeof(resp));
            return NEVA_STATUS_NO_MEMORY;
        }
        retained_vmo = (uint32_t)created;
        vmo_handle = sys_handle_dup(
            retained_vmo,
            HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE
                | HANDLE_RIGHT_RPC | HANDLE_RIGHT_TRANSFER);
        if (!vmo_handle) {
            (void)sys_handle_close(retained_vmo);
            VirtioGpuResourceUnmapBlob unmap = {
                .header = { .type = VIRTIO_GPU_CMD_RESOURCE_UNMAP_BLOB, .ctx_id = req->ctx_id },
                .resource_id = res_id,
            };
            (void)vgpu_send_ctrl_cmd_ext(dev, &unmap, sizeof(unmap), 0ULL, 0U, &resp, sizeof(resp));
            hostmem_free_pages(dev, hm_start, npages);
            VirtioGpuCtxResource detach_ctx = {
                .header = { .type = VIRTIO_GPU_CMD_CTX_DETACH_RESOURCE, .ctx_id = req->ctx_id },
                .resource_id = res_id,
            };
            VirtioGpuResourceUnref unref = {
                .header = { .type = VIRTIO_GPU_CMD_RESOURCE_UNREF, .ctx_id = req->ctx_id },
                .resource_id = res_id,
            };
            (void)vgpu_send_ctrl_cmd_ext(dev, &detach_ctx, sizeof(detach_ctx), 0ULL, 0U, &resp, sizeof(resp));
            (void)vgpu_send_ctrl_cmd_ext(dev, &unref, sizeof(unref), 0ULL, 0U, &resp, sizeof(resp));
            return NEVA_STATUS_NO_MEMORY;
        }
        mapped = 1;
    }

    dev->resources[res_slot] = (Gpu3DResource){
        .active = 1U,
        .is_blob = 1U,
        .blob_mapped = mapped ? 1U : 0U,
        .owner_pid = call->caller_pid,
        .res_id = res_id,
        .ctx_id = req->ctx_id,
        .byte_size = alloc_bytes,
        .blob_mem = req->blob_mem,
        .hostmem_start_page = hm_start,
        .hostmem_page_count = mapped ? npages : 0U,
        .hostmem_vmo = retained_vmo,
    };
    req->res_id = res_id;
    req->allocated_bytes = alloc_bytes;
    req->map_info = map_info;
    *out_handle = vmo_handle;
    return NEVA_STATUS_OK;
}

static NevaStatus handle_resource_op(VirtioGpuDevice* dev,
                                     const NevaServiceInvocation* call,
                                     int unref) {
    if (call->payload_length != sizeof(NevaGpuResourceOpV1)) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    NevaGpuResourceOpV1* req = (NevaGpuResourceOpV1*)(uintptr_t)call->arg0;
    if (req->magic != NEVA_GPU_RES_OP_MAGIC
        || req->version != NEVA_DISPLAY_SERVICE_ABI_VERSION
        || req->size != sizeof(*req)) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    NevaStatus res_status = NEVA_STATUS_OK;
    Gpu3DResource* res = find_res_owned(dev, req->ctx_id, req->res_id,
                                        call->caller_pid, &res_status);
    if (!res) return res_status;
    if (res->is_blob && !unref) return NEVA_STATUS_INVALID_ARGUMENT;

    if (unref) {
        destroy_resource_entry(dev, res);
    } else {
        req->stride = res->stride;
        req->byte_size = res->byte_size;
    }
    return NEVA_STATUS_OK;
}

static NevaStatus map_transient_vmo(uint32_t vmo, uint32_t data_offset,
                                    uint32_t data_length, VmProt prot,
                                    void** map_base_out, size_t* map_len_out,
                                    uint8_t** ptr_out) {
    if (!vmo || data_length == 0U) return NEVA_STATUS_BAD_HANDLE;
    uint32_t page_off = data_offset & ~(VGPU_3D_PAGE_BYTES - 1U);
    uint32_t delta = data_offset - page_off;
    uint32_t span = delta + data_length;
    if (span < data_length) return NEVA_STATUS_INVALID_ARGUMENT;
    size_t map_len = align_page_u32(span);
    void* mapped = sys_mmap(NULL, map_len, prot,
                            VM_MAP_SHARED | VM_MAP_DONTFORK, vmo, page_off);
    if (!mapped || mapped == NEVA_MAP_FAILED) return NEVA_STATUS_NO_MEMORY;
    *map_base_out = mapped;
    *map_len_out = map_len;
    *ptr_out = (uint8_t*)mapped + delta;
    return NEVA_STATUS_OK;
}

static NevaStatus handle_transfer_3d(VirtioGpuDevice* dev,
                                     const NevaServiceInvocation* call,
                                     int from_host) {
    if (call->payload_length != sizeof(NevaGpuTransfer3DV1)) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    const NevaGpuTransfer3DV1* req =
        (const NevaGpuTransfer3DV1*)(uintptr_t)call->arg0;
    if (req->magic != NEVA_GPU_TRANSFER_MAGIC
        || req->version != NEVA_DISPLAY_SERVICE_ABI_VERSION
        || req->size != sizeof(*req)) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    NevaStatus ctx_status = NEVA_STATUS_OK;
    Gpu3DContext* ctx = find_ctx_owned(dev, req->ctx_id, call->caller_pid,
                                       &ctx_status);
    if (!ctx) return ctx_status;
    NevaStatus res_status = NEVA_STATUS_OK;
    Gpu3DResource* res = find_res_owned(dev, req->ctx_id, req->res_id,
                                        call->caller_pid, &res_status);
    if (!res) return res_status;
    if (res->is_blob) return NEVA_STATUS_INVALID_ARGUMENT;

    if (req->data_length > res->byte_size
        || req->data_offset > res->byte_size - req->data_length) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }

    int use_vmo = (req->flags & NEVA_GPU_XFER_FLAG_USE_VMO_HANDLE) != 0U;
    void* map_base = NULL;
    size_t map_len = 0U;
    uint8_t* client_ptr = NULL;

    if (req->data_length > 0U) {
        if (use_vmo) {
            NevaStatus st = map_transient_vmo(
                call->handle, req->data_offset, req->data_length,
                from_host ? (VM_PROT_READ | VM_PROT_WRITE) : VM_PROT_READ,
                &map_base, &map_len, &client_ptr);
            if (st != NEVA_STATUS_OK) return st;
        } else {
            if (req->data_length > VGPU_3D_CMD_VMO_BYTES || !ctx->cmd_cpu) {
                return NEVA_STATUS_INVALID_ARGUMENT;
            }
            client_ptr = ctx->cmd_cpu;
        }
    }

    if (!from_host && req->data_length > 0U) {
        if (copy_resource_backing(dev, res, req->data_offset, client_ptr,
                                  req->data_length, 0) < 0) {
            if (map_base) (void)sys_munmap(map_base, map_len);
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
    }

    uint64_t fence_id = ++dev->next_fence_id;
    VirtioGpuTransferHost3D wire = {
        .header = {
            .type = from_host ? VIRTIO_GPU_CMD_TRANSFER_FROM_HOST_3D
                              : VIRTIO_GPU_CMD_TRANSFER_TO_HOST_3D,
            .flags = VIRTIO_GPU_FLAG_FENCE,
            .fence_id = fence_id,
            .ctx_id = req->ctx_id,
        },
        .box = {
            .x = req->x,
            .y = req->y,
            .z = req->z,
            .w = req->width,
            .h = req->height,
            .d = req->depth,
        },
        .offset = req->offset,
        .resource_id = req->res_id,
        .level = req->level,
        .stride = req->stride,
        .layer_stride = req->layer_stride,
    };
    VirtioGpuCtrlHeader resp = {0};
    if (vgpu_send_ctrl_cmd_ext(dev, &wire, sizeof(wire), 0ULL, 0U,
                               &resp, sizeof(resp)) < 0
        || resp.type != VIRTIO_GPU_RESP_OK_NODATA) {
        if (map_base) (void)sys_munmap(map_base, map_len);
        return NEVA_STATUS_IO;
    }
    dev->completed_fence_id = fence_id;

    if (from_host && req->data_length > 0U) {
        if (copy_resource_backing(dev, res, req->data_offset, client_ptr,
                                  req->data_length, 1) < 0) {
            if (map_base) (void)sys_munmap(map_base, map_len);
            return NEVA_STATUS_IO;
        }
    }
    if (map_base) (void)sys_munmap(map_base, map_len);
    return NEVA_STATUS_OK;
}

static NevaStatus handle_submit_3d(VirtioGpuDevice* dev,
                                   const NevaServiceInvocation* call) {
    if (call->payload_length != sizeof(NevaGpuSubmit3DV1)) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    NevaGpuSubmit3DV1* req = (NevaGpuSubmit3DV1*)(uintptr_t)call->arg0;
    if (req->magic != NEVA_GPU_SUBMIT_MAGIC
        || req->version != NEVA_DISPLAY_SERVICE_ABI_VERSION
        || req->size != sizeof(*req)
        || req->cmd_bytes == 0U || (req->cmd_bytes & 3U) != 0U
        || req->cmd_offset > VGPU_3D_CMD_VMO_BYTES
        || req->cmd_bytes > VGPU_3D_CMD_VMO_BYTES - req->cmd_offset) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    NevaStatus ctx_status = NEVA_STATUS_OK;
    Gpu3DContext* ctx = find_ctx_owned(dev, req->ctx_id, call->caller_pid,
                                       &ctx_status);
    if (!ctx) return ctx_status;
    if (!ctx->cmd_cpu) return NEVA_STATUS_NOT_FOUND;

    if (!dev->submit_dma.handle
        && vgpu_alloc_dma_chunk(dev, VGPU_3D_CMD_VMO_BYTES,
                                &dev->submit_dma) < 0) {
        return NEVA_STATUS_NO_MEMORY;
    }

    uint64_t fence_id = ++dev->next_fence_id;
    uint32_t wire_flags = VIRTIO_GPU_FLAG_FENCE;
    uint8_t ring_idx = 0U;
    if ((req->flags & NEVA_GPU_SUBMIT_FLAG_RING_IDX) != 0U) {
        wire_flags |= VIRTIO_GPU_FLAG_INFO_RING_IDX;
        ring_idx = (uint8_t)((req->flags >> NEVA_GPU_SUBMIT_RING_IDX_SHIFT)
                             & NEVA_GPU_SUBMIT_RING_IDX_MASK);
    }
    VirtioGpuCmdSubmit wire = {
        .header = {
            .type = VIRTIO_GPU_CMD_SUBMIT_3D,
            .flags = wire_flags,
            .fence_id = fence_id,
            .ctx_id = req->ctx_id,
            .ring_idx = ring_idx,
        },
        .size = req->cmd_bytes,
    };

    // Pipeline commands up to 128 KiB asynchronously across 4 DMA slices so
    // submit returns immediately and handle_wait() awaits actual host fences.
    if (req->cmd_bytes <= VGPU_3D_ASYNC_SLICE_BYTES) {
        int slot = vgpu_alloc_async_slot(dev);
        if (slot < 0) return NEVA_STATUS_IO;
        uint32_t slice_off = (uint32_t)slot * VGPU_3D_ASYNC_SLICE_BYTES;
        memcpy(dev->submit_dma.cpu + slice_off,
               ctx->cmd_cpu + req->cmd_offset, req->cmd_bytes);
        vgpu_sync_dma_chunk(&dev->submit_dma, slice_off, req->cmd_bytes, 0);
        if (vgpu_submit_ctrl_cmd_async(
                dev, (uint32_t)slot, &wire, sizeof(wire),
                dev->submit_dma.device_address + slice_off, req->cmd_bytes,
                req->ctx_id, call->caller_pid, fence_id) < 0) {
            return NEVA_STATUS_IO;
        }
        ctx->last_fence_id = fence_id;
        req->fence_id = fence_id;
        return NEVA_STATUS_OK;
    }

    if (dev->async_inflight > 0U && vgpu_wait_fence(dev, UINT64_MAX) < 0) {
        return NEVA_STATUS_IO;
    }
    memcpy(dev->submit_dma.cpu, ctx->cmd_cpu + req->cmd_offset, req->cmd_bytes);
    vgpu_sync_dma_chunk(&dev->submit_dma, 0U, req->cmd_bytes, 0);
    VirtioGpuCtrlHeader resp = {0};
    if (vgpu_send_ctrl_cmd_ext(dev, &wire, sizeof(wire),
                               dev->submit_dma.device_address, req->cmd_bytes,
                               &resp, sizeof(resp)) < 0
        || resp.type != VIRTIO_GPU_RESP_OK_NODATA) {
        return NEVA_STATUS_IO;
    }
    dev->completed_fence_id = fence_id;
    ctx->last_fence_id = fence_id;
    req->fence_id = fence_id;
    return NEVA_STATUS_OK;
}

static NevaStatus handle_wait(VirtioGpuDevice* dev,
                              const NevaServiceInvocation* call) {
    if (call->payload_length != sizeof(NevaGpuWaitV1)) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    const NevaGpuWaitV1* req = (const NevaGpuWaitV1*)(uintptr_t)call->arg0;
    if (req->magic != NEVA_GPU_WAIT_MAGIC
        || req->version != NEVA_DISPLAY_SERVICE_ABI_VERSION
        || req->size != sizeof(*req)) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    NevaStatus ctx_status = NEVA_STATUS_OK;
    Gpu3DContext* ctx = find_ctx_owned(dev, req->ctx_id, call->caller_pid,
                                       &ctx_status);
    if (!ctx) return ctx_status;
    if (req->res_id != 0U) {
        NevaStatus res_status = NEVA_STATUS_OK;
        if (!find_res_owned(dev, req->ctx_id, req->res_id,
                            call->caller_pid, &res_status)) {
            return res_status;
        }
    }
    vgpu_poll_ctrl_completions(dev);
    uint64_t target_fence = req->fence_id != 0ULL
        ? req->fence_id : ctx->last_fence_id;
    if (target_fence == 0ULL || dev->async_inflight == 0ULL) {
        return NEVA_STATUS_OK;
    }
    int pending = 0;
    for (uint32_t s = 0U; s < VGPU_CTRL_ASYNC_SLOTS; s++) {
        if (dev->async_fences[s].active
            && dev->async_fences[s].fence_id <= target_fence) {
            pending = 1;
            break;
        }
    }
    if (!pending) return NEVA_STATUS_OK;
    if ((req->flags & NEVA_GPU_WAIT_FLAG_NONBLOCK) != 0U) {
        return NEVA_STATUS_WOULD_BLOCK;
    }
    return vgpu_wait_fence(dev, target_fence) == 0
        ? NEVA_STATUS_OK : NEVA_STATUS_IO;
}

NevaStatus vgpu_3d_serve_call(VirtioGpuDevice* dev,
                              const NevaServiceInvocation* call,
                              uint32_t* out_handle) {
    *out_handle = NEVA_INVALID_HANDLE;
    if (call->method == GPU_DRIVER_RPC_QUERY) {
        return handle_query(dev, call);
    }
    if (!dev->virgl_3d) return NEVA_STATUS_NOT_SUPPORTED;

    switch (call->method) {
        case GPU_DRIVER_RPC_GET_CAPSET:
            return handle_get_capset(dev, call);
        case GPU_DRIVER_RPC_CTX_CREATE:
            return handle_ctx_create(dev, call, out_handle);
        case GPU_DRIVER_RPC_CTX_DESTROY:
            return handle_ctx_destroy(dev, call);
        case GPU_DRIVER_RPC_RESOURCE_CREATE_3D:
            return handle_resource_create_3d(dev, call);
        case GPU_DRIVER_RPC_RESOURCE_UNREF:
            return handle_resource_op(dev, call, 1);
        case GPU_DRIVER_RPC_RESOURCE_INFO:
            return handle_resource_op(dev, call, 0);
        case GPU_DRIVER_RPC_TRANSFER_TO_HOST_3D:
            return handle_transfer_3d(dev, call, 0);
        case GPU_DRIVER_RPC_TRANSFER_FROM_HOST_3D:
            return handle_transfer_3d(dev, call, 1);
        case GPU_DRIVER_RPC_SUBMIT_3D:
            return handle_submit_3d(dev, call);
        case GPU_DRIVER_RPC_WAIT:
            return handle_wait(dev, call);
        case GPU_DRIVER_RPC_RESOURCE_CREATE_BLOB:
            return handle_resource_create_blob(dev, call, out_handle);
        default:
            return NEVA_STATUS_NOT_SUPPORTED;
    }
}
