#pragma once

#include "pager.h"
#include "service.h"
#include "thread.h"

typedef struct NevaProcessObject NevaProcessObject;
typedef struct NevaServiceDomain NevaServiceDomain;

typedef void (*ServiceKernelCallCompletion)(void* context,
                                            NevaStatus status,
                                            NevaThread* server);

void service_runtime_init(void);
void service_runtime_set_init_recovery(void (*handler)(void));
int service_runtime_is_bootstrap_init(const NevaThread* thread);
int service_bootstrap_init_process(NevaThread* thread,
                                   NevaObject* boot_bundle);
NevaStatus service_bootstrap_catalog_publish(NevaThread* thread,
                                             NevaObject* object,
                                             uint32_t rights);
NevaObject* service_bootstrap_catalog_lookup(uint32_t* rights);
void service_bootstrap_catalog_release_owner(uint32_t process_id);
NevaStatus service_read_executable(NevaObject* object, void** output,
                                   uint32_t* output_size);

// Scheduler lifecycle hooks. They never retain a scheduler pointer after the
// resource-release hook drops the kernel's Process reference.
void service_process_stopped(NevaThread* thread, int exit_status);
void service_process_resources_released(NevaThread* thread);
NevaStatus service_domain_reserve_handles(NevaThread* thread, uint32_t count);
void service_domain_release_handles(NevaThread* thread, uint32_t count);
NevaStatus service_port_validate_pager_owner(
    NevaObject* object, const NevaThread* caller,
    uint32_t* generation_out);
NevaStatus service_port_enqueue_pager_fault(
    NevaObject* object, uint32_t expected_generation,
    const NevaPagerFaultV1* fault, NevaObject* frame_grant,
    ServiceKernelCallCompletion completion, void* context);
NevaStatus service_port_cancel_pager_fault(NevaObject* object,
                                           uint64_t fault_cookie);

// Stable-port syscalls. A return value of one means the caller was blocked and
// the trap handler must switch; zero means frame->x[0...] already holds output.
int service_syscall_call(TrapFrame* frame, NevaThread* caller, int asynchronous,
                         int paired_transfer);
int service_syscall_recv(TrapFrame* frame, NevaThread* server);
int service_syscall_reply(TrapFrame* frame, NevaThread* server);
int service_syscall_wait(TrapFrame* frame, NevaThread* caller);
int service_wait_timed_out(NevaThread* caller, BlockReason reason);
