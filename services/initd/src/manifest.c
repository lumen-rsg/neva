#include "initd/manifest.h"

// The wire format is decoded byte-wise. Initd must not depend on host packing,
// alignment, or endianness when validating an untrusted manifest.

#define HEADER_CRC_OFFSET 12U

static uint16_t read_le16(const uint8_t* bytes) {
    return (uint16_t)bytes[0] | ((uint16_t)bytes[1] << 8);
}

static uint32_t read_le32(const uint8_t* bytes) {
    return (uint32_t)bytes[0]
        | ((uint32_t)bytes[1] << 8)
        | ((uint32_t)bytes[2] << 16)
        | ((uint32_t)bytes[3] << 24);
}

static uint64_t read_le64(const uint8_t* bytes) {
    uint64_t low = read_le32(bytes);
    uint64_t high = read_le32(bytes + 4);
    return low | (high << 32);
}

uint32_t init_manifest_crc32(const void* data, size_t size) {
    if (!data) return 0;

    const uint8_t* bytes = (const uint8_t*)data;
    uint32_t crc = UINT32_MAX;
    for (size_t i = 0; i < size; i++) {
        uint8_t value = (i >= HEADER_CRC_OFFSET
                         && i < HEADER_CRC_OFFSET + sizeof(uint32_t))
            ? 0 : bytes[i];
        crc ^= value;
        for (unsigned bit = 0; bit < 8; bit++) {
            uint32_t mask = (uint32_t)-(int32_t)(crc & 1U);
            crc = (crc >> 1) ^ (0xEDB88320U & mask);
        }
    }
    return ~crc;
}

static int checked_region(uint32_t offset, uint32_t count, uint32_t stride,
                          uint32_t total_size, uint32_t* end_out) {
    if (stride != 0 && count > (UINT32_MAX - offset) / stride) return 0;
    uint32_t end = offset + count * stride;
    if (end > total_size) return 0;
    *end_out = end;
    return 1;
}

static int valid_name_byte(uint8_t byte) {
    return (byte >= 'a' && byte <= 'z')
        || (byte >= 'A' && byte <= 'Z')
        || (byte >= '0' && byte <= '9')
        || byte == '.' || byte == '_' || byte == '-'
        || byte == '@' || byte == ':';
}

static int validate_string(const uint8_t* strings, uint32_t string_bytes,
                           InitStringRef reference, uint16_t maximum,
                           int name_only, int allow_empty) {
    if (reference.length == 0) {
        return allow_empty && reference.offset < string_bytes
            && strings[reference.offset] == 0;
    }
    if (reference.length > maximum || reference.offset >= string_bytes
        || reference.length >= string_bytes - reference.offset) {
        return 0;
    }
    if (strings[reference.offset + reference.length] != 0) return 0;

    for (uint16_t i = 0; i < reference.length; i++) {
        uint8_t byte = strings[reference.offset + i];
        if (name_only) {
            if (!valid_name_byte(byte)) return 0;
        } else if (byte < 0x20U || byte > 0x7EU) {
            return 0;
        }
    }
    return 1;
}

static int validate_absolute_path(const uint8_t* strings,
                                  InitStringRef reference, int allow_empty) {
    if (reference.length == 0) return allow_empty;
    const uint8_t* path = strings + reference.offset;
    if (path[0] != '/' || (reference.length > 1
                           && path[reference.length - 1] == '/')) {
        return 0;
    }

    uint16_t component_start = 1;
    for (uint16_t index = 1; index <= reference.length; index++) {
        if (index != reference.length && path[index] != '/') continue;
        uint16_t component_length = index - component_start;
        if (component_length == 0 && reference.length != 1) return 0;
        if (component_length == 1 && path[component_start] == '.') return 0;
        if (component_length == 2 && path[component_start] == '.'
            && path[component_start + 1] == '.') {
            return 0;
        }
        component_start = index + 1;
    }
    return 1;
}

