#pragma once

#include "manifest.h"

#include <stdint.h>

typedef struct {
    uint16_t root_unit;
    uint16_t job_count;
    uint16_t units[INITD_MAX_UNITS];
    uint16_t levels[INITD_MAX_UNITS];
    uint8_t included[INITD_MAX_UNITS];
} InitTransaction;

InitStatus init_transaction_plan(const InitManifest* manifest,
                                 const char* root_name,
                                 InitTransaction* transaction);
int init_transaction_contains(const InitTransaction* transaction,
                              uint16_t unit);
