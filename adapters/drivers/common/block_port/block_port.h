#pragma once

#include "block_service.h"
#include "logical_device.h"
#include "service.h"

#include <stddef.h>
#include <stdint.h>

#ifdef NEVA_HOST_TEST
typedef struct {
    NevaStatus status;
    uint64_t invocation;
    uint32_t method;
    uint64_t arg0;
    uint64_t arg1;
    uint32_t payload_length;
    uint32_t handle;
    uint32_t second_handle;
    uint32_t caller_pid;
    uint32_t object_type;
    uint64_t interface_id;
    uint64_t object_id;
} NevaServiceInvocation;
#else
#include "libneva.h"
#endif

// Hardware-agnostic NEVABLK1 / NEVABLQ1 / NEVALDEV port server helper.
// Each block driver adapter implements NevaBlockHwOps and delegates
// shared-memory queue validation, conflict checks, and RPC dispatch here.

#define NEVA_BLOCK_PORT_QUEUE_MAX 4U
#define NEVA_BLOCK_PORT_DATA_BYTES 4096U
#define NEVA_BLOCK_PORT_DATA_BYTES_MAX (512U * 1024U)
#define NEVA_BLOCK_PORT_SECTORS_MAX 128U

typedef struct {
    uint64_t volume_id;
    uint64_t sector_count;
    uint32_t logical_block_size;
    uint32_t physical_block_size;
    uint32_t reset_generation;
    uint32_t volume_flags;
    uint64_t capabilities;
} NevaBlockHwInfo;

typedef struct {
    uint32_t opcode;
    uint32_t flags;
    uint64_t start_sector;
    uint32_t sector_count;
    uint8_t* data;
    uint32_t data_length;
    uint32_t status;
    uint32_t transferred_bytes;
} NevaBlockBatchItem;

typedef struct {
    int (*query_info)(void* ctx, NevaBlockHwInfo* out);
    int (*read_sector)(void* ctx, uint64_t sector, uint8_t* out_512);
    int (*write_sector)(void* ctx, uint64_t sector, const uint8_t* in_512);
    int (*flush)(void* ctx);
    int (*read_sectors)(void* ctx, uint64_t start_sector, uint32_t sector_count,
                        uint8_t* out);
    int (*write_sectors)(void* ctx, uint64_t start_sector,
                         uint32_t sector_count, const uint8_t* in);
    int (*discard)(void* ctx, uint64_t start_sector, uint64_t sector_count);
    int (*submit_batch)(void* ctx, NevaBlockBatchItem* items, uint32_t count);
} NevaBlockHwOps;

typedef struct {
    uint32_t (*handle_dup)(void* ctx, uint32_t handle, uint32_t rights);
    void (*handle_close)(void* ctx, uint32_t handle);
    void* (*shm_map)(void* ctx, uint32_t handle);
    void (*shm_unmap)(void* ctx, uint32_t handle);
    uint32_t (*mint_queue_remote)(void* ctx, uint32_t activation_port,
                                  uint64_t object_id, uint32_t methods);
    int (*process_alive)(void* ctx, uint32_t system_handle, uint32_t pid);
    void (*memory_barrier)(void* ctx);
    int (*shm_validate)(void* ctx, uint32_t handle, size_t required_bytes,
                        size_t* actual_bytes_out);
    void* ctx;
} NevaBlockPortRuntime;

typedef struct {
    uint8_t active;
    uint32_t ring_handle;
    uint32_t data_handle;
    uint32_t generation;
    uint32_t volume_generation;
    uint32_t flags;
    uint32_t queue_depth;
    uint32_t request_consumer;
    uint32_t completion_producer;
    uint32_t maximum_request_sectors;
    uint32_t data_bytes;
    size_t mapped_ring_bytes;
    size_t mapped_data_bytes;
    uint64_t object_id;
    uint64_t volume_id;
    uint32_t owner_pid;
    uint64_t sector_count;
    NevaBlockRingHeaderV1* ring;
    uint8_t* data;
} NevaBlockClientQueue;

typedef struct {
    const NevaBlockHwOps* hw_ops;
    void* hw_ctx;
    NevaBlockPortRuntime runtime;
    uint64_t logical_id;
    char logical_name[NEVA_LOGICAL_DEVICE_NAME_MAX];
    uint32_t activation_port;
    uint32_t system_handle;
    uint64_t next_queue_id;
    uint64_t reclaimed_queues;
    NevaBlockClientQueue queues[NEVA_BLOCK_PORT_QUEUE_MAX];
} NevaBlockPort;

void neva_block_port_init(NevaBlockPort* port, const NevaBlockHwOps* hw_ops,
                          void* hw_ctx, uint64_t logical_id,
                          const char* logical_name, uint32_t activation_port,
                          uint32_t system_handle,
                          const NevaBlockPortRuntime* runtime);

NevaStatus neva_block_port_serve_call(NevaBlockPort* port,
                                      const NevaServiceInvocation* call,
                                      uint32_t* reply_handle);

void neva_block_port_close_all(NevaBlockPort* port);

#ifndef NEVA_HOST_TEST
int neva_block_port_run_service(const NevaBlockHwOps* hw_ops, void* hw_ctx,
                                const char* logical_name);
#endif
