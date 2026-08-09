#pragma once

#include <stddef.h>

struct NevaThread;

void kmalloc_early_init(void);
void kmalloc_init_dynamic(void);

void* kmalloc(size_t size);
void kfree(void* ptr);
void kfree_all(void);

size_t kmalloc_get_used(void);
size_t kmalloc_get_size(void);

// Validate region descriptors, exact block boundaries, block state, size
// arithmetic, coalescing, ownership lists, and region separation.
int kmalloc_check_invariants(void);

// Number of interior, duplicate, malformed, or out-of-region frees rejected.
size_t kmalloc_rejected_free_count(void);

void kmalloc_track(void* ptr, struct NevaThread* owner);
void kfree_thread_owned(struct NevaThread* owner);
