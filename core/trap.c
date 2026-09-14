#include "physical_access.h"
#include "handle.h"
#include "thread.h"
#include "console.h"
#include "debug.h"
#include "mmu.h"
#include "prng.h"
#include "pmm.h"
#include "irq.h"
#include "gic.h"
#include "signal.h"
#include "signal_runtime.h"
#include "arm64_fault.h"
#include "cpulocal.h"
#include "elf.h"
#include "fb.h"
#include "shm.h"
#include "user_access.h"
#include "vfs.h"
#include "process_image.h"
#include "timekeeping.h"
#include "ipc_buffer.h"
#include "ipc_endpoint.h"
#include "credential.h"
#include "process_authority.h"
#include "panic.h"
#include "neva_abi.h"
#include "sys_vm.h"
#include "vm_fault.h"
#include "vm_writeback.h"
#include "event.h"
#include "byte_stream.h"
#include "service_runtime.h"
#include "device_resource.h"
#include "vm_object.h"
#include "pager_object.h"
#include "frame_grant.h"
#include "pager_request.h"

#define SYSCALL_SERVICE_NAME_MAX 32
#define SYSCALL_ARGV_MAX 128

static int syscall_service_name_is_named(const char* name) {
    static const char expected[] = "named";
    if (!name) return 0;
    for (size_t index = 0; index < sizeof(expected); index++) {
        if (name[index] != expected[index]) return 0;
    }
    return 1;
}

// Forward declarations
extern void timer_rearm(void);
extern IConsole* g_console;
extern void* kmalloc(size_t size);
extern void kfree(void* ptr);
extern NevaObject* ipc_console_create(uint32_t server_pid);
extern uint64_t ipc_console_forward(NevaObject* obj, void* frame, NevaThread* caller);

static int copy_syscall_string(NevaThread* current, uintptr_t user_string,
                               char* kernel_string, size_t kernel_size) {
    if (!current || !current->address_space || user_string == 0) return -1;

    int length = copy_string_from_user(current->address_space, kernel_string,
                                       kernel_size, user_string);
    return (length > 0) ? length : -1;
}

static int copy_syscall_argv(NevaThread* current, uintptr_t user_argv,
                             size_t user_argv_len, char* kernel_argv,
                             size_t kernel_argv_size) {
    if (!kernel_argv || kernel_argv_size == 0) return -1;
    kernel_argv[0] = '\0';

    if (user_argv_len == 0) return 0;
    if (!current || !current->address_space || user_argv == 0
        || user_argv_len >= kernel_argv_size) {
        return -1;
    }
    if (copy_from_user(current->address_space, kernel_argv, user_argv,
                       user_argv_len) < 0) {
        return -1;
    }
    kernel_argv[user_argv_len] = '\0';
    return 0;
}

static void destroy_process_address_space(AddressSpace* as) {
    if (!as) return;
    if (mmu_destroy_address_space(as) == NEVA_STATUS_OK) {
        kfree(as);
    } else {
        LOG_ERROR0("VM: address space destruction deferred by a live pin\n");
    }
}

[[noreturn]] void handle_unhandled_trap(TrapFrame* frame) {
    uint64_t esr;
    uint64_t far;
    __asm__ volatile("mrs %0, esr_el1" : "=r"(esr));
    __asm__ volatile("mrs %0, far_el1" : "=r"(far));
    panic_from_trap("unhandled-exception", frame, esr, far);
}