static int refs_equal(const uint8_t* strings, InitStringRef left,
                      InitStringRef right) {
    if (left.length != right.length) return 0;
    for (uint16_t i = 0; i < left.length; i++) {
        if (strings[left.offset + i] != strings[right.offset + i]) return 0;
    }
    return 1;
}

static int valid_unit_kind(uint8_t kind) {
    return kind >= INIT_UNIT_SERVICE && kind <= INIT_UNIT_TARGET;
}

static int valid_edge_type(uint8_t type) {
    return type >= INIT_EDGE_REQUIRES && type <= INIT_EDGE_ON_FAILURE;
}

static int valid_capability_kind(uint8_t kind) {
    return kind >= INIT_CAPABILITY_REQUIRE
        && kind <= INIT_CAPABILITY_CREDENTIAL;
}

static int valid_fs_kind(uint8_t kind) {
    return kind >= INIT_FS_READ_ONLY && kind <= INIT_FS_READ_ONLY_NOEXEC;
}

static InitStringRef decode_ref(const uint8_t* bytes) {
    InitStringRef reference = {
        .offset = read_le32(bytes),
        .length = read_le16(bytes + 4),
    };
    return reference;
}

static InitStatus decode_units(const uint8_t* bytes, InitManifest* manifest) {
    for (uint16_t index = 0; index < manifest->unit_count; index++) {
        const uint8_t* record = bytes + (size_t)index * INITD_MANIFEST_UNIT_SIZE;
        InitUnit* unit = &manifest->units[index];

        unit->name = decode_ref(record);
        unit->kind = (InitUnitKind)record[6];
        unit->service_type = (InitServiceType)record[7];
        unit->executable = decode_ref(record + 8);
        unit->flags = read_le16(record + 14);
        unit->argv = decode_ref(record + 16);
        unit->restart = (InitRestartPolicy)record[22];
        unit->critical_action = (InitCriticalAction)record[23];
        unit->start_timeout_ms = read_le32(record + 24);
        unit->stop_timeout_ms = read_le32(record + 28);
        unit->watchdog_ms = read_le32(record + 32);
        unit->restart_delay_ms = read_le32(record + 36);
        unit->restart_backoff_max_ms = read_le32(record + 40);
        unit->start_limit_interval_ms = read_le32(record + 44);
        unit->stable_ready_ms = read_le32(record + 48);
        unit->start_limit_burst = read_le16(record + 52);
        unit->root_mode = (InitRootMode)record[54];
        unit->private_tmp = record[55];
        unit->root_name = decode_ref(record + 56);

        if (read_le16(record + 62) != 0
            || !valid_unit_kind((uint8_t)unit->kind)
            || !validate_string(manifest->strings, manifest->string_bytes,
                                unit->name, INITD_MAX_NAME, 1, 0)
            || !validate_string(manifest->strings, manifest->string_bytes,
                                unit->executable, INITD_MAX_EXEC, 0,
                                unit->kind != INIT_UNIT_SERVICE)
            || !validate_string(manifest->strings, manifest->string_bytes,
                                unit->argv, INITD_MAX_ARGV, 0, 1)
            || (unit->flags & ~INITD_UNIT_FLAGS_MASK) != 0
            || unit->root_mode > INIT_ROOT_NAMED || unit->private_tmp > 1
            || !validate_string(manifest->strings, manifest->string_bytes,
                                unit->root_name, INITD_MAX_NAME, 1,
                                unit->root_mode != INIT_ROOT_NAMED)
            || (unit->root_mode == INIT_ROOT_NAMED
                && unit->root_name.length == 0)
            || (unit->root_mode != INIT_ROOT_NAMED
                && unit->root_name.length != 0)
            || unit->critical_action > INIT_CRITICAL_HALT
            || ((unit->flags & INITD_UNIT_FLAG_CRITICAL) == 0
                && unit->critical_action != INIT_CRITICAL_NONE)
            || ((unit->flags & INITD_UNIT_FLAG_CRITICAL) != 0
                && unit->critical_action == INIT_CRITICAL_NONE)) {
            return INIT_STATUS_CORRUPT;
        }

        if (unit->kind == INIT_UNIT_SERVICE) {
            if ((unit->service_type != INIT_SERVICE_SIMPLE
                 && unit->service_type != INIT_SERVICE_NOTIFY)
                || unit->restart > INIT_RESTART_ALWAYS
                || unit->start_timeout_ms == 0
                || unit->stop_timeout_ms == 0
                || unit->start_timeout_ms > INITD_MAX_TIMEOUT_MS
                || unit->stop_timeout_ms > INITD_MAX_TIMEOUT_MS
                || unit->watchdog_ms > INITD_MAX_TIMEOUT_MS
                || unit->restart_delay_ms > INITD_MAX_TIMEOUT_MS
                || unit->restart_backoff_max_ms > INITD_MAX_TIMEOUT_MS
                || unit->start_limit_interval_ms > INITD_MAX_TIMEOUT_MS
                || unit->stable_ready_ms > INITD_MAX_TIMEOUT_MS
                || unit->start_limit_burst == 0
                || (unit->restart_backoff_max_ms != 0
                    && unit->restart_backoff_max_ms
                        < unit->restart_delay_ms)) {
                return INIT_STATUS_CORRUPT;
            }
        } else if (unit->service_type != 0 || unit->restart != INIT_RESTART_NO
                   || unit->watchdog_ms != 0) {
            return INIT_STATUS_CORRUPT;
        }

        for (uint16_t prior = 0; prior < index; prior++) {
            if (refs_equal(manifest->strings, manifest->units[prior].name,
                           unit->name)) {
                return INIT_STATUS_ALREADY_EXISTS;
            }
        }
    }
    return INIT_STATUS_OK;
}

