#pragma once

#include <stddef.h>
#include <stdint.h>

struct NevaThread;

// Allocate/release the sender-owned bounce page used by IPC payloads.
uintptr_t ipc_buffer_allocate(void);
void ipc_buffer_release(uintptr_t paddr);

// Per-CPU cached bounce page allocator for unmapped ServiceCall payloads.
// Never map pages from ipc_bounce_allocate() directly into user page tables.
uintptr_t ipc_bounce_allocate(void);
void ipc_bounce_release(uintptr_t paddr);

// Replace the per-thread receive window transactionally. Mapping ownership is
// separate from the sender's bounce-page ownership reference.
int ipc_window_map(struct NevaThread* receiver, uintptr_t paddr, uint32_t length);
int ipc_window_map_at(struct NevaThread* receiver, uintptr_t paddr,
                      uint32_t length, uintptr_t* vaddr_out);
uintptr_t ipc_window_vaddr(const struct NevaThread* receiver);
void ipc_window_unmap(struct NevaThread* receiver);

// Persistent per-thread ServiceCall receive window (zero per-call TTBR0
// map/unmap or TLB shootdown on steady-state <= 4 KiB payloads).
int ipc_window_deliver_payload(struct NevaThread* receiver, const void* src,
                               uint32_t length, uintptr_t* vaddr_out);
void ipc_window_release_nonpersistent(struct NevaThread* receiver);
void ipc_window_clear_active_len(struct NevaThread* receiver);

// Release all IPC pages and receive mappings owned by a process. Safe to call
// repeatedly during failed exec, exit, and deferred reaping.
void ipc_buffer_cleanup_thread(struct NevaThread* thread);

// Serialize the rendezvous check-and-block transition across CPUs.
uint64_t ipc_rendezvous_lock(void);
void ipc_rendezvous_release(void);
void ipc_rendezvous_unlock(uint64_t irq_state);

// O(1) intrusive pending-sender queues for legacy IPC_CALL/IPC_RECV (NV-C13).
// Callers enqueue/pop under ipc_rendezvous_lock(); cleanup is leaf-locked and
// safe regardless of whether ipc_rendezvous_lock() is held.
void ipc_pending_enqueue_sync(struct NevaThread* receiver,
                              struct NevaThread* sender);
void ipc_pending_dequeue_sync(struct NevaThread* sender);
struct NevaThread* ipc_pending_pop_sync(struct NevaThread* receiver);

void ipc_pending_enqueue_async(struct NevaThread* receiver,
                               struct NevaThread* sender, int slot_idx);
void ipc_pending_dequeue_async(struct NevaThread* sender, int slot_idx);
struct NevaThread* ipc_pending_pop_async(struct NevaThread* receiver,
                                         int* out_slot);

void ipc_pending_cleanup_thread(struct NevaThread* thread);