uint64_t handle_sync_trap(TrapFrame* frame) {
    uint64_t esr;
    __asm__ volatile("mrs %0, esr_el1" : "=r"(esr));
    uint32_t exception_class = esr >> 26;

    // A data abort raised by an explicitly armed boundary access is an EFAULT,
    // not a kernel panic. Only current-EL data aborts are recoverable, and the
    // per-CPU target is cleared before returning to the assembly fixup label.
    if (exception_class == 0x25) {
        CpuLocal* cpu = cpulocal_get();
        uintptr_t fixup = cpu ? cpu->user_access_fixup : 0;
        if (fixup != 0) {
            cpu->user_access_fixup = 0;
            frame->elr_el1 = fixup;
            return (uint64_t)frame;
        }
    }

    // Detect EL1 faults — if the fault happened in kernel code (not user SVC),
    // trying to call scheduler_kill_current() would self-deadlock if g_sched_lock
    // is already held.  Panic with diagnostics instead.
    if (exception_class != 0x15) {
        uint64_t spsr = frame->spsr_el1;
        uint64_t el = spsr & 0xF;  // M[3:0]: 0=EL0t, 4=EL1t, 5=EL1h
        if (el == 4 || el == 5) {
            uint64_t far;
            __asm__ volatile("mrs %0, far_el1" : "=r"(far));
            panic_from_trap("el1-sync-fault", frame, esr, far);
        }
    }

    if (exception_class == 0x15) { // SVC
        uint64_t syscall_nr = frame->x[8];

        switch (syscall_nr) {
        case SYS_RPC: { // RPC
                NevaThread* current = scheduler_current_thread();
                uint32_t capability_rights = 0;
                NevaObject* obj = process_handle_acquire_rpc(
                    current, (neva_handle_t)frame->x[0],
                    (uint32_t)frame->x[1], &capability_rights);
                if (obj && obj->vtable->rpc) {
                    // Intercept IpcConsole — forward RPC as IPC to server
                    if (obj->type == NEVA_OBJECT_IPC_CONSOLE) {
                        // ipc_console_forward consumes this pinned reference
                        // before it can context-switch the caller.
                        return ipc_console_forward(obj, frame, current);
                    }
                    NevaMessage msg = {
                        .method = (uint32_t)frame->x[1],
                        .arg0 = frame->x[2],
                        .arg1 = frame->x[3],
                        .arg2 = frame->x[4],
                        .caller = current,
                    };
                    uint64_t result = obj->vtable->rpc(obj, &msg);
                    int returns_handle = (obj->type == NEVA_OBJECT_VFS
                                          && (msg.method == VFS_RPC_OPEN
                                              || msg.method == VFS_RPC_CREATE))
                        || (obj->type == NEVA_OBJECT_FRAMEBUFFER
                            && msg.method == FB_RPC_MAP);
                    if (returns_handle && result != NEVA_INVALID_HANDLE
                        && result != (uint64_t)-1) {
                        uint32_t result_ceiling = capability_rights;
                        if (obj->type == NEVA_OBJECT_VFS
                            && msg.method == VFS_RPC_OPEN_EXEC) {
                            result_ceiling |= HANDLE_RIGHT_EXECUTE
                                | HANDLE_RIGHT_EXECUTE_MAP;
                        }
                        if (result > UINT32_MAX
                            || process_handle_attenuate(
                                   current, (neva_handle_t)result,
                                   result_ceiling) < 0) {
                            if (result <= UINT32_MAX) {
                                process_handle_release(
                                    current, (neva_handle_t)result);
                            }
                            result = (uint64_t)-1;
                        }
                    }
                    frame->x[0] = result;
                    object_release(obj);
                } else {
                    if (obj) object_release(obj);
                    frame->x[0] = (uint64_t)-1;
                }
                break;
        }
        case SYS_YIELD: // YIELD
            return scheduler_switch((uint64_t)frame);

        case SYS_SPAWN: // Retired path-based compatibility spawn.
            frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_NOT_SUPPORTED;
            break;

        case SYS_EXIT: // EXIT(code) — thread is done, kill it with exit code
            scheduler_kill_current((int)frame->x[0]);
            break;

        case SYS_GETPID: { // GETPID
            NevaThread* current = scheduler_current_thread();
            frame->x[0] = current->id;
            break;
        }

        case SYS_WAIT: {
            NevaThread* current = scheduler_current_thread();
            uint64_t selector_value = frame->x[0];
            uint64_t options_value = frame->x[1];
            uint32_t options = (uint32_t)options_value;
            uint64_t deadline_ns = frame->x[2];
            uint32_t report_bits = options & (WAIT_REPORT_EXITED
                                               | WAIT_REPORT_STOPPED
                                               | WAIT_REPORT_CONTINUED);
            if (selector_value > UINT32_MAX || options_value > UINT32_MAX
                || report_bits == 0
                || (options & ~WAIT_OPTIONS_MASK) != 0) {
                frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
                break;
            }
            int blocked = 0;
            NevaStatus status = scheduler_wait_child(
                current, (uint32_t)selector_value, options, deadline_ns,
                frame, &blocked);
            if (blocked) return scheduler_switch((uint64_t)frame);
            frame->x[0] = (uint64_t)(int64_t)status;
            break;
        }

        case SYS_WAIT_CAPABILITY: {
            uint64_t selector_value = frame->x[0];
            uint64_t options_value = frame->x[1];
            uint32_t options = (uint32_t)options_value;
            uint32_t report_bits = options & (WAIT_REPORT_EXITED
                                               | WAIT_REPORT_STOPPED
                                               | WAIT_REPORT_CONTINUED);
            if (selector_value == 0 || selector_value > UINT32_MAX
                || options_value > UINT32_MAX || report_bits == 0
                || (options & ~WAIT_OPTIONS_MASK) != 0) {
                frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
                break;
            }
            NevaThread* current = scheduler_current_thread();
            NevaObject* selector = process_handle_acquire(
                current, (uint32_t)selector_value, HANDLE_RIGHT_INSPECT, NULL);
            if (!selector) {
                frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE;
                break;
            }
            uint32_t selector_type = 0;
            uint64_t selector_id = 0;
            uint32_t selector_generation = 0;
            NevaStatus status = service_wait_selector_identity(
                selector, &selector_type, &selector_id, &selector_generation);
            object_release(selector);
            if (status != NEVA_STATUS_OK) {
                frame->x[0] = (uint64_t)(int64_t)status;
                break;
            }
            int blocked = 0;
            status = scheduler_wait_child_capability(
                current, selector_type, selector_id, selector_generation,
                options, frame->x[2], frame, &blocked);
            if (blocked) return scheduler_switch((uint64_t)frame);
            frame->x[0] = (uint64_t)(int64_t)status;
            break;
        }

        case SYS_SBRK: {
            frame->x[0] = sys_vm_sbrk(scheduler_current_thread(),
                                      (int64_t)frame->x[0]);
            break;
        }

        case SYS_MMAP: {
            if (frame->x[2] > UINT32_MAX || frame->x[3] > UINT32_MAX
                || frame->x[4] > UINT32_MAX) {
                frame->x[0] = frame->x[4] > UINT32_MAX
                    ? (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE
                    : (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
                break;
            }
            int64_t result = sys_vm_mmap(
                scheduler_current_thread(), (uintptr_t)frame->x[0],
                (size_t)frame->x[1], (VmProt)frame->x[2],
                (uint32_t)frame->x[3], (uint32_t)frame->x[4], frame->x[5]);
            frame->x[0] = (uint64_t)result;
            break;
        }

        case SYS_MUNMAP: {
            frame->x[0] = (uint64_t)(int64_t)sys_vm_munmap(
                scheduler_current_thread(), (uintptr_t)frame->x[0],
                (size_t)frame->x[1]);
            break;
        }

        case SYS_MPROTECT: {
            frame->x[0] = (uint64_t)(int64_t)sys_vm_mprotect(
                scheduler_current_thread(), (uintptr_t)frame->x[0],
                (size_t)frame->x[1], (VmProt)frame->x[2]);
            break;
        }

        // ====================================================================
        // IPC: Cross-process message passing (CALL / RECV / REPLY)
        // ====================================================================

        case SYS_IPC_CALL: { // IPC_CALL(endpoint, method, arg0, arg1, transfer_handle[, buf_len])
            NevaThread* caller = scheduler_current_thread();
            NevaThread* target = ipc_endpoint_resolve(
                caller, (neva_handle_t)frame->x[0]);

            if (!target || target->state >= THREAD_DYING) {
                frame->x[0] = (uint64_t)-1;
                break;
            }

            neva_handle_t transfer_h = (neva_handle_t)frame->x[4];
            int transfer_requested = transfer_h != 0;
            if (transfer_h != 0) {
                uint32_t transfer_rights = 0;
                if (process_handle_get_rights(caller, transfer_h,
                                              &transfer_rights) < 0
                    || (transfer_rights & HANDLE_RIGHT_TRANSFER) == 0) {
                    scheduler_thread_release(target);
                    frame->x[0] = (uint64_t)-1;
                    break;
                }
            }

            // Handle optional data buffer (x5 = buffer length, 0 = none)
            uint32_t buf_len = (uint32_t)frame->x[5];
            uintptr_t buf_va = (uintptr_t)frame->x[2];
            uintptr_t buf_paddr = 0;
            if (buf_len > (MMU_PAGE_SIZE - 8)) {
                scheduler_thread_release(target);
                frame->x[0] = (uint64_t)-1;
                break;
            }
            if (buf_len > 0) {
                buf_paddr = ipc_buffer_allocate();
                if (buf_paddr == 0
                    || copy_from_user(caller->address_space, physical_to_kernel(buf_paddr),
                                      buf_va, buf_len) < 0) {
                    ipc_buffer_release(buf_paddr);
                    scheduler_thread_release(target);
                    frame->x[0] = (uint64_t)-1;
                    break;
                }
            }

            // Serialize caller commit with receiver scan-and-block so two CPUs
            // cannot both miss the rendezvous.
            uint64_t ipc_irq_state = ipc_rendezvous_lock();
            if (target->state >= THREAD_DYING) {
                ipc_rendezvous_unlock(ipc_irq_state);
                ipc_buffer_release(buf_paddr);
                scheduler_thread_release(target);
                frame->x[0] = (uint64_t)-1;
                break;
            }

            // Commit IPC state only after all fallible validation and copying.
            caller->ipc_msg.method = (uint32_t)frame->x[1];
            caller->ipc_msg.arg0 = frame->x[2];
            caller->ipc_msg.arg1 = frame->x[3];
            caller->ipc_msg.arg2 = buf_len;
            caller->ipc_msg.caller = NULL;
            caller->ipc_peer = target->id;
            caller->ipc_buf_paddr = buf_paddr;
            caller->ipc_buf_len = buf_len;
            // Read-only buffers are input-only. Writable buffers are copied
            // back on reply after another full destination validation.
            caller->ipc_buf_caller_va =
                buf_len > 0
                && user_range_accessible(caller->address_space, buf_va, buf_len, 1)
                    ? buf_va : 0;
            caller->ipc_transfer_handle = transfer_h;
            caller->ipc_state = IPC_CALLING;
            scheduler_block_thread(caller, BLOCK_REASON_IPC_CALL);

            if (target->state == THREAD_BLOCKED && target->ipc_state == IPC_RECEIVING) {
                // Target is already waiting — deliver immediately
                target->ipc_msg = caller->ipc_msg;
                target->ipc_peer = caller->id;

                // Transfer handle into target's table
                if (transfer_requested) {
                    target->ipc_transfer_handle =
                        process_handle_transfer(caller, target, transfer_h,
                                                HANDLE_RIGHT_ALL);
                } else {
                    target->ipc_transfer_handle = 0;
                }

                // Map buffer page into target's address space if present
                if (caller->ipc_buf_paddr
                    && ipc_window_map(target, caller->ipc_buf_paddr,
                                      caller->ipc_buf_len) < 0) {
                    caller->ipc_state = IPC_NONE;
                    scheduler_cancel_current_block(caller);
                    ipc_buffer_cleanup_thread(caller);
                    scheduler_thread_release(target);
                    frame->x[0] = (uint64_t)-1;
                    ipc_rendezvous_unlock(ipc_irq_state);
                    break;
                }

                // Deliver results to target's trap frame
                TrapFrame* target_frame = (TrapFrame*)(target->kernel_sp);
                target_frame->x[1] = target->ipc_msg.method;
                target_frame->x[2] = target->ipc_msg.arg0;
                target_frame->x[3] = target->ipc_msg.arg1;
                target_frame->x[4] = target->ipc_transfer_handle;
                target_frame->x[0] = caller->id; // from_pid
                target_frame->x[5] = caller->ipc_buf_len;

                scheduler_unblock(target);
            }

            ipc_rendezvous_unlock(ipc_irq_state);
            scheduler_thread_release(target);

            // Switch to next runnable thread
            return scheduler_switch((uint64_t)frame);
        }

        case SYS_IPC_RECV: { // IPC_RECV() — block until a message arrives
            NevaThread* receiver = scheduler_current_thread();
            uint64_t ipc_irq_state = ipc_rendezvous_lock();

            // Check if any thread is blocked CALLING to us (synchronous)
            NevaThread* sender = NULL;
            for (uint32_t i = 0; i < NEVA_MAX_THREADS; i++) {
                extern NevaThread* scheduler_get_thread(int idx);
                NevaThread* t = scheduler_get_thread(i);
                if (!t) continue;
                if (t->state == THREAD_BLOCKED && t->ipc_state == IPC_CALLING
                    && t->ipc_peer == receiver->id) {
                    sender = t;
                    break;
                }
                scheduler_thread_release(t);
            }

            // If no sync sender, check async slots for pending messages
            int async_slot_idx = -1;
            NevaThread* async_sender = NULL;
            if (!sender) {
                for (uint32_t i = 0; i < NEVA_MAX_THREADS && !async_sender;
                     i++) {
                    NevaThread* t = scheduler_get_thread(i);
                    if (!t) continue;
                    for (int s = 0; s < IPC_ASYNC_SLOTS; s++) {
                        if (t->async_slots[s].target_pid == receiver->id
                            && !t->async_slots[s].completed) {
                            async_sender = t;
                            async_slot_idx = s;
                            break;
                        }
                    }
                    if (t != async_sender) scheduler_thread_release(t);
                }
            }

            if (sender) {
                // Deliver sender's message to receiver
                frame->x[0] = sender->id;              // from_pid
                frame->x[1] = sender->ipc_msg.method;
                frame->x[2] = sender->ipc_msg.arg0;
                frame->x[3] = sender->ipc_msg.arg1;

                // Transfer handle
                if (sender->ipc_transfer_handle != 0) {
                    frame->x[4] = process_handle_transfer(
                        sender, receiver, sender->ipc_transfer_handle,
                        HANDLE_RIGHT_ALL);
                } else {
                    frame->x[4] = 0;
                }

                // Map buffer page into receiver's address space if sender has one
                if (sender->ipc_buf_paddr && receiver->address_space) {
                    frame->x[5] = sender->ipc_buf_len;
                    if (ipc_window_map(receiver, sender->ipc_buf_paddr,
                                       sender->ipc_buf_len) < 0) {
                        frame->x[0] = (uint64_t)-1;
                        frame->x[5] = 0;
                        scheduler_thread_release(sender);
                        ipc_rendezvous_unlock(ipc_irq_state);
                        break;
                    }
                } else {
                    ipc_window_unmap(receiver);
                    frame->x[5] = 0;
                }

                // Store who sent this, so REPLY can unblock them
                receiver->ipc_peer = sender->id;
                receiver->ipc_recv_async = 0;
                // Sender stays blocked (IPC_CALLING) until REPLY
            } else if (async_sender && async_slot_idx >= 0) {
                // Deliver async sender's message to receiver
                AsyncIpcSlot* slot = &async_sender->async_slots[async_slot_idx];
                frame->x[0] = async_sender->id;        // from_pid
                frame->x[1] = slot->msg.method;
                frame->x[2] = slot->msg.arg0;
                frame->x[3] = slot->msg.arg1;

                // Transfer handle from async slot
                if (slot->transfer_handle != 0) {
                    frame->x[4] = process_handle_transfer(
                        async_sender, receiver, slot->transfer_handle,
                        HANDLE_RIGHT_ALL);
                } else {
                    frame->x[4] = 0;
                }

                // Map buffer if async sender had one
                if (slot->buf_paddr && receiver->address_space) {
                    if (ipc_window_map(receiver, slot->buf_paddr,
                                       slot->buf_len) < 0) {
                        frame->x[0] = (uint64_t)-1;
                        frame->x[5] = 0;
                        scheduler_thread_release(async_sender);
                        ipc_rendezvous_unlock(ipc_irq_state);
                        break;
                    }
                    frame->x[5] = slot->buf_len;
                } else {
                    ipc_window_unmap(receiver);
                    frame->x[5] = 0;
                }

                // Store who sent this so REPLY routes to the async slot
                receiver->ipc_peer = async_sender->id;
                receiver->ipc_recv_async = 1;
            } else {
                // No sender waiting — block until one arrives
                receiver->ipc_state = IPC_RECEIVING;
                scheduler_block_thread(receiver, BLOCK_REASON_IPC_RECEIVE);
                ipc_rendezvous_unlock(ipc_irq_state);
                return scheduler_switch((uint64_t)frame);
            }
            scheduler_thread_release(sender ? sender : async_sender);
            ipc_rendezvous_unlock(ipc_irq_state);
            break;
        }

        case SYS_IPC_REPLY: { // IPC_REPLY(retval, reply_handle)
            NevaThread* replier = scheduler_current_thread();
            uint64_t retval = frame->x[0];
            neva_handle_t reply_handle = (neva_handle_t)frame->x[1];
            uint64_t ipc_irq_state = ipc_rendezvous_lock();

            if (replier->ipc_peer == 0) {
                frame->x[0] = (uint64_t)-1;
                ipc_rendezvous_unlock(ipc_irq_state);
                break;
            }

            // Find the caller we're replying to
            NevaThread* caller = scheduler_find_by_pid(replier->ipc_peer);
            if (!caller) {
                ipc_window_unmap(replier);
                replier->ipc_peer = 0;
                replier->ipc_state = IPC_NONE;
                replier->ipc_recv_async = 0;
                frame->x[0] = (uint64_t)-1;
                ipc_rendezvous_unlock(ipc_irq_state);
                break;
            }

            // Use the flag set during IPC_RECV to determine reply type
            int was_sync = !replier->ipc_recv_async;

            if (was_sync) {
                // Synchronous reply path
                // Copy buffer data back to caller's original VA before freeing
                if (replier->ipc_window_paddr && caller->ipc_buf_caller_va
                    && caller->ipc_buf_len > 0 && caller->address_space) {
                    if (copy_to_user(caller->address_space, caller->ipc_buf_caller_va,
                                     physical_to_kernel(replier->ipc_window_paddr),
                                     caller->ipc_buf_len) < 0) {
                        retval = (uint64_t)-1;
                    }
                }
                // Free the buffer page: unmap from replier then release
                ipc_window_unmap(replier);
                ipc_buffer_release(caller->ipc_buf_paddr);
                caller->ipc_buf_paddr = 0;
                caller->ipc_buf_len = 0;
                caller->ipc_buf_caller_va = 0;

                // Optionally transfer a handle back to the caller
                neva_handle_t caller_new_handle = 0;
                if (reply_handle != 0) {
                    caller_new_handle = process_handle_transfer(
                        replier, caller, reply_handle, HANDLE_RIGHT_ALL);
                }

                // Unblock the caller with the return value and optional handle
                TrapFrame* caller_frame = (TrapFrame*)(caller->kernel_sp);
                caller_frame->x[0] = retval;
                caller_frame->x[1] = caller_new_handle;
                caller->ipc_state = IPC_NONE;
                caller->ipc_peer = 0;
                scheduler_unblock(caller);
            } else {
                // Async reply: find the matching slot
                int was_async = 0;
                for (int s = 0; s < IPC_ASYNC_SLOTS; s++) {
                    if (caller->async_slots[s].target_pid == replier->id
                        && !caller->async_slots[s].completed) {
                        caller->async_slots[s].retval = retval;
                        caller->async_slots[s].completed = 1;
                        was_async = 1;

                        // Free buffer if the async call had one
                        if (caller->async_slots[s].buf_paddr) {
                            ipc_window_unmap(replier);
                            ipc_buffer_release(caller->async_slots[s].buf_paddr);
                            caller->async_slots[s].buf_paddr = 0;
                            caller->async_slots[s].buf_len = 0;
                        }

                        // If caller is blocked in IPC_WAIT for this slot, unblock
                        if (caller->state == THREAD_BLOCKED
                            && caller->ipc_state == IPC_ASYNC_WAITING) {
                            if (caller->ipc_wait_slot == 0xFF
                                || caller->ipc_wait_slot == s) {
                                TrapFrame* caller_frame = (TrapFrame*)(caller->kernel_sp);
                                if (caller->ipc_wait_slot == 0xFF) {
                                    caller_frame->x[0] = ((uint64_t)s << 32) | retval;
                                } else {
                                    caller_frame->x[0] = retval;
                                }
                                caller->ipc_state = IPC_NONE;
                                caller->ipc_peer = 0;
                                caller->ipc_wait_slot = 0xFF;
                                scheduler_unblock(caller);
                            }
                        }
                        break;
                    }
                }
                if (!was_async) {
                    frame->x[0] = (uint64_t)-1;
                    scheduler_thread_release(caller);
                    ipc_rendezvous_unlock(ipc_irq_state);
                    break;
                }
            }

            // Clear our own IPC state
            replier->ipc_peer = 0;
            replier->ipc_state = IPC_NONE;
            replier->ipc_recv_async = 0;
            frame->x[0] = 0;
            scheduler_thread_release(caller);
            ipc_rendezvous_unlock(ipc_irq_state);
            break;
        }

        // ====================================================================
        // Exact bootstrap catalog slot (REGISTER / LOOKUP)
        // ====================================================================

        case SYS_NS_REGISTER: { // NS_REGISTER(name_ptr, handle, rights)
            NevaThread* current = scheduler_current_thread();
            char name[SYSCALL_SERVICE_NAME_MAX];
            neva_handle_t h = (neva_handle_t)frame->x[1];
            uint32_t rights = (uint32_t)frame->x[2];

            if (copy_syscall_string(current, (uintptr_t)frame->x[0], name,
                                    sizeof(name)) < 0
                || !syscall_service_name_is_named(name)
                || !service_runtime_is_bootstrap_init(current)) {
                frame->x[0] = (uint64_t)-1;
                break;
            }

            // Resolve the handle in caller's table
            uint32_t source_rights = 0;
            NevaObject* obj = process_handle_acquire(
                current, h, HANDLE_RIGHT_TRANSFER, &source_rights);
            if (!obj) {
                frame->x[0] = (uint64_t)-1;
                break;
            }

            rights &= source_rights;
            frame->x[0] = (uint64_t)(int64_t)
                service_bootstrap_catalog_publish(current, obj, rights);
            object_release(obj);
            break;
        }

        case SYS_NS_LOOKUP: { // NS_LOOKUP(name_ptr)
            NevaThread* current = scheduler_current_thread();
            char name[SYSCALL_SERVICE_NAME_MAX];
            uint32_t rights = 0;

            if (current->capability_sandboxed
                || copy_syscall_string(current, (uintptr_t)frame->x[0], name,
                                       sizeof(name)) < 0
                || !syscall_service_name_is_named(name)) {
                frame->x[0] = NEVA_INVALID_HANDLE;
                break;
            }

            NevaObject* obj = service_bootstrap_catalog_lookup(&rights);
            if (!obj) {
                frame->x[0] = NEVA_INVALID_HANDLE;
                break;
            }

            // Register the found object in caller's handle table
            neva_handle_t h = process_handle_register(current, obj, rights);
            object_release(obj);
            frame->x[0] = h;
            break;
        }

        case SYS_SLEEP: { // SLEEP(ms)
            NevaThread* current = scheduler_current_thread();
            uint64_t ms = frame->x[0];
            if (ms == 0) return scheduler_switch((uint64_t)frame);  // yield
            current->ipc_state = IPC_NONE;
            scheduler_sleep_current(current, ms);
            return scheduler_switch((uint64_t)frame);
        }

        // ====================================================================
        // Signals: SIGACTION / SIGRETURN / KILL
        // ====================================================================

        case SYS_SIGNAL_MASK: {
            if (frame->x[0] > 3 || frame->x[1] > UINT32_MAX) {
                frame->x[0] = UINT64_MAX;
                break;
            }
            frame->x[0] = scheduler_signal_mask(scheduler_current_thread(),
                (int)frame->x[0], (uint32_t)frame->x[1]);
            frame->x[1] = scheduler_current_thread()->signals.delivery_epoch;
            break;
        }
        case SYS_SIGNAL_UNWIND: {
            NevaThread* current = scheduler_current_thread();
            uint64_t flags = scheduler_signal_state_lock();
            if (current->signals.in_signal
                && frame->x[0] >= current->signals.saved_frame.sp_el0
                && frame->x[0] <= USER_STACK_TOP) {
                current->signals.in_signal = 0;
                current->signals.blocked = current->signals.saved_mask;
            }
            frame->x[0] = 0;
            scheduler_signal_state_unlock(flags);
            break;
        }
        case SYS_SIGNAL_SUSPEND: {
            if (frame->x[0] > UINT32_MAX) {
                frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
                break;
            }
            if (scheduler_signal_suspend(scheduler_current_thread(),
                    (uint32_t)frame->x[0], frame)) {
                return scheduler_switch((uint64_t)frame);
            }
            break;
        }
        case SYS_SIGNAL_ACTION:
        case SYS_SIGACTION: { // Extended action supports query-only and an action mask.
            NevaThread* current = scheduler_current_thread();
            int sig = (int)frame->x[0];
            sighandler_t new_handler = (sighandler_t)frame->x[1];

            if (sig <= 0 || sig >= NSIG) {
                frame->x[0] = (uint64_t)-1;
                break;
            }
            int update = syscall_nr == SYS_SIGACTION || frame->x[3] != 0;
            if ((update && (sig == SIGKILL || sig == SIGSTOP))
                || (syscall_nr == SYS_SIGNAL_ACTION
                    && (frame->x[2] > UINT32_MAX || frame->x[3] > 1))) {
                frame->x[0] = (uint64_t)-1;
                break;
            }
            uintptr_t handler_address = (uintptr_t)new_handler;
            if (update && new_handler != SIG_DFL && new_handler != SIG_IGN
                && (!current->address_space || (handler_address & 3U) != 0
                    || !vm_address_executable(&current->address_space->vm,
                                              handler_address))) {
                frame->x[0] = (uint64_t)-1;
                break;
            }

            scheduler_signal_action(current, sig, new_handler,
                syscall_nr == SYS_SIGNAL_ACTION ? (uint32_t)frame->x[2] : 0,
                update, frame);
            break;
        }

        case SYS_SIGRETURN: { // SIGRETURN — restore saved frame
            NevaThread* current = scheduler_current_thread();
            uint64_t signal_flags = scheduler_signal_state_lock();
            if (!current->signals.in_signal) {
                frame->x[0] = (uint64_t)-1;
                scheduler_signal_state_unlock(signal_flags);
                break;
            }
            // Restore saved frame
            uint8_t* dst = (uint8_t*)frame;
            const uint8_t* src = (const uint8_t*)&current->signals.saved_frame;
            for (size_t i = 0; i < sizeof(TrapFrame); i++) {
                dst[i] = src[i];
            }
            current->fp_state = current->signals.saved_fp_state;
            fp_context_restore(&current->fp_state);
            current->signals.in_signal = 0;
            current->signals.blocked = current->signals.saved_mask;
            scheduler_signal_state_unlock(signal_flags);
            break;
        }

        case SYS_KILL: { // KILL(pid, sig)
            NevaThread* current = scheduler_current_thread();
            uint32_t target_pid = (uint32_t)frame->x[0];
            int sig = (int)frame->x[1];

            if (frame->x[0] > UINT32_MAX || !target_pid || frame->x[1] >= NSIG) {
                frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
                break;
            }

            NevaThread* target = scheduler_find_by_pid(target_pid);
            if (!target || target->state >= THREAD_DYING) {
                if (target) scheduler_thread_release(target);
                frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_NOT_FOUND;
                break;
            }

            // Match the POSIX ownership boundary: root may signal any process;
            // otherwise the effective sender UID must match a real, effective,
            // or saved target UID. Self-signals are always authorized.
            if (!process_may_signal(current, target)) {
                scheduler_thread_release(target);
                frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_ACCESS_DENIED;
                break;
            }
            if (sig == 0) {
                scheduler_thread_release(target);
                frame->x[0] = NEVA_STATUS_OK;
                break;
            }

            // SIGKILL cannot be caught. A running target transitions through
            // DYING on its owning CPU after a reschedule IPI.
            if (sig == SIGKILL) {
                scheduler_thread_release(target);
                frame->x[0] = (uint64_t)scheduler_request_signal_kill(target_pid, SIGKILL);
                break;
            }

            frame->x[0] = (uint64_t)scheduler_signal_thread(target, sig);
            scheduler_thread_release(target);
            break;
        }

        case SYS_FORK: { // FORK
                NevaThread* parent = scheduler_current_thread();
                uint32_t fork_flags = (uint32_t)frame->x[0];
                if (!parent || !parent->address_space
                    || frame->x[0] > UINT32_MAX
                    || (fork_flags & ~NEVA_FORK_FLAGS_MASK) != 0) {
                    frame->x[0] = (uint64_t)-1;
                    break;
                }
                if (scheduler_thread_count() >= 32) {
                    frame->x[0] = (uint64_t)-1;
                    break;
                }

                // Allocate child thread struct + kernel stack
                NevaThread* child = (NevaThread*)kmalloc(sizeof(NevaThread));
                uint8_t* child_kstack = (uint8_t*)kmalloc(16384);
                if (!child || !child_kstack) {
                    if (child) kfree(child);
                    if (child_kstack) kfree(child_kstack);
                    frame->x[0] = (uint64_t)-1;
                    break;
                }

                // Create child address space
                AddressSpace* child_as = mmu_create_address_space();
                if (!child_as) {
                    kfree(child);
                    kfree(child_kstack);
                    frame->x[0] = (uint64_t)-1;
                    break;
                }
                if (mmu_copy_kernel_mapping(child_as) < 0) {
                    destroy_process_address_space(child_as);
                    kfree(child);
                    kfree(child_kstack);
                    frame->x[0] = (uint64_t)-1;
                    break;
                }

                // Transactionally share inheritable private pages with COW.
                if (mmu_fork_user_mapping(child_as, parent->address_space) < 0) {
                    destroy_process_address_space(child_as);
                    kfree(child);
                    kfree(child_kstack);
                    frame->x[0] = (uint64_t)-1;
                    break;
                }

                // Copy TrapFrame to child's kernel stack, child returns 0
                TrapFrame* child_frame = (TrapFrame*)(child_kstack + 16384 - sizeof(TrapFrame));
                uint8_t* dst = (uint8_t*)child_frame;
                const uint8_t* src = (const uint8_t*)frame;
                for (size_t i = 0; i < sizeof(TrapFrame); i++) dst[i] = src[i];
                child_frame->x[0] = 0;  // Child returns 0 from fork()

                // The live register bank is newer than the parent's saved
                // scheduler image while the parent is executing this syscall.
                // Snapshot it at the fork point before cloning child state.
                fp_context_save(&parent->fp_state);
                child->fp_state = parent->fp_state;

                // Initialize child thread struct
                object_init(&child->base, NULL);
                child->id = scheduler_alloc_pid();
                child->parent_pid = parent->id;
                child->address_space = child_as;
                child->brk_floor = parent->brk_floor;
                child->brk_base = parent->brk_base;
                child->brk_limit = parent->brk_limit;
                child->k_stack = child_kstack;
                child->kernel_sp = (uint64_t)child_frame;
                child->priority = parent->priority;
                child->state = THREAD_READY;

                if (process_copy_startup_info(
                        child_as, parent->address_space, child->id,
                        parent->capability_sandboxed) < 0) {
                    destroy_process_address_space(child_as);
                    kfree(child);
                    kfree(child_kstack);
                    frame->x[0] = (uint64_t)-1;
                    break;
                }

                // Zero IPC state
                child->ipc_peer = 0;
                child->ipc_state = IPC_NONE;
                child->ipc_transfer_handle = 0;
                child->ipc_retval = 0;
                child->ipc_buf_paddr = 0;
                child->ipc_buf_len = 0;
                child->ipc_buf_caller_va = 0;
                child->ipc_window_paddr = 0;
                child->ipc_window_len = 0;
                child->ipc_recv_async = 0;
                child->wait.reason = BLOCK_REASON_NONE;

                // Zero async IPC state
                for (int a = 0; a < IPC_ASYNC_SLOTS; a++) {
                    child->async_slots[a].target_pid = 0;
                }
                child->async_count = 0;
                child->ipc_wait_slot = 0xFF;

                // Preserve exact opaque handle values across fork, including
                // generations and empty slots retained in the copied image.
                if (handle_table_init(child) < 0
                    || process_handle_clone_all(child, parent) < 0) {
                    process_handle_release_all(child);
                    destroy_process_address_space(child_as);
                    kfree(child);
                    kfree(child_kstack);
                    frame->x[0] = (uint64_t)-1;
                    break;
                }
                child->intrinsic_process_handle = parent->intrinsic_process_handle;

                // Initialize SHM mapping tracking (fork does not inherit SHM mappings)
                for (int i = 0; i < SHM_MAX_MAPPINGS; i++) {
                    child->shm_mappings[i].handle = 0;
                }

                // A fork from a handler must also be able to return through
                // its copied signal frame. Pending signals are not inherited.
                uint64_t signal_flags = scheduler_signal_state_lock();
                child->signals = parent->signals;
                child->signals.pending = 0;
                child->signals.synchronous = 0;
                scheduler_signal_state_unlock(signal_flags);

                // Inherit credentials from parent
                child->uid = parent->uid;
                child->gid = parent->gid;
                child->euid = parent->euid;
                child->egid = parent->egid;
                child->suid = parent->suid;
                child->sgid = parent->sgid;
                child->ngroups = parent->ngroups;
                child->capability_sandboxed = parent->capability_sandboxed;
                for (int gi = 0; gi < parent->ngroups && gi < 16; gi++)
                    child->groups[gi] = parent->groups[gi];

                neva_handle_t child_process_handle = NEVA_INVALID_HANDLE;
                NevaStatus fork_status = service_process_prepare_fork(
                    parent, child,
                    (fork_flags & NEVA_FORK_START_SUSPENDED) != 0,
                    &child_process_handle);
                if (fork_status != NEVA_STATUS_OK) {
                    process_handle_release_all(child);
                    destroy_process_address_space(child_as);
                    kfree(child);
                    kfree(child_kstack);
                    frame->x[0] = (uint64_t)-1;
                    break;
                }

                // Track process-owned allocations for cleanup on exit
                child->owned_allocs = NULL;  // Zeroed by kmalloc, but be explicit
                extern void kmalloc_track(void* ptr, NevaThread* owner);
                kmalloc_track(child, child);
                kmalloc_track(child_kstack, child);

                // Add child to scheduler
                if (scheduler_add_thread_mode(
                        child, (fork_flags & NEVA_FORK_START_SUSPENDED) != 0)
                    < 0) {
                    service_process_abort_fork(
                        parent, child, child_process_handle);
                    process_handle_release_all(child);
                    destroy_process_address_space(child_as);
                    extern void kfree_thread_owned(NevaThread* owner);
                    kfree_thread_owned(child);
                    frame->x[0] = (uint64_t)-1;
                    break;
                }

                // Return child PID to parent
                frame->x[0] = (uint64_t)child->id;
                frame->x[1] = child_process_handle;
                break;
        }

        case SYS_EXEC:
        case SYS_EXEC_IMAGE: { // EXEC(executable, argv, length, count[, info, length])
                NevaThread* current = scheduler_current_thread();
                if (!current || !current->address_space) {
                    frame->x[0] = (uint64_t)-1;
                    break;
                }

                // Pin the caller-selected executable capability and copy all
                // user input before preparing replacement mappings. EL1 never
                // performs pathname lookup on this path.
                if (frame->x[0] == 0 || frame->x[0] > UINT32_MAX) {
                    frame->x[0] = (uint64_t)-1;
                    break;
                }
                neva_handle_t executable_handle = (neva_handle_t)frame->x[0];
                uint32_t executable_rights = 0;
                NevaObject* executable = process_handle_acquire(
                    current, executable_handle,
                    HANDLE_RIGHT_READ | HANDLE_RIGHT_RPC,
                    &executable_rights);
                int file_executable = executable
                    && executable->type == NEVA_OBJECT_FILE
                    && (executable_rights
                        & (HANDLE_RIGHT_EXECUTE | HANDLE_RIGHT_EXECUTE_MAP))
                        == (HANDLE_RIGHT_EXECUTE | HANDLE_RIGHT_EXECUTE_MAP);
                int vmo_executable = executable
                    && executable->type == NEVA_OBJECT_VM_OBJECT
                    && (executable_rights & HANDLE_RIGHT_EXECUTE_MAP) != 0;
                if (!file_executable && !vmo_executable) {
                    object_release(executable);
                    frame->x[0] = (uint64_t)-1;
                    break;
                }
                size_t argv_len = (size_t)frame->x[2];
                uint64_t argument_count_raw = frame->x[3];
                if (argument_count_raw > 16U
                    || (argument_count_raw != 0 && argv_len == 0)) {
                    object_release(executable);
                    frame->x[0] = (uint64_t)-1;
                    break;
                }
                uint16_t argument_count = (uint16_t)argument_count_raw;
                uintptr_t exec_info = (uintptr_t)frame->x[4];
                size_t exec_info_length = (size_t)frame->x[5];
                if (syscall_nr == SYS_EXEC
                    || exec_info_length == 0) {
                    exec_info = 0;
                    exec_info_length = 0;
                } else if (!exec_info || exec_info_length > USER_PAGE_SIZE) {
                    object_release(executable);
                    frame->x[0] = (uint64_t)-1;
                    break;
                }
                char argv_buf[SYSCALL_ARGV_MAX];
                if (copy_syscall_argv(current, (uintptr_t)frame->x[1], argv_len,
                                         argv_buf, sizeof(argv_buf)) < 0) {
                    object_release(executable);
                    frame->x[0] = (uint64_t)-1;
                    break;
                }

                void* code_mem = NULL;
                uint32_t file_size = 0;
                if (file_executable && service_read_boot_image(
                        executable, &code_mem, &file_size) != NEVA_STATUS_OK) {
                    object_release(executable);
                    frame->x[0] = (uint64_t)-1;
                    break;
                }

                // Prepare the complete replacement in an unpublished address
                // space. Until this succeeds, the running image is untouched.
                AddressSpace* new_as = mmu_create_address_space();
                ElfLoadResult elf_result;
                int actual_argc = 0;
                int load_status = -1;
                if (new_as && mmu_copy_kernel_mapping(new_as) == 0) {
                    load_status = vmo_executable
                        ? elf_load_vmo(new_as, (VmObject*)executable, 0,
                                       &elf_result)
                        : elf_load(new_as, code_mem, file_size, 0,
                                   &elf_result);
                }
                if (!new_as
                    || load_status < 0
                    || (argument_count == 0
                        ? process_setup_user_address_space(
                            new_as, argv_len > 0 ? argv_buf : NULL,
                            argv_len, &actual_argc)
                        : process_setup_user_address_space_vector(
                            new_as, (const uint8_t*)argv_buf, argv_len,
                            argument_count, &actual_argc)) < 0
                    || process_copy_startup_info(
                        new_as, current->address_space, current->id,
                        current->capability_sandboxed) < 0
                    || (exec_info_length != 0
                        && process_copy_exec_info(
                            new_as, current->address_space, exec_info,
                            exec_info_length) < 0)) {
                    if (load_status < 0) {
                        LOG_ERROR_U("EXEC: image load failed type=", executable->type);
                    }
                    kfree(code_mem);
                    object_release(executable);
                    destroy_process_address_space(new_as);
                    frame->x[0] = (uint64_t)-1;
                    break;
                }
                kfree(code_mem);
                object_release(executable);

                service_process_exec_committed(current);

                // Point of no return. Release external mappings while the old
                // address space is still active, then switch TTBR0 before
                // reclaiming any of its page-table pages.
                shm_unmap_all(current);
                frame_grant_unmap_all(current);
                device_resource_unmap_all(current);
                ipc_buffer_cleanup_thread(current);

                current->brk_floor = elf_result.brk_base;
                current->brk_base = elf_result.brk_base;
                current->brk_limit = elf_result.brk_base + (2048 * MMU_PAGE_SIZE);

                // All fallible image preparation is complete. Detach the
                // process-local CLOEXEC set and publish the new address space
                // at one commit point. TTBR0 changes with local IRQs masked;
                // final destructors run afterward without the capability lock.
                AddressSpace* old_as = process_handle_exec_commit(current,
                                                                   new_as);
                destroy_process_address_space(old_as);

                // Exec preserves ignored dispositions, pending signals, and the mask.
                uint64_t signal_flags = scheduler_signal_state_lock();
                uint32_t inherited_mask = current->signals.blocked;
                uint32_t inherited_pending = current->signals.pending;
                uint32_t ignored = 0;
                for (int signal_number = 1; signal_number < NSIG; signal_number++) {
                    if (current->signals.handlers[signal_number] == SIG_IGN) {
                        ignored |= 1U << signal_number;
                    }
                }
                uint8_t* sig = (uint8_t*)&current->signals;
                for (size_t i = 0; i < sizeof(SignalState); i++) sig[i] = 0;
                current->signals.blocked = inherited_mask;
                current->signals.pending = inherited_pending;
                for (int signal_number = 1; signal_number < NSIG; signal_number++) {
                    if (ignored & (1U << signal_number)) {
                        current->signals.handlers[signal_number] = SIG_IGN;
                    }
                }
                scheduler_signal_state_unlock(signal_flags);

                // Reset IPC state
                current->ipc_peer = 0;
                current->ipc_state = IPC_NONE;
                current->ipc_transfer_handle = 0;
                current->ipc_retval = 0;
                current->ipc_buf_paddr = 0;
                current->ipc_buf_len = 0;
                current->ipc_buf_caller_va = 0;
                current->ipc_window_paddr = 0;
                current->ipc_window_len = 0;
                current->ipc_recv_async = 0;
                current->wait.reason = BLOCK_REASON_NONE;

                // Reset async IPC state
                for (int a = 0; a < IPC_ASYNC_SLOTS; a++) {
                    current->async_slots[a].target_pid = 0;
                }
                current->async_count = 0;
                current->ipc_wait_slot = 0xFF;

                // Ensure stale mapping metadata cannot survive a corrupt or
                // concurrently revoked SHM handle at the commit boundary.
                for (int i = 0; i < SHM_MAX_MAPPINGS; i++) {
                    current->shm_mappings[i].handle = 0;
                    current->shm_mappings[i].vaddr = 0;
                    current->shm_mappings[i].page_count = 0;
                }

                // A replacement image starts with a clean architectural FP
                // environment. Clear the live bank as well as the scheduler
                // image because this exec path may return without switching.
                uint8_t* fp_state = (uint8_t*)&current->fp_state;
                for (size_t i = 0; i < sizeof(NevaFpState); i++) fp_state[i] = 0;
                fp_context_restore(&current->fp_state);

                // Forge new TrapFrame on current kernel stack
                uint8_t* fp = (uint8_t*)frame;
                for (size_t i = 0; i < sizeof(TrapFrame); i++) fp[i] = 0;
                frame->elr_el1 = elf_result.entry_point;
                frame->sp_el0 = USER_STACK_TOP;
                frame->spsr_el1 = 0x340;  // EL0t, IRQ unmasked
                frame->lr = USER_TRAMPOLINE_BASE;
                frame->x[0] = (uint64_t)actual_argc;
                frame->x[1] = (actual_argc > 0) ? USER_ARGV_BASE : 0;
                frame->x[2] = exec_info_length ? USER_EXEC_INFO_BASE : 0;
                break;
        }

        // ====================================================================
        // Async IPC: non-blocking send + wait for reply
        // ====================================================================

        case SYS_IPC_ASYNC_CALL: { // IPC_ASYNC_CALL(endpoint, method, arg0, arg1, transfer_handle[, buf_len])
            NevaThread* caller = scheduler_current_thread();
            NevaThread* target = ipc_endpoint_resolve(
                caller, (neva_handle_t)frame->x[0]);

            if (!target || target->state >= THREAD_DYING) {
                frame->x[0] = (uint64_t)-1;
                break;
            }

            // Find a free async slot
            int slot_idx = -1;
            for (int s = 0; s < IPC_ASYNC_SLOTS; s++) {
                if (caller->async_slots[s].target_pid == 0) {
                    slot_idx = s;
                    break;
                }
            }
            if (slot_idx < 0) {
                scheduler_thread_release(target);
                frame->x[0] = (uint64_t)-1;
                break;
            }

            // Handle optional handle transfer
            neva_handle_t transfer_h = (neva_handle_t)frame->x[4];
            if (transfer_h != 0) {
                uint32_t transfer_rights = 0;
                if (process_handle_get_rights(caller, transfer_h,
                                              &transfer_rights) < 0
                    || (transfer_rights & HANDLE_RIGHT_TRANSFER) == 0) {
                    scheduler_thread_release(target);
                    frame->x[0] = (uint64_t)-1;
                    break;
                }
            }

            // Handle optional data buffer (x5)
            uint32_t buf_len = (uint32_t)frame->x[5];
            uintptr_t buf_paddr = 0;
            if (buf_len > (MMU_PAGE_SIZE - 8)) {
                scheduler_thread_release(target);
                frame->x[0] = (uint64_t)-1;
                break;
            }
            if (buf_len > 0) {
                buf_paddr = ipc_buffer_allocate();
                if (buf_paddr == 0
                    || copy_from_user(caller->address_space, physical_to_kernel(buf_paddr),
                                      (uintptr_t)frame->x[2], buf_len) < 0) {
                    ipc_buffer_release(buf_paddr);
                    scheduler_thread_release(target);
                    frame->x[0] = (uint64_t)-1;
                    break;
                }
            }

            uint64_t ipc_irq_state = ipc_rendezvous_lock();
            if (target->state >= THREAD_DYING) {
                ipc_rendezvous_unlock(ipc_irq_state);
                ipc_buffer_release(buf_paddr);
                scheduler_thread_release(target);
                frame->x[0] = (uint64_t)-1;
                break;
            }

            // Commit the slot only after validation succeeds.
            AsyncIpcSlot* slot = &caller->async_slots[slot_idx];
            slot->target_pid = target->id;
            slot->msg.method = (uint32_t)frame->x[1];
            slot->msg.arg0 = frame->x[2];
            slot->msg.arg1 = frame->x[3];
            slot->msg.arg2 = buf_len;
            slot->msg.caller = NULL;
            slot->transfer_handle = transfer_h;
            slot->buf_paddr = buf_paddr;
            slot->buf_len = buf_len;
            slot->retval = 0;
            slot->completed = 0;
            caller->async_count++;

            // If target is already RECEIVING, deliver immediately
            if (target->state == THREAD_BLOCKED && target->ipc_state == IPC_RECEIVING) {
                TrapFrame* target_frame = (TrapFrame*)(target->kernel_sp);
                target_frame->x[0] = caller->id;
                target_frame->x[1] = slot->msg.method;
                target_frame->x[2] = slot->msg.arg0;
                target_frame->x[3] = slot->msg.arg1;

                // Transfer handle into target's table
                if (slot->transfer_handle != 0) {
                    target_frame->x[4] = process_handle_transfer(
                        caller, target, slot->transfer_handle,
                        HANDLE_RIGHT_ALL);
                } else {
                    target_frame->x[4] = 0;
                }

                // Map buffer if present
                if (slot->buf_paddr && target->address_space) {
                    if (ipc_window_map(target, slot->buf_paddr,
                                       slot->buf_len) < 0) {
                        ipc_buffer_release(slot->buf_paddr);
                        slot->buf_paddr = 0;
                        slot->target_pid = 0;
                        caller->async_count--;
                        scheduler_thread_release(target);
                        frame->x[0] = (uint64_t)-1;
                        ipc_rendezvous_unlock(ipc_irq_state);
                        break;
                    }
                    target_frame->x[5] = slot->buf_len;
                } else {
                    target_frame->x[5] = 0;
                    ipc_window_unmap(target);
                }

                target->ipc_peer = caller->id;
                target->ipc_recv_async = 1;  // So REPLY takes the async path
                scheduler_unblock(target);
            }

            // Return slot index — caller continues executing
            frame->x[0] = (uint64_t)slot_idx;
            scheduler_thread_release(target);
            ipc_rendezvous_unlock(ipc_irq_state);
            break;
        }

        case SYS_IPC_WAIT: { // IPC_WAIT(slot_id_or_neg1)
            NevaThread* waiter = scheduler_current_thread();
            uint64_t slot_param = frame->x[0];
            uint64_t ipc_irq_state = ipc_rendezvous_lock();

            if (slot_param == (uint64_t)-1) {
                // Wait for any completed async slot
                for (int s = 0; s < IPC_ASYNC_SLOTS; s++) {
                    if (waiter->async_slots[s].target_pid != 0
                        && waiter->async_slots[s].completed) {
                        uint64_t ret = ((uint64_t)s << 32) | waiter->async_slots[s].retval;
                        // Free buffer if any
                        if (waiter->async_slots[s].buf_paddr) {
                            ipc_buffer_release(waiter->async_slots[s].buf_paddr);
                        }
                        waiter->async_slots[s].target_pid = 0;
                        waiter->async_count--;
                        frame->x[0] = ret;
                        goto ipc_wait_done;
                    }
                }
                // No completed slot yet — block
                waiter->ipc_state = IPC_ASYNC_WAITING;
                waiter->ipc_wait_slot = 0xFF;
                scheduler_block_thread(waiter, BLOCK_REASON_IPC_ASYNC);
                ipc_rendezvous_unlock(ipc_irq_state);
                return scheduler_switch((uint64_t)frame);
            } else {
                int s = (int)slot_param;
                if (s < 0 || s >= IPC_ASYNC_SLOTS || waiter->async_slots[s].target_pid == 0) {
                    frame->x[0] = (uint64_t)-1;
                    goto ipc_wait_done;
                }
                if (waiter->async_slots[s].completed) {
                    uint64_t ret = waiter->async_slots[s].retval;
                    if (waiter->async_slots[s].buf_paddr) {
                        ipc_buffer_release(waiter->async_slots[s].buf_paddr);
                    }
                    waiter->async_slots[s].target_pid = 0;
                    waiter->async_count--;
                    frame->x[0] = ret;
                } else {
                    // Block waiting for this specific slot
                    waiter->ipc_state = IPC_ASYNC_WAITING;
                    waiter->ipc_wait_slot = (uint8_t)s;
                    scheduler_block_thread(waiter, BLOCK_REASON_IPC_ASYNC);
                    ipc_rendezvous_unlock(ipc_irq_state);
                    return scheduler_switch((uint64_t)frame);
                }
            }
            ipc_wait_done:
            ipc_rendezvous_unlock(ipc_irq_state);
            break;
        }

        // ====================================================================
        // Capability Revocation
        // ====================================================================

        case SYS_REVOKE: { // REVOKE(handle, target_pid)
            NevaThread* current = scheduler_current_thread();
            neva_handle_t handle = (neva_handle_t)frame->x[0];
            uint32_t target_pid = (uint32_t)frame->x[1];
            frame->x[0] = (uint64_t)process_handle_revoke(current, handle, target_pid);
            break;
        }

        // ====================================================================
        // IPC: Non-blocking receive (returns -1 if nothing pending)
        // ====================================================================

        case SYS_IPC_POLL: { // IPC_POLL() — non-blocking IPC receive
            NevaThread* receiver = scheduler_current_thread();
            uint64_t ipc_irq_state = ipc_rendezvous_lock();

            // Check if any thread is blocked CALLING to us (synchronous)
            NevaThread* sender = NULL;
            for (uint32_t i = 0; i < NEVA_MAX_THREADS; i++) {
                extern NevaThread* scheduler_get_thread(int idx);
                NevaThread* t = scheduler_get_thread(i);
                if (!t) continue;
                if (t->state == THREAD_BLOCKED && t->ipc_state == IPC_CALLING
                    && t->ipc_peer == receiver->id) {
                    sender = t;
                    break;
                }
                scheduler_thread_release(t);
            }

            // If no sync sender, check async slots for pending messages
            int async_slot_idx = -1;
            NevaThread* async_sender = NULL;
            if (!sender) {
                for (uint32_t i = 0; i < NEVA_MAX_THREADS && !async_sender;
                     i++) {
                    NevaThread* t = scheduler_get_thread(i);
                    if (!t) continue;
                    for (int s = 0; s < IPC_ASYNC_SLOTS; s++) {
                        if (t->async_slots[s].target_pid == receiver->id
                            && !t->async_slots[s].completed) {
                            async_sender = t;
                            async_slot_idx = s;
                            break;
                        }
                    }
                    if (t != async_sender) scheduler_thread_release(t);
                }
            }

            if (sender) {
                // Deliver sender's message to receiver
                frame->x[0] = sender->id;              // from_pid
                frame->x[1] = sender->ipc_msg.method;
                frame->x[2] = sender->ipc_msg.arg0;
                frame->x[3] = sender->ipc_msg.arg1;

                // Transfer handle
                if (sender->ipc_transfer_handle != 0) {
                    frame->x[4] = process_handle_transfer(
                        sender, receiver, sender->ipc_transfer_handle,
                        HANDLE_RIGHT_ALL);
                } else {
                    frame->x[4] = 0;
                }

                // Map buffer page into receiver's address space if sender has one
                if (sender->ipc_buf_paddr && receiver->address_space) {
                    if (ipc_window_map(receiver, sender->ipc_buf_paddr,
                                       sender->ipc_buf_len) < 0) {
                        frame->x[0] = (uint64_t)-1;
                        frame->x[5] = 0;
                        scheduler_thread_release(sender);
                        ipc_rendezvous_unlock(ipc_irq_state);
                        break;
                    }
                    frame->x[5] = sender->ipc_buf_len;
                } else {
                    ipc_window_unmap(receiver);
                    frame->x[5] = 0;
                }

                // Store who sent this, so REPLY can unblock them
                receiver->ipc_peer = sender->id;
                receiver->ipc_recv_async = 0;
            } else if (async_sender && async_slot_idx >= 0) {
                // Deliver async sender's message to receiver
                AsyncIpcSlot* slot = &async_sender->async_slots[async_slot_idx];
                frame->x[0] = async_sender->id;        // from_pid
                frame->x[1] = slot->msg.method;
                frame->x[2] = slot->msg.arg0;
                frame->x[3] = slot->msg.arg1;

                // Transfer handle from async slot
                if (slot->transfer_handle != 0) {
                    frame->x[4] = process_handle_transfer(
                        async_sender, receiver, slot->transfer_handle,
                        HANDLE_RIGHT_ALL);
                } else {
                    frame->x[4] = 0;
                }

                // Map buffer if async sender had one
                if (slot->buf_paddr && receiver->address_space) {
                    if (ipc_window_map(receiver, slot->buf_paddr,
                                       slot->buf_len) < 0) {
                        frame->x[0] = (uint64_t)-1;
                        frame->x[5] = 0;
                        scheduler_thread_release(async_sender);
                        ipc_rendezvous_unlock(ipc_irq_state);
                        break;
                    }
                    frame->x[5] = slot->buf_len;
                } else {
                    ipc_window_unmap(receiver);
                    frame->x[5] = 0;
                }

                // Store who sent this so REPLY routes to the async slot
                receiver->ipc_peer = async_sender->id;
                receiver->ipc_recv_async = 1;
            } else {
                // No sender waiting — return -1 without blocking
                frame->x[0] = (uint64_t)-1;
                frame->x[1] = 0;
                frame->x[2] = 0;
                frame->x[3] = 0;
                frame->x[4] = 0;
                frame->x[5] = 0;
            }
            scheduler_thread_release(sender ? sender : async_sender);
            ipc_rendezvous_unlock(ipc_irq_state);
            break;
        }

        // ====================================================================
        // User Identity
        // ====================================================================

        case SYS_GETUID: { // GETUID
            NevaThread* current = scheduler_current_thread();
            frame->x[0] = (uint64_t)current->uid;
            break;
        }

        case SYS_GETGID: { // GETGID
            NevaThread* current = scheduler_current_thread();
            frame->x[0] = (uint64_t)current->gid;
            break;
        }

        case SYS_SETUID: { // SETUID(uid) — no ambient credential elevation
            NevaThread* current = scheduler_current_thread();
            uint16_t new_uid = (uint16_t)frame->x[0];
            if (new_uid == current->uid || new_uid == current->euid
                       || new_uid == current->suid) {
                current->euid = new_uid;
                frame->x[0] = 0;
            } else {
                frame->x[0] = (uint64_t)-1;
            }
            break;
        }

        case SYS_SETGID: { // SETGID(gid) — no ambient credential elevation
            NevaThread* current = scheduler_current_thread();
            uint16_t new_gid = (uint16_t)frame->x[0];
            if (new_gid == current->gid || new_gid == current->egid
                       || new_gid == current->sgid) {
                current->egid = new_gid;
                frame->x[0] = 0;
            } else {
                frame->x[0] = (uint64_t)-1;
            }
            break;
        }

        case SYS_GETEUID: { // GETEUID
            NevaThread* current = scheduler_current_thread();
            frame->x[0] = (uint64_t)current->euid;
            break;
        }

        case SYS_GETEGID: { // GETEGID
            NevaThread* current = scheduler_current_thread();
            frame->x[0] = (uint64_t)current->egid;
            break;
        }

        case SYS_SETEUID: { // SETEUID(euid)
            NevaThread* current = scheduler_current_thread();
            uint16_t new_euid = (uint16_t)frame->x[0];
            if (new_euid == current->uid || new_euid == current->euid
                || new_euid == current->suid) {
                current->euid = new_euid;
                frame->x[0] = 0;
            } else {
                frame->x[0] = (uint64_t)-1;
            }
            break;
        }

        case SYS_SETEGID: { // SETEGID(egid)
            NevaThread* current = scheduler_current_thread();
            uint16_t new_egid = (uint16_t)frame->x[0];
            if (new_egid == current->gid || new_egid == current->egid
                || new_egid == current->sgid) {
                current->egid = new_egid;
                frame->x[0] = 0;
            } else {
                frame->x[0] = (uint64_t)-1;
            }
            break;
        }

        case SYS_GETGROUPS: { // GETGROUPS(buf, max_count)
            NevaThread* current = scheduler_current_thread();
            uint64_t max_count = frame->x[1];
            if (max_count > 16) {
                frame->x[0] = (uint64_t)-1;
                break;
            }

            int count = current->ngroups;
            if ((uint64_t)count > max_count) count = (int)max_count;
            if (count > 0
                && copy_to_user(current->address_space, (uintptr_t)frame->x[0],
                                current->groups, (size_t)count * sizeof(uint16_t)) < 0) {
                frame->x[0] = (uint64_t)-1;
                break;
            }
            frame->x[0] = (uint64_t)current->ngroups;
            break;
        }

        case SYS_SETGROUPS: { // SETGROUPS — credential tokens own group transitions
            frame->x[0] = (uint64_t)-1;
            break;
        }

        // ====================================================================
        // Shared Memory
        // ====================================================================

        case SYS_SHM_CREATE: { // SHM_CREATE(size, flags)
            size_t size = (size_t)frame->x[0];
            (void)frame->x[1]; // flags (currently unused)
            NevaThread* current = scheduler_current_thread();

            ShmRegion* shm = shm_create(size);
            if (!shm) {
                frame->x[0] = (uint64_t)-1;
                break;
            }

            neva_handle_t h = process_handle_register(current, &shm->base,
                                                       HANDLE_RIGHT_ALL);
            if (h == NEVA_INVALID_HANDLE) {
                // Destroy via vtable
                if (shm->base.vtable->destroy)
                    shm->base.vtable->destroy(&shm->base);
                frame->x[0] = (uint64_t)-1;
                break;
            }
            frame->x[0] = (uint64_t)h;
            break;
        }

        case SYS_SHM_MAP: { // SHM_MAP(handle, vaddr_hint, flags)
            neva_handle_t handle = (neva_handle_t)frame->x[0];
            (void)frame->x[1]; // vaddr_hint (currently unused, auto-assign)
            NevaThread* current = scheduler_current_thread();

            uint32_t rights = 0;
            NevaObject* obj = process_handle_acquire_typed(
                current, handle, HANDLE_RIGHT_READ, NEVA_OBJECT_SHM, &rights);
            if (!obj) {
                frame->x[0] = (uint64_t)-1;
                break;
            }

            ShmRegion* shm = (ShmRegion*)obj;
            uintptr_t vaddr = shm_map(current, shm, handle, rights);
            object_release(obj);
            frame->x[0] = (uint64_t)vaddr;
            break;
        }

        case SYS_SHM_UNMAP: { // SHM_UNMAP(handle)
            neva_handle_t handle = (neva_handle_t)frame->x[0];
            NevaThread* current = scheduler_current_thread();

            int rc = shm_unmap(current, handle);
            if (rc == 0) {
                rc = process_handle_release(current, handle);
            }
            frame->x[0] = (uint64_t)rc;
            break;
        }

        case SYS_CREATE_IPC_CONSOLE: { // CREATE_IPC_CONSOLE — creates an IpcConsole proxy object
            NevaThread* current = scheduler_current_thread();
            NevaObject* ipc_obj = ipc_console_create(current->id);
            if (!ipc_obj) {
                frame->x[0] = (uint64_t)-1;
                break;
            }
            neva_handle_t h = process_handle_register(current, ipc_obj, HANDLE_RIGHT_ALL);
            if (h == NEVA_INVALID_HANDLE && ipc_obj->vtable->destroy) {
                ipc_obj->vtable->destroy(ipc_obj);
            }
            frame->x[0] = (uint64_t)h;
            break;
        }

        case SYS_SPAWN_WITH_CONSOLE: // Retired path-based compatibility spawn.
            frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_NOT_SUPPORTED;
            break;

        case SYS_HANDLE_CLOSE: { // HANDLE_CLOSE(handle)
            NevaThread* current = scheduler_current_thread();
            frame->x[0] = (uint64_t)process_handle_release(
                current, (neva_handle_t)frame->x[0]);
            break;
        }

        case SYS_HANDLE_GET_FLAGS: {
            if (frame->x[0] > UINT32_MAX) {
                frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE;
                break;
            }
            uint32_t flags = 0;
            NevaStatus status = process_handle_get_flags(
                scheduler_current_thread(), (neva_handle_t)frame->x[0],
                &flags);
            frame->x[0] = status == NEVA_STATUS_OK
                ? flags : (uint64_t)(int64_t)status;
            break;
        }

        case SYS_HANDLE_SET_FLAGS: {
            if (frame->x[0] > UINT32_MAX || frame->x[1] > UINT32_MAX) {
                frame->x[0] = frame->x[0] > UINT32_MAX
                    ? (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE
                    : (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
                break;
            }
            frame->x[0] = (uint64_t)(int64_t)process_handle_set_flags(
                scheduler_current_thread(), (neva_handle_t)frame->x[0],
                (uint32_t)frame->x[1]);
            break;
        }

        case SYS_HANDLE_DUP: {
            if (frame->x[0] > UINT32_MAX || frame->x[1] > UINT32_MAX
                || ((uint32_t)frame->x[1] & ~HANDLE_RIGHT_KNOWN_MASK) != 0) {
                frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
                break;
            }
            frame->x[0] = process_handle_copy(
                scheduler_current_thread(), (neva_handle_t)frame->x[0],
                (uint32_t)frame->x[1]);
            break;
        }

        case SYS_IPC_ENDPOINT_CREATE: { // IPC_ENDPOINT_CREATE — endpoint for the calling process
            NevaThread* current = scheduler_current_thread();
            NevaObject* endpoint = ipc_endpoint_create(current->id);
            if (!endpoint) {
                frame->x[0] = NEVA_INVALID_HANDLE;
                break;
            }
            neva_handle_t handle = process_handle_register(
                current, endpoint, HANDLE_RIGHT_WRITE | HANDLE_RIGHT_TRANSFER);
            if (handle == NEVA_INVALID_HANDLE) {
                endpoint->vtable->destroy(endpoint);
            }
            frame->x[0] = handle;
            break;
        }

        case SYS_CREDENTIAL_MINT: { // CREDENTIAL_MINT(authority, target_pid, uid_gid)
            NevaThread* current = scheduler_current_thread();
            NevaObject* authority = process_handle_acquire_typed(
                current, (neva_handle_t)frame->x[0], HANDLE_RIGHT_WRITE,
                NEVA_OBJECT_CREDENTIAL_AUTHORITY, NULL);
            if (!authority) {
                frame->x[0] = NEVA_INVALID_HANDLE;
                break;
            }
            object_release(authority);

            uint32_t target_pid = (uint32_t)frame->x[1];
            NevaThread* target = scheduler_find_by_pid(target_pid);
            if (!target) {
                frame->x[0] = NEVA_INVALID_HANDLE;
                break;
            }
            scheduler_thread_release(target);

            uint64_t packed = frame->x[2];
            NevaObject* token = credential_mint(
                target_pid, (uint16_t)(packed >> 16), (uint16_t)packed);
            if (!token) {
                frame->x[0] = NEVA_INVALID_HANDLE;
                break;
            }
            neva_handle_t handle = process_handle_register(
                current, token, HANDLE_RIGHT_READ | HANDLE_RIGHT_TRANSFER);
            if (handle == NEVA_INVALID_HANDLE) token->vtable->destroy(token);
            frame->x[0] = handle;
            break;
        }

        case SYS_CREDENTIAL_APPLY: { // CREDENTIAL_APPLY(token)
            NevaThread* current = scheduler_current_thread();
            neva_handle_t token_handle = (neva_handle_t)frame->x[0];
            NevaObject* token = process_handle_acquire_typed(
                current, token_handle, HANDLE_RIGHT_READ,
                NEVA_OBJECT_CREDENTIAL, NULL);
            if (!token) {
                frame->x[0] = (uint64_t)-1;
                break;
            }
            int result = credential_apply(current, token);
            object_release(token);
            if (result == 0) process_handle_release(current, token_handle);
            frame->x[0] = (uint64_t)result;
            break;
        }

        case SYS_BYTE_STREAM_CREATE: {
            neva_handle_t reader = 0;
            neva_handle_t writer = 0;
            NevaStatus status = NEVA_STATUS_INVALID_ARGUMENT;
            if (frame->x[0] == 0 && frame->x[1] == 0 && frame->x[2] == 0) {
                status = byte_stream_create(scheduler_current_thread(), &reader, &writer);
            }
            frame->x[0] = (uint64_t)(int64_t)status;
            frame->x[1] = reader;
            frame->x[2] = writer;
            break;
        }

        case SYS_EVENT_CREATE: {
            uint64_t initial_count = frame->x[0];
            uint64_t maximum_count = frame->x[1];
            if (frame->x[2] != 0 || maximum_count == 0
                || initial_count > maximum_count) {
                frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
                break;
            }
            NevaEvent* event = event_create(initial_count, maximum_count);
            if (!event) {
                frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
                break;
            }
            neva_handle_t handle = process_handle_register(
                scheduler_current_thread(), &event->base, HANDLE_RIGHT_ALL);
            if (handle == NEVA_INVALID_HANDLE) {
                event->base.vtable->destroy(&event->base);
                frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
                break;
            }
            frame->x[0] = handle;
            break;
        }

        case SYS_EVENT_SIGNAL: {
            if (frame->x[0] > UINT32_MAX) {
                frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE;
                break;
            }
            NevaObject* object = process_handle_acquire_typed(
                scheduler_current_thread(), (neva_handle_t)frame->x[0],
                HANDLE_RIGHT_WRITE, NEVA_OBJECT_EVENT, NULL);
            if (!object) {
                frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE;
                break;
            }
            NevaStatus status = event_signal((NevaEvent*)object, frame->x[1]);
            object_release(object);
            frame->x[0] = (uint64_t)(int64_t)status;
            break;
        }

        case SYS_EVENT_WAIT: {
            NevaThread* current = scheduler_current_thread();
            if (frame->x[0] > UINT32_MAX || frame->x[2] > UINT32_MAX) {
                frame->x[0] = frame->x[0] > UINT32_MAX
                    ? (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE
                    : (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
                break;
            }
            NevaObject* object = process_handle_acquire_typed(
                current, (neva_handle_t)frame->x[0], HANDLE_RIGHT_READ,
                NEVA_OBJECT_EVENT, NULL);
            if (!object) {
                frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE;
                break;
            }
            int blocked = 0;
            NevaStatus status = event_wait(
                (NevaEvent*)object, current, frame->x[1], (uint32_t)frame->x[2],
                frame, &blocked);
            object_release(object);
            if (blocked) return scheduler_switch((uint64_t)frame);
            frame->x[0] = (uint64_t)(int64_t)status;
            break;
        }

        case SYS_VMO_CREATE_ANONYMOUS: {
            if (frame->x[1] > UINT32_MAX || frame->x[2] > UINT32_MAX
                || frame->x[3] != 0) {
                frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
                break;
            }
            VmProt max_prot = (VmProt)frame->x[1];
            uint32_t flags = (uint32_t)frame->x[2];
            NevaStatus status = vm_object_validate_anonymous(
                frame->x[0], max_prot, flags);
            if (status != NEVA_STATUS_OK) {
                frame->x[0] = (uint64_t)(int64_t)status;
                break;
            }
            VmObject* object = vm_object_create_anonymous(
                frame->x[0], max_prot, flags);
            if (!object) {
                frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
                break;
            }
            uint32_t rights = HANDLE_RIGHT_READ | HANDLE_RIGHT_RPC
                | HANDLE_RIGHT_TRANSFER | HANDLE_RIGHT_INSPECT;
            if ((max_prot & VM_PROT_WRITE) != 0) rights |= HANDLE_RIGHT_WRITE;
            neva_handle_t handle = process_handle_register(
                scheduler_current_thread(), &object->base, rights);
            if (handle == NEVA_INVALID_HANDLE) {
                object->base.vtable->destroy(&object->base);
                frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
                break;
            }
            frame->x[0] = handle;
            break;
        }

        case SYS_PAGER_CREATE: {
            if (frame->x[0] > UINT32_MAX) {
                frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE;
                break;
            }
            if (frame->x[2] > UINT32_MAX || frame->x[3] != 0) {
                frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
                break;
            }
            uint64_t cache_limit_pages = frame->x[1];
            uint32_t flags = (uint32_t)frame->x[2];
            NevaStatus status = pager_object_validate_create(
                cache_limit_pages, flags);
            if (status != NEVA_STATUS_OK) {
                frame->x[0] = (uint64_t)(int64_t)status;
                break;
            }
            NevaThread* current = scheduler_current_thread();
            NevaObject* port = process_handle_acquire_typed(
                current, (neva_handle_t)frame->x[0], HANDLE_RIGHT_ADMIN,
                NEVA_OBJECT_SERVICE_PORT, NULL);
            if (!port) {
                frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE;
                break;
            }
            uint32_t port_generation = 0;
            status = service_port_validate_pager_owner(
                port, current, &port_generation);
            if (status != NEVA_STATUS_OK) {
                object_release(port);
                frame->x[0] = (uint64_t)(int64_t)status;
                break;
            }
            PagerObject* pager = pager_object_create(
                port, (NevaObject*)current->service_domain,
                port_generation, cache_limit_pages);
            object_release(port);
            if (!pager) {
                frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
                break;
            }
            uint32_t rights = HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC
                | HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_ADMIN;
            neva_handle_t handle = process_handle_register(
                current, &pager->base, rights);
            if (handle == NEVA_INVALID_HANDLE) {
                pager->base.vtable->destroy(&pager->base);
                frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
                break;
            }
            frame->x[0] = handle;
            break;
        }

        case SYS_VMO_CREATE_PAGER: {
            if (frame->x[0] > UINT32_MAX) {
                frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE;
                break;
            }
            if (frame->x[2] != sizeof(NevaPagerVmObjectCreateV1)
                || frame->x[3] != 0) {
                frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
                break;
            }
            NevaThread* current = scheduler_current_thread();
            NevaObject* base = process_handle_acquire_typed(
                current, (neva_handle_t)frame->x[0], HANDLE_RIGHT_ADMIN,
                NEVA_OBJECT_PAGER, NULL);
            if (!base) {
                frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE;
                break;
            }
            NevaPagerVmObjectCreateV1 request;
            if (copy_from_user(current->address_space, &request,
                               (uintptr_t)frame->x[1], sizeof(request)) < 0) {
                object_release(base);
                frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_FAULT;
                break;
            }
            NevaStatus status = NEVA_STATUS_OK;
            VmObject* object = vm_object_create_pager(
                (PagerObject*)base, &request, &status);
            object_release(base);
            if (!object) {
                frame->x[0] = (uint64_t)(int64_t)status;
                break;
            }
            uint32_t rights = HANDLE_RIGHT_READ | HANDLE_RIGHT_RPC
                | HANDLE_RIGHT_TRANSFER | HANDLE_RIGHT_INSPECT
                | HANDLE_RIGHT_ADMIN;
            if ((object->max_prot & VM_PROT_WRITE) != 0) {
                rights |= HANDLE_RIGHT_WRITE;
            }
            if ((object->max_prot & VM_PROT_EXEC) != 0) {
                rights |= HANDLE_RIGHT_EXECUTE_MAP;
            }
            neva_handle_t handle = process_handle_register(
                current, &object->base, rights);
            if (handle == NEVA_INVALID_HANDLE) {
                object->base.vtable->destroy(&object->base);
                frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
                break;
            }
            frame->x[0] = handle;
            break;
        }

        case SYS_PAGER_SUPPLY: {
            if (frame->x[0] > UINT32_MAX || frame->x[2] > UINT32_MAX) {
                frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE;
                break;
            }
            if (frame->x[3] > USER_PAGE_SIZE) {
                frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
                break;
            }
            NevaThread* current = scheduler_current_thread();
            NevaObject* pager_base = process_handle_acquire_typed(
                current, (neva_handle_t)frame->x[0], HANDLE_RIGHT_ADMIN,
                NEVA_OBJECT_PAGER, NULL);
            NevaObject* grant_base = process_handle_acquire_typed(
                current, (neva_handle_t)frame->x[2], HANDLE_RIGHT_WRITE,
                NEVA_OBJECT_FRAME_GRANT, NULL);
            if (!pager_base || !grant_base) {
                object_release(grant_base);
                object_release(pager_base);
                frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE;
                break;
            }
            neva_handle_t grant_handle = (neva_handle_t)frame->x[2];
            NevaStatus status = pager_request_complete_supply(
                (PagerObject*)pager_base, frame->x[1],
                (FrameGrant*)grant_base, frame->x[3], current);
            object_release(grant_base);
            object_release(pager_base);
            if (status == NEVA_STATUS_OK) {
                (void)process_handle_release(current, grant_handle);
            }
            frame->x[0] = (uint64_t)(int64_t)status;
            break;
        }

        case SYS_PAGER_FAIL: {
            if (frame->x[0] > UINT32_MAX) {
                frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE;
                break;
            }
            if (frame->x[3] != 0) {
                frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
                break;
            }
            NevaThread* current = scheduler_current_thread();
            NevaObject* base = process_handle_acquire_typed(
                current, (neva_handle_t)frame->x[0], HANDLE_RIGHT_ADMIN,
                NEVA_OBJECT_PAGER, NULL);
            if (!base) {
                frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE;
                break;
            }
            NevaStatus status = pager_request_complete_failure(
                (PagerObject*)base, frame->x[1],
                (NevaStatus)(int64_t)frame->x[2], current);
            object_release(base);
            frame->x[0] = (uint64_t)(int64_t)status;
            break;
        }

        case SYS_VMO_INVALIDATE: {
            if (frame->x[0] > UINT32_MAX) {
                frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE;
                break;
            }
            if (frame->x[5] != PAGER_INVALIDATE_DISCARD_CLEAN
                && frame->x[5] != PAGER_INVALIDATE_TRUNCATE) {
                frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
                break;
            }
            if (frame->x[5] == PAGER_INVALIDATE_DISCARD_CLEAN
                && frame->x[3] != 0) {
                frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
                break;
            }
            NevaObject* base = process_handle_acquire_typed(
                scheduler_current_thread(), (neva_handle_t)frame->x[0],
                HANDLE_RIGHT_ADMIN, NEVA_OBJECT_VM_OBJECT, NULL);
            if (!base) {
                frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE;
                break;
            }
            uint64_t evicted_pages = 0;
            NevaStatus status = frame->x[5]
                    == PAGER_INVALIDATE_DISCARD_CLEAN
                ? vm_object_invalidate_clean(
                      (VmObject*)base, frame->x[1], frame->x[2], frame->x[4],
                      &evicted_pages)
                : vm_object_truncate(
                      (VmObject*)base, frame->x[1], frame->x[2], frame->x[3],
                      frame->x[4], &evicted_pages);
            object_release(base);
            frame->x[0] = (uint64_t)(int64_t)status;
            break;
        }

        case SYS_MSYNC: {
            if (frame->x[2] > UINT32_MAX
                || ((uint32_t)frame->x[2] & ~NEVA_MSYNC_FLAGS_MASK) != 0) {
                frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
                break;
            }
            uint32_t flags = (uint32_t)frame->x[2];
            NevaThread* current = scheduler_current_thread();
            NevaStatus status;
            int blocked = 0;
            if (flags == NEVA_MSYNC_ASYNC) {
                status = vm_writeback_async(
                    current, (uintptr_t)frame->x[0], frame->x[1],
                    flags, frame->x[3]);
            } else {
                status = vm_writeback_sync(
                    current, (uintptr_t)frame->x[0], frame->x[1],
                    flags, frame->x[3], frame, &blocked);
            }
            if (blocked) return scheduler_switch((uint64_t)frame);
            frame->x[0] = (uint64_t)(int64_t)status;
            break;
        }

        case SYS_PAGER_MARK_CLEAN: {
            if (frame->x[0] > UINT32_MAX) {
                frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE;
                break;
            }
            NevaStatus completion = (NevaStatus)(int64_t)frame->x[4];
            if (completion != NEVA_STATUS_OK
                && completion != NEVA_STATUS_IO) {
                frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
                break;
            }
            NevaThread* current = scheduler_current_thread();
            NevaObject* base = process_handle_acquire_typed(
                current, (neva_handle_t)frame->x[0], HANDLE_RIGHT_ADMIN,
                NEVA_OBJECT_PAGER, NULL);
            if (!base) {
                frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE;
                break;
            }
            NevaStatus status = pager_writeback_complete(
                (PagerObject*)base, frame->x[1], frame->x[2], frame->x[3],
                frame->x[5], completion, current);
            object_release(base);
            frame->x[0] = (uint64_t)(int64_t)status;
            break;
        }

        case SYS_SERVICE_CALL:
            if (service_syscall_call(frame, scheduler_current_thread(), 0, 0)) {
                return scheduler_switch((uint64_t)frame);
            }
            break;

        case SYS_SERVICE_ASYNC_CALL:
            (void)service_syscall_call(frame, scheduler_current_thread(), 1, 0);
            break;

        case SYS_SERVICE_CALL_PAIR:
            if (service_syscall_call(frame, scheduler_current_thread(), 0, 1)) {
                return scheduler_switch((uint64_t)frame);
            }
            break;

        case SYS_SERVICE_ASYNC_PAIR:
            (void)service_syscall_call(frame, scheduler_current_thread(), 1, 1);
            break;

        case SYS_SERVICE_RECV:
            if (service_syscall_recv(frame, scheduler_current_thread())) {
                return scheduler_switch((uint64_t)frame);
            }
            break;

        case SYS_SERVICE_REPLY:
            (void)service_syscall_reply(frame, scheduler_current_thread());
            break;

        case SYS_SERVICE_WAIT:
            if (service_syscall_wait(frame, scheduler_current_thread())) {
                return scheduler_switch((uint64_t)frame);
            }
            break;

        default:
            frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_NOT_SUPPORTED;
            break;

        }
    } else {
        // Fault in current thread
        NevaThread* current = scheduler_current_thread();
        int fault_signal = arm64_fault_signal(esr);

        if (current && current->address_space
            && (exception_class == 0x20 || exception_class == 0x24)) {
            uint64_t far;
            __asm__ volatile("mrs %0, far_el1" : "=r"(far));
            uint32_t fault_status = (uint32_t)(esr & 0x3FU);
            int translation_access_or_permission = (fault_status >= 0x04U
                                                     && fault_status <= 0x0FU);
            if (translation_access_or_permission) {
                if (exception_class == 0x24
                    && device_resource_handle_mmio_fault(
                        current, frame, (uintptr_t)far, esr)) {
                    return (uint64_t)frame;
                }
                VmAccessType access = exception_class == 0x20
                    ? VM_ACCESS_EXECUTE
                    : ((esr & (1ULL << 6)) != 0
                        ? VM_ACCESS_WRITE : VM_ACCESS_READ);
                int pager_blocked = 0;
                NevaStatus pager_status = vm_fault_admit_pager(
                    current, (uintptr_t)far, access, &pager_blocked);
                if (pager_status == NEVA_STATUS_OK) {
                    return pager_blocked
                        ? scheduler_switch((uint64_t)frame)
                        : (uint64_t)frame;
                }
                if (pager_status == NEVA_STATUS_WOULD_BLOCK) {
                    return scheduler_switch((uint64_t)frame);
                }
                if (pager_status != NEVA_STATUS_NOT_FOUND
                    && pager_status != NEVA_STATUS_ACCESS_DENIED) {
                    fault_signal = SIGBUS;
                }
                VmFaultResult fault_result = vm_fault_resolve(
                    current->address_space, (uintptr_t)far, access);
                if (fault_result == VM_FAULT_RESOLVED) {
                    return (uint64_t)frame;
                }
                if (fault_result == VM_FAULT_RETRY) {
                    return scheduler_switch((uint64_t)frame);
                }
                if (fault_result == VM_FAULT_NO_MEMORY) {
                    fault_signal = SIGBUS;
                }
            }
        }

        uint64_t fault_address;
        __asm__ volatile("mrs %0, far_el1" : "=r"(fault_address));
        LOG_ERROR0("Thread fault\n");
        LOG_ERROR_X("  ESR=", esr);
        LOG_ERROR_X("  EC=", (esr >> 26) & 0x3F);
        LOG_ERROR_X("  FAR=", fault_address);
        LOG_ERROR_X("  ELR=", frame->elr_el1);

        if (!current || !current->address_space) {
            panic_from_trap("missing-el0-fault-owner", frame, esr, fault_address);
        }
        // Use the same locked return path as deferred pager faults. A direct
        // pending scan could select an unrelated signal and skip its PC; a
        // plain exit would also discard the typed termination cause.
        uint64_t flags = scheduler_signal_state_lock();
        current->signals.pending |= 1U << fault_signal;
        current->signals.synchronous |= 1U << fault_signal;
        scheduler_signal_state_unlock(flags);
    }

    return signal_prepare_user_return(frame);
}

// ============================================================================
// IRQ Handler — called from irq_handler in vectors.S
// Dispatches interrupts via registered handlers.
// Returns the new stack pointer (same mechanism as scheduler_switch).
// ============================================================================
// Debug: count unhandled IRQs and last unknown INTID
volatile uint32_t g_unhandled_irq_count;
volatile uint32_t g_last_unknown_intid;
volatile uint32_t g_irq75_seen;      // INTID 75 acknowledged in handle_irq
volatile uint32_t g_irq_nontimer;    // count of non-timer (INTID!=30) IRQs

uint64_t handle_irq(TrapFrame* frame) {
    uint32_t intid = gic_acknowledge();

    CpuLocal* cl = cpulocal_get();
    cl->preempt_requested = 0;

    if (intid == 75) g_irq75_seen++;
    if (intid != 30 && intid != 1) g_irq_nontimer++;

    if (intid == 1) {
        cl->preempt_requested = 1;
        gic_end_of_interrupt(intid);
        extern volatile int g_scheduler_active;
        if (g_scheduler_active && cl->current_thread) {
            return scheduler_switch((uint64_t)frame);
        }
        return (uint64_t)frame;
    }

    // Check if handler exists before dispatch
    extern int irq_has_handler(uint32_t intid);
    if (!irq_has_handler(intid)) {
        g_unhandled_irq_count++;
        g_last_unknown_intid = intid;
    }

    irq_dispatch(intid);
    gic_end_of_interrupt(intid);

    if (cl->preempt_requested) {
        cl->preempt_requested = 0;
        // Don't switch threads before the scheduler is formally started.
        // During kernel init, virtio-blk enables IRQs, so the timer can
        // fire before scheduler_start() — prevent premature context switch.
        extern volatile int g_scheduler_active;
        if (g_scheduler_active && cl->current_thread) {
            return scheduler_switch((uint64_t)frame);
        }
    }

    return (uint64_t)frame;
}
