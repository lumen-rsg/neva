#pragma once

#include "vm.h"

int vm_prot_valid(VmProt prot);
int vm_max_prot_valid(VmProt max_prot, VmAreaKind kind, uint32_t map_flags,
                      uint32_t attributes);
int vm_map_flags_valid(uint32_t flags);
int vm_kind_valid(VmAreaKind kind);
int vm_area_spec_valid(const VmAreaSpec* spec);

VmAreaBacking* vm_area_backing(const VmArea* area);
void vm_area_release_backing(const VmArea* area);
void vm_area_rmap_link(const VmAreaMap* map, VmArea* area);
void vm_area_rmap_unlink(VmArea* area);
void vm_backing_pool_init(void);

void vm_area_copy_spec(VmArea* area, const VmAreaSpec* spec);
void vm_area_copy(VmArea* destination, const VmArea* source);
VmAreaSpec vm_area_spec_from_area(const VmArea* area);
int vm_area_merges_before(const VmArea* area, const VmAreaSpec* spec);
int vm_area_merges_after(const VmAreaSpec* spec, const VmArea* area);

void vm_area_map_rebuild_index(VmAreaMap* map);

VmArea* vm_area_node_acquire(void);
void vm_area_node_release(VmArea* node);
VmRetainedPage* vm_retained_node_acquire(void);
VmRetainedPage* vm_fault_claim_node_acquire(void);
void vm_retained_node_release(VmRetainedPage* node);
VmRetainedPage** vm_retained_table_acquire(void);
void vm_retained_table_release(VmRetainedPage** table);
