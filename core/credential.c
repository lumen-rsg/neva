#include "credential.h"

#include "thread.h"

#include <stddef.h>
#include <stdint.h>

typedef struct {
    NevaObject base;
} CredentialAuthority;

typedef struct {
    NevaObject base;
    uint32_t target_pid;
    uint16_t uid;
    uint16_t gid;
    uint8_t consumed;
} CredentialToken;

extern void* kmalloc(size_t size);
extern void kfree(void* ptr);

static uint64_t credential_no_rpc(NevaObject* obj, const NevaMessage* msg) {
    (void)obj;
    (void)msg;
    return (uint64_t)-1;
}

static const char* credential_authority_type(NevaObject* obj) {
    (void)obj;
    return "credential_authority";
}

static const INevaObjectVTable credential_authority_vtable = {
    .destroy = NULL,
    .get_type = credential_authority_type,
    .rpc = credential_no_rpc,
};

static const char* credential_token_type(NevaObject* obj) {
    (void)obj;
    return "credential";
}

static void credential_token_destroy(NevaObject* obj) {
    kfree(obj);
}

static const INevaObjectVTable credential_token_vtable = {
    .destroy = credential_token_destroy,
    .get_type = credential_token_type,
    .rpc = credential_no_rpc,
};

NevaObject* credential_authority(void) {
    static CredentialAuthority authority;
    static int initialized;
    if (!initialized) {
        object_init_typed(&authority.base, &credential_authority_vtable,
                          NEVA_OBJECT_CREDENTIAL_AUTHORITY);
        initialized = 1;
    }
    return &authority.base;
}

NevaObject* credential_mint(uint32_t target_pid, uint16_t uid, uint16_t gid) {
    if (target_pid == 0) return NULL;

    CredentialToken* token = (CredentialToken*)kmalloc(sizeof(CredentialToken));
    if (!token) return NULL;
    object_init_typed(&token->base, &credential_token_vtable,
                      NEVA_OBJECT_CREDENTIAL);
    token->target_pid = target_pid;
    token->uid = uid;
    token->gid = gid;
    token->consumed = 0;
    return &token->base;
}

int credential_apply(NevaThread* caller, NevaObject* obj) {
    if (!caller || !obj || obj->type != NEVA_OBJECT_CREDENTIAL) return -1;
    CredentialToken* token = (CredentialToken*)obj;
    if (token->consumed || token->target_pid != caller->id) return -1;

    token->consumed = 1;
    caller->uid = token->uid;
    caller->euid = token->uid;
    caller->suid = token->uid;
    caller->gid = token->gid;
    caller->egid = token->gid;
    caller->sgid = token->gid;
    caller->ngroups = 0;
    return 0;
}