static InitStatus decode_edges(const uint8_t* bytes, InitManifest* manifest) {
    uint8_t per_type[INITD_MAX_UNITS][INIT_EDGE_ON_FAILURE + 1] = { { 0 } };
    for (uint16_t index = 0; index < manifest->edge_count; index++) {
        const uint8_t* record = bytes + (size_t)index * INITD_MANIFEST_EDGE_SIZE;
        InitEdge* edge = &manifest->edges[index];
        edge->source = read_le16(record);
        edge->target = read_le16(record + 2);
        edge->type = (InitEdgeType)record[4];

        if (record[5] != 0 || record[6] != 0 || record[7] != 0
            || edge->source >= manifest->unit_count
            || edge->target >= manifest->unit_count
            || edge->source == edge->target
            || !valid_edge_type((uint8_t)edge->type)
            || ++per_type[edge->source][edge->type]
                > INITD_MAX_DEPENDENCIES_PER_TYPE) {
            return INIT_STATUS_CORRUPT;
        }
        for (uint16_t prior = 0; prior < index; prior++) {
            const InitEdge* other = &manifest->edges[prior];
            if (other->source == edge->source && other->target == edge->target
                && other->type == edge->type) {
                return INIT_STATUS_ALREADY_EXISTS;
            }
        }
    }
    return INIT_STATUS_OK;
}

static InitStatus decode_capabilities(const uint8_t* bytes,
                                      InitManifest* manifest) {
    uint16_t per_unit[INITD_MAX_UNITS] = { 0 };
    for (uint16_t index = 0; index < manifest->capability_count; index++) {
        const uint8_t* record = bytes
            + (size_t)index * INITD_MANIFEST_CAPABILITY_SIZE;
        InitCapability* capability = &manifest->capabilities[index];
        capability->unit = read_le16(record);
        capability->kind = (InitCapabilityKind)record[2];
        capability->flags = record[3];
        capability->name = decode_ref(record + 4);
        capability->provider = decode_ref(record + 12);
        capability->rights = read_le32(record + 20);

        if (read_le16(record + 10) != 0 || read_le16(record + 18) != 0
            || capability->unit >= manifest->unit_count
            || !valid_capability_kind((uint8_t)capability->kind)
            || (capability->flags & ~INITD_CAPABILITY_FLAGS_MASK) != 0
            || capability->rights == 0
            || (capability->rights & ~INITD_RIGHTS_MASK) != 0
            || !validate_string(manifest->strings, manifest->string_bytes,
                                capability->name, INITD_MAX_NAME, 1, 0)
            || !validate_string(manifest->strings, manifest->string_bytes,
                                capability->provider, INITD_MAX_EXEC, 0, 0)
            || ++per_unit[capability->unit]
                > INITD_MAX_CAPABILITIES_PER_UNIT) {
            return INIT_STATUS_CORRUPT;
        }
        for (uint16_t prior = 0; prior < index; prior++) {
            const InitCapability* other = &manifest->capabilities[prior];
            if (other->unit == capability->unit
                && refs_equal(manifest->strings, other->name,
                              capability->name)) {
                return INIT_STATUS_ALREADY_EXISTS;
            }
        }
    }
    return INIT_STATUS_OK;
}

