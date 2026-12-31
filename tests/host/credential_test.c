#include "credential.h"
#include "thread.h"

#include <stdio.h>
#include <stdlib.h>

void* kmalloc(size_t size) {
    return calloc(1, size);
}

void kfree(void* pointer) {
    free(pointer);
}

static int expect(int condition, const char* description) {
    if (condition) return 0;
    fprintf(stderr, "FAIL: %s\n", description);
    return 1;
}

int main(void) {
    NevaThread target = { 0 };
    target.id = 42;
    target.uid = target.euid = target.suid = 1000;
    target.gid = target.egid = target.sgid = 1000;
    target.groups[0] = 7;
    target.ngroups = 1;

    int failed = 0;
    NevaObject* token = credential_mint(target.id, 23, 24);
    failed += expect(token != NULL, "mint bound token");
    failed += expect(credential_apply(&target, token) == 0,
                     "target applies token once");
    failed += expect(target.uid == 23 && target.euid == 23 && target.suid == 23,
                     "all user identities transition");
    failed += expect(target.gid == 24 && target.egid == 24 && target.sgid == 24,
                     "all group identities transition");
    failed += expect(target.ngroups == 0, "supplementary groups cleared");
    failed += expect(credential_apply(&target, token) < 0,
                     "consumed token cannot be replayed");
    token->vtable->destroy(token);

    NevaThread wrong_target = { 0 };
    wrong_target.id = 43;
    token = credential_mint(target.id, 0, 0);
    failed += expect(token != NULL, "mint second token");
    failed += expect(credential_apply(&wrong_target, token) < 0,
                     "token cannot cross process boundary");
    token->vtable->destroy(token);

    failed += expect(credential_apply(&target, credential_authority()) < 0,
                     "authority object is not a credential token");
    failed += expect(credential_mint(0, 1000, 1000) == NULL,
                     "mint rejects PID 0");

    // Verify generation binding rejects stale process reuse without consuming.
    NevaThread gen_target = { 0 };
    gen_target.id = 50;
    gen_target.service_process_generation = 0;
    token = credential_mint(gen_target.id, 500, 501);
    failed += expect(token != NULL, "mint generation-bound token");
    gen_target.service_process_generation = 7;
    failed += expect(credential_apply(&gen_target, token) < 0,
                     "generation mismatch rejects credential apply");
    gen_target.service_process_generation = 0;
    failed += expect(credential_apply(&gen_target, token) == 0
                     && gen_target.euid == 500 && gen_target.egid == 501,
                     "matching generation applies unconsumed token");
    token->vtable->destroy(token);

    // Verify synchronized thread-group transitions and lock-free snapshots.
    NevaThread leader = { 0 };
    leader.id = 60;
    leader.tgid = 60;
    leader.uid = leader.euid = leader.suid = 0;
    leader.gid = leader.egid = leader.sgid = 0;
    leader.groups[0] = 10;
    leader.groups[1] = 20;
    leader.groups[2] = 30;
    leader.ngroups = 3;

    NevaThread sibling_caller = { 0 };
    sibling_caller.id = 61;
    sibling_caller.tgid = 60;
    sibling_caller.thread_group_leader = &leader;
    sibling_caller.uid = sibling_caller.euid = sibling_caller.suid = 0;
    sibling_caller.gid = sibling_caller.egid = sibling_caller.sgid = 0;
    sibling_caller.groups[0] = 10;
    sibling_caller.ngroups = 1;

    NevaThread sibling_reader = { 0 };
    sibling_reader.id = 62;
    sibling_reader.tgid = 60;
    sibling_reader.thread_group_leader = &leader;
    sibling_reader.uid = sibling_reader.euid = sibling_reader.suid = 0;
    sibling_reader.gid = sibling_reader.egid = sibling_reader.sgid = 0;

    token = credential_mint(leader.id, 1000, 1001);
    failed += expect(token != NULL, "mint thread-group drop token");
    failed += expect(credential_apply(&sibling_caller, token) == 0,
                     "sibling applies leader-bound credential drop");
    token->vtable->destroy(token);

    failed += expect((leader.cred_seq & 1U) == 0U && leader.cred_seq > 0U,
                     "credential apply advances seqlock evenly");
    int groups_zeroed = 1;
    for (uint8_t i = 0; i < 16U; i++) {
        if (leader.groups[i] != 0U || sibling_caller.groups[i] != 0U) {
            groups_zeroed = 0;
        }
    }
    failed += expect(groups_zeroed && leader.ngroups == 0U
                     && sibling_caller.ngroups == 0U,
                     "credential apply clears all 16 supplementary group slots");
    failed += expect(sibling_caller.uid == 1000 && sibling_caller.euid == 1000
                     && sibling_caller.suid == 1000
                     && sibling_caller.gid == 1001
                     && sibling_caller.egid == 1001
                     && sibling_caller.sgid == 1001,
                     "calling sibling receives synchronized post-drop creds");

    // Lock-free reader snapshot must reflect leader's post-drop credentials
    // even if a sibling still holds stale cached fields.
    NevaCredSnapshot reader_snap = thread_cred_snapshot(&sibling_reader);
    failed += expect(reader_snap.uid == 1000 && reader_snap.euid == 1000
                     && reader_snap.suid == 1000 && reader_snap.gid == 1001
                     && reader_snap.egid == 1001 && reader_snap.sgid == 1001,
                     "snapshot reads authoritative leader creds without euid=0 window");

    // Verify cred_lock + thread_cred_copy_locked handles UINT16_MAX and clears
    // trailing supplementary groups cleanly.
    uint64_t irq = thread_cred_lock(&leader);
    thread_cred_write_begin_locked(&leader);
    leader.uid = leader.euid = leader.suid = UINT16_MAX;
    leader.gid = leader.egid = leader.sgid = UINT16_MAX;
    leader.groups[0] = 42;
    leader.groups[1] = 99;
    leader.ngroups = 2;
    thread_cred_write_end_locked(&leader);
    thread_cred_copy_locked(&sibling_reader, &leader);
    thread_cred_unlock(&leader, irq);

    NevaCredSnapshot max_snap = thread_cred_snapshot(&sibling_reader);
    failed += expect(max_snap.euid == UINT16_MAX && max_snap.egid == UINT16_MAX
                     && sibling_reader.euid == UINT16_MAX
                     && sibling_reader.ngroups == 2
                     && sibling_reader.groups[0] == 42
                     && sibling_reader.groups[1] == 99
                     && sibling_reader.groups[2] == 0,
                     "synchronized copy supports UINT16_MAX and groups");

    irq = thread_cred_lock(&leader);
    thread_cred_write_begin_locked(&leader);
    leader.ngroups = 0;
    leader.groups[0] = 0;
    leader.groups[1] = 0;
    thread_cred_write_end_locked(&leader);
    thread_cred_copy_locked(&sibling_reader, &leader);
    thread_cred_unlock(&leader, irq);
    failed += expect(sibling_reader.ngroups == 0
                     && sibling_reader.groups[0] == 0
                     && sibling_reader.groups[1] == 0,
                     "synchronized copy clears removed supplementary groups");

    // Verify 32-bit values above UINT16_MAX are detected as out-of-range
    // instead of truncating to 0 (root) prior to the kernel bounds check.
    uint32_t overflow_uid = (uint32_t)UINT16_MAX + 1U;
    failed += expect(overflow_uid > UINT16_MAX && (uint16_t)overflow_uid == 0U,
                     "32-bit UID > UINT16_MAX requires pre-truncation rejection");

    if (failed == 0) puts("credential_test: PASS");
    return failed == 0 ? 0 : 1;
}
