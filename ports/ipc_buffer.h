#pragma once

#include <stddef.h>
#include <stdint.h>

struct NevaThread;

// Allocate/release the sender-owned bounce page used by IPC payloads.
uintptr_t ipc_buffer_allocate(void);
void ipc_buffer_release(uintptr_t paddr);

// Replace the per-thread receive window transactionally. Mapping ownership is
// separate from the sender's bounce-page ownership reference.
int ipc_window_map(struct NevaThread* receiver, uintptr_t paddr, uint32_t length);
int ipc_window_map_at(struct NevaThread* receiver, uintptr_t paddr,
                      uint32_t length, uintptr_t* vaddr_out);
uintptr_t ipc_window_vaddr(const struct NevaThread* receiver);
void ipc_window_unmap(struct NevaThread* receiver);

// Release all IPC pages and receive mappings owned by a process. Safe to call
// repeatedly during failed exec, exit, and deferred reaping.
void ipc_buffer_cleanup_thread(struct NevaThread* thread);

// Serialize the rendezvous check-and-block transition across CPUs.
uint64_t ipc_rendezvous_lock(void);
void ipc_rendezvous_release(void);
void ipc_rendezvous_unlock(uint64_t irq_state);