static InitStatus decode_fs_rules(const uint8_t* bytes,
                                  InitManifest* manifest) {
    uint16_t per_unit[INITD_MAX_UNITS] = { 0 };
    for (uint16_t index = 0; index < manifest->fs_rule_count; index++) {
        const uint8_t* record = bytes
            + (size_t)index * INITD_MANIFEST_FS_RULE_SIZE;
        InitFsRule* rule = &manifest->fs_rules[index];
        rule->unit = read_le16(record);
        rule->kind = (InitFsRuleKind)record[2];
        rule->flags = record[3];
        rule->source = decode_ref(record + 4);
        rule->target = decode_ref(record + 12);
        rule->quota_bytes = read_le64(record + 20);
        rule->rights = read_le32(record + 28);

        if (read_le16(record + 10) != 0 || read_le16(record + 18) != 0
            || rule->unit >= manifest->unit_count
            || !valid_fs_kind((uint8_t)rule->kind)
            || (rule->flags & ~INITD_FS_FLAGS_MASK) != 0
            || !validate_string(manifest->strings, manifest->string_bytes,
                                rule->source, INITD_MAX_EXEC, 0, 1)
            || !validate_string(manifest->strings, manifest->string_bytes,
                                rule->target, INITD_MAX_EXEC, 0, 0)
            || !validate_absolute_path(manifest->strings, rule->source, 1)
            || !validate_absolute_path(manifest->strings, rule->target, 0)
            || rule->rights == 0 || (rule->rights & ~INITD_RIGHTS_MASK) != 0
            || ++per_unit[rule->unit] > INITD_MAX_FS_RULES_PER_UNIT) {
            return INIT_STATUS_CORRUPT;
        }
    }
    return INIT_STATUS_OK;
}

