#include "legacy_backend.h"

#include "libneva.h"

static InitStatus legacy_start(void* context, const InitManifest* manifest,
                               uint16_t unit_index, uint32_t generation,
                               uint64_t* process_cookie) {
    (void)context;
    (void)generation;
    if (!manifest || !process_cookie || unit_index >= manifest->unit_count) {
        return INIT_STATUS_INVALID_ARGUMENT;
    }
    const InitUnit* unit = &manifest->units[unit_index];
    const char* executable = init_manifest_string(manifest, unit->executable);
    const char* argv = init_manifest_string(manifest, unit->argv);
    if (!executable || !argv) return INIT_STATUS_CORRUPT;

    uint64_t pid = sys_spawn_argv(
        executable, unit->argv.length == 0 ? NULL : argv, unit->argv.length);
    if (pid == 0 || pid == (uint64_t)-1 || pid > UINT32_MAX) {
        return INIT_STATUS_BACKEND;
    }
    *process_cookie = pid;
    return INIT_STATUS_OK;
}

static InitStatus legacy_request_stop(void* context, uint16_t unit,
                                      uint32_t generation,
                                      uint64_t process_cookie, int force) {
    (void)context;
    (void)unit;
    (void)generation;
    if (process_cookie == 0 || process_cookie > UINT32_MAX) {
        return INIT_STATUS_INVALID_ARGUMENT;
    }
    return sys_kill((uint32_t)process_cookie, force ? SIGKILL : SIGTERM) == 0
        ? INIT_STATUS_OK : INIT_STATUS_BACKEND;
}

static const InitBackendVTable legacy_vtable = {
    .start = legacy_start,
    .request_stop = legacy_request_stop,
};

InitBackend initd_legacy_backend(void) {
    InitBackend backend = {
        .vtable = &legacy_vtable,
        .context = NULL,
    };
    return backend;
}
