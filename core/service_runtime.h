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
int service_bootstrap_create_devmgr_channel(NevaObject** port_out,
                                            NevaObject** remote_out);
int service_bootstrap_devd_process(NevaThread* thread,
                                   NevaObject* boot_bundle,
                                   NevaObject* devmgr_port);
int service_bootstrap_init_process(NevaThread* thread,
                                   NevaObject* boot_bundle,
                                   NevaObject* devmgr_remote);
NevaStatus service_bootstrap_catalog_publish(NevaThread* thread,
                                             NevaObject* object,
                                             uint32_t rights);
NevaObject* service_bootstrap_catalog_lookup(uint32_t* rights);
void service_bootstrap_catalog_release_owner(uint32_t process_id);
NevaStatus service_read_boot_image(NevaObject* object, void** output,
                                   uint32_t* output_size);

// Scheduler lifecycle hooks. They never retain a scheduler pointer after the
// resource-release hook drops the kernel's Process reference.
void service_process_stopped(NevaThread* thread, int exit_status);
void service_process_exec_committed(NevaThread* thread);
void service_process_refresh_job_control(NevaThread* thread);
void service_process_resources_released(NevaThread* thread);
int service_process_identity_matches(const NevaThread* thread,
                                     uint32_t process_generation,
                                     uint64_t process_group_id,
                                     uint32_t process_group_generation);
int service_process_wait_matches(const NevaThread* thread,
                                 uint32_t selector_type,
                                 uint64_t selector_id,
                                 uint32_t selector_generation);
uint32_t service_process_generation(const NevaThread* thread);
NevaStatus service_wait_selector_identity(NevaObject* selector,
                                          uint32_t* type_out,
                                          uint64_t* id_out,
                                          uint32_t* generation_out);
uint64_t service_process_record_transition(NevaThread* thread,
                                           uint32_t state,
                                           uint32_t transition);
void service_process_signal_state(NevaThread* thread);
NevaStatus service_process_prepare_fork(NevaThread* parent,
                                        NevaThread* child,
                                        int start_suspended,
                                        neva_handle_t* parent_process_handle);
void service_process_abort_fork(NevaThread* parent, NevaThread* child,
                                neva_handle_t parent_process_handle);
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
[[gnu::noinline]] int service_syscall_call(TrapFrame* frame, NevaThread* caller,
                                           int asynchronous, int paired_transfer);
[[gnu::noinline]] int service_syscall_recv(TrapFrame* frame, NevaThread* server);
[[gnu::noinline]] void service_syscall_recv_resume(TrapFrame* frame, NevaThread* server);
[[gnu::noinline]] int service_syscall_reply(TrapFrame* frame, NevaThread* server);
[[gnu::noinline]] int service_syscall_wait(TrapFrame* frame, NevaThread* caller);
int service_wait_timed_out(NevaThread* caller, BlockReason reason);