InitStatus init_manifest_parse(const void* data, size_t size,
                               InitManifest* manifest) {
    if (!data || !manifest) return INIT_STATUS_INVALID_ARGUMENT;
    if (size < INITD_MANIFEST_HEADER_SIZE || size > UINT32_MAX) {
        return INIT_STATUS_BOUNDS;
    }

    const uint8_t* bytes = (const uint8_t*)data;
    uint32_t total_size = read_le32(bytes + 8);
    uint16_t unit_count = read_le16(bytes + 16);
    uint16_t edge_count = read_le16(bytes + 18);
    uint16_t capability_count = read_le16(bytes + 20);
    uint16_t fs_rule_count = read_le16(bytes + 22);
    uint32_t string_bytes = read_le32(bytes + 32);
    uint32_t units_offset = read_le32(bytes + 36);
    uint32_t edges_offset = read_le32(bytes + 40);
    uint32_t capabilities_offset = read_le32(bytes + 44);
    uint32_t fs_rules_offset = read_le32(bytes + 48);
    uint32_t strings_offset = read_le32(bytes + 52);

    if (read_le32(bytes) != INITD_MANIFEST_MAGIC
        || read_le16(bytes + 4) != INITD_MANIFEST_VERSION
        || read_le16(bytes + 6) != INITD_MANIFEST_HEADER_SIZE
        || total_size != size || unit_count == 0
        || unit_count > INITD_MAX_UNITS || edge_count > INITD_MAX_EDGES
        || capability_count > INITD_MAX_CAPABILITIES
        || fs_rule_count > INITD_MAX_FS_RULES
        || string_bytes == 0 || string_bytes > INITD_MAX_STRING_BYTES
        || read_le16(bytes + 24) != INITD_MANIFEST_UNIT_SIZE
        || read_le16(bytes + 26) != INITD_MANIFEST_EDGE_SIZE
        || read_le16(bytes + 28) != INITD_MANIFEST_CAPABILITY_SIZE
        || read_le16(bytes + 30) != INITD_MANIFEST_FS_RULE_SIZE
        || read_le32(bytes + 56) != 0 || read_le32(bytes + 60) != 0
        || read_le32(bytes + 64) != 0 || read_le32(bytes + 68) != 0
        || read_le32(bytes + HEADER_CRC_OFFSET)
            != init_manifest_crc32(data, size)) {
        return INIT_STATUS_CORRUPT;
    }

    uint32_t units_end = 0;
    uint32_t edges_end = 0;
    uint32_t capabilities_end = 0;
    uint32_t fs_rules_end = 0;
    if (units_offset != INITD_MANIFEST_HEADER_SIZE
        || !checked_region(units_offset, unit_count,
                           INITD_MANIFEST_UNIT_SIZE, total_size, &units_end)
        || edges_offset != units_end
        || !checked_region(edges_offset, edge_count,
                           INITD_MANIFEST_EDGE_SIZE, total_size, &edges_end)
        || capabilities_offset != edges_end
        || !checked_region(capabilities_offset, capability_count,
                           INITD_MANIFEST_CAPABILITY_SIZE, total_size,
                           &capabilities_end)
        || fs_rules_offset != capabilities_end
        || !checked_region(fs_rules_offset, fs_rule_count,
                           INITD_MANIFEST_FS_RULE_SIZE, total_size,
                           &fs_rules_end)
        || strings_offset != fs_rules_end
        || strings_offset > total_size
        || string_bytes != total_size - strings_offset
        || bytes[strings_offset] != 0) {
        return INIT_STATUS_CORRUPT;
    }

    manifest->blob = bytes;
    manifest->blob_size = size;
    manifest->strings = bytes + strings_offset;
    manifest->string_bytes = string_bytes;
    manifest->unit_count = unit_count;
    manifest->edge_count = edge_count;
    manifest->capability_count = capability_count;
    manifest->fs_rule_count = fs_rule_count;

    InitStatus status = decode_units(bytes + units_offset, manifest);
    if (status != INIT_STATUS_OK) return status;
    status = decode_edges(bytes + edges_offset, manifest);
    if (status != INIT_STATUS_OK) return status;
    status = decode_capabilities(bytes + capabilities_offset, manifest);
    if (status != INIT_STATUS_OK) return status;
    return decode_fs_rules(bytes + fs_rules_offset, manifest);
}

const char* init_manifest_string(const InitManifest* manifest,
                                 InitStringRef reference) {
    if (!manifest || !manifest->strings || reference.offset >= manifest->string_bytes
        || reference.length >= manifest->string_bytes - reference.offset
        || manifest->strings[reference.offset + reference.length] != 0) {
        return NULL;
    }
    return (const char*)manifest->strings + reference.offset;
}

int init_manifest_string_equals(const InitManifest* manifest,
                                InitStringRef reference, const char* text) {
    if (!manifest || !text) return 0;
    const char* value = init_manifest_string(manifest, reference);
    if (!value) return 0;
    uint16_t index = 0;
    while (index < reference.length && text[index] != '\0') {
        if (value[index] != text[index]) return 0;
        index++;
    }
    return index == reference.length && text[index] == '\0';
}

int init_manifest_find_unit(const InitManifest* manifest, const char* name) {
    if (!manifest || !name) return -1;
    for (uint16_t index = 0; index < manifest->unit_count; index++) {
        if (init_manifest_string_equals(manifest, manifest->units[index].name,
                                        name)) {
            return (int)index;
        }
    }
    return -1;
}
