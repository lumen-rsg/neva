#include "initd/transaction.h"

static int pulls_unit(InitEdgeType type) {
    return type == INIT_EDGE_REQUIRES || type == INIT_EDGE_WANTS;
}

static int edge_matches_precedence(const InitEdge* edge, uint16_t before,
                                   uint16_t after) {
    if (edge->type == INIT_EDGE_BEFORE) {
        return edge->source == before && edge->target == after;
    }
    // Requires and After both wait for the target's readiness in v1.
    return (edge->type == INIT_EDGE_REQUIRES || edge->type == INIT_EDGE_AFTER)
        && edge->target == before && edge->source == after;
}

static int has_precedence(const InitManifest* manifest,
                          const InitTransaction* transaction,
                          uint16_t before, uint16_t after) {
    if (!transaction->included[before] || !transaction->included[after]) {
        return 0;
    }
    for (uint16_t index = 0; index < manifest->edge_count; index++) {
        if (edge_matches_precedence(&manifest->edges[index], before, after)) {
            return 1;
        }
    }
    return 0;
}

InitStatus init_transaction_plan(const InitManifest* manifest,
                                 const char* root_name,
                                 InitTransaction* transaction) {
    if (!manifest || !root_name || !transaction) {
        return INIT_STATUS_INVALID_ARGUMENT;
    }

    int root = init_manifest_find_unit(manifest, root_name);
    if (root < 0) return INIT_STATUS_NOT_FOUND;

    transaction->root_unit = (uint16_t)root;
    transaction->job_count = 0;
    for (uint16_t unit = 0; unit < INITD_MAX_UNITS; unit++) {
        transaction->included[unit] = 0;
        transaction->units[unit] = 0;
        transaction->levels[unit] = 0;
    }
    transaction->included[root] = 1;

    // Compute the complete Requires/Wants closure without recursion so corrupt
    // graphs cannot consume the init process stack.
    int changed = 1;
    while (changed) {
        changed = 0;
        for (uint16_t index = 0; index < manifest->edge_count; index++) {
            const InitEdge* edge = &manifest->edges[index];
            if (pulls_unit(edge->type) && transaction->included[edge->source]
                && !transaction->included[edge->target]) {
                transaction->included[edge->target] = 1;
                changed = 1;
            }
        }
    }

    for (uint16_t index = 0; index < manifest->edge_count; index++) {
        const InitEdge* edge = &manifest->edges[index];
        if (edge->type == INIT_EDGE_CONFLICTS
            && transaction->included[edge->source]
            && transaction->included[edge->target]) {
            return INIT_STATUS_CONFLICT;
        }
    }

    uint16_t indegree[INITD_MAX_UNITS] = { 0 };
    uint16_t level[INITD_MAX_UNITS] = { 0 };
    uint8_t emitted[INITD_MAX_UNITS] = { 0 };
    uint16_t included_count = 0;

    for (uint16_t unit = 0; unit < manifest->unit_count; unit++) {
        if (transaction->included[unit]) included_count++;
    }
    for (uint16_t before = 0; before < manifest->unit_count; before++) {
        if (!transaction->included[before]) continue;
        for (uint16_t after = 0; after < manifest->unit_count; after++) {
            if (has_precedence(manifest, transaction, before, after)) {
                indegree[after]++;
            }
        }
    }

    while (transaction->job_count < included_count) {
        int selected = -1;
        for (uint16_t unit = 0; unit < manifest->unit_count; unit++) {
            if (transaction->included[unit] && !emitted[unit]
                && indegree[unit] == 0) {
                selected = (int)unit;
                break;
            }
        }
        if (selected < 0) return INIT_STATUS_CYCLE;

        uint16_t unit = (uint16_t)selected;
        uint16_t job = transaction->job_count++;
        transaction->units[job] = unit;
        transaction->levels[job] = level[unit];
        emitted[unit] = 1;

        for (uint16_t successor = 0; successor < manifest->unit_count;
             successor++) {
            if (!has_precedence(manifest, transaction, unit, successor)) {
                continue;
            }
            if (indegree[successor] == 0) return INIT_STATUS_CORRUPT;
            indegree[successor]--;
            if (level[successor] <= level[unit]) {
                level[successor] = (uint16_t)(level[unit] + 1U);
            }
        }
    }

    return INIT_STATUS_OK;
}

int init_transaction_contains(const InitTransaction* transaction,
                              uint16_t unit) {
    return transaction && unit < INITD_MAX_UNITS
        && transaction->included[unit] != 0;
}
