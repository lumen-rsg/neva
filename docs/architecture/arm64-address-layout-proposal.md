# ARM64 kernel address layout

Status: **Accepted by the user**. Source audit at `78d810b`. Implementation is
in progress. The [high diagnostic](arm64-high-bringup.md) is physically qualified;
the [full QEMU kernel](arm64-high-kernel.md) now uses the split. Full RK3588
scheduler/service integration remains open.

## Problem and recommendation

Preserve the user ABI and move kernel execution and physical-memory access into
the upper virtual-address range, using a shared TTBR1 root. TTBR0 becomes an
independent user root per address space; kernel idle contexts use an empty lower
root. Use this architecture on both QEMU virt and RK3588.

The conflict is between virtual mappings, not physical ownership. The existing
ABI places executable images, shared memory, IPC, mmap and stacks below
`0x40000000` (`ports/neva_abi.h`). QEMU RAM begins at that boundary, which lets
the original kernel share its low identity mappings with every process. RK3588
advertises RAM starting at `0x00200000`, including those user virtual addresses.
Its current diagnostic Image is physically loaded at `0x02000000`.

A user VA of `0x02000000` can map a different physical frame while kernel code
at a high VA maps PA `0x02000000`. The CPU selects the appropriate translation
root by virtual address. Linux uses the same architectural separation: kernel
global mappings in TTBR1 and process non-global mappings in TTBR0.
See [AArch64 memory layout](https://docs.kernel.org/arch/arm64/memory.html).

## Accepted layout and invariants

Keep four-level, 4 KiB tables and 48-bit VA regions. These bases are the accepted
allocation of virtual space, not a requirement to allocate backing RAM for it.

| Virtual region/base | Role | Ownership |
| --- | --- | --- |
| Existing user ABI below `0x0000000040000000` | Executables, heap, IPC, mmap, stack | Per-process TTBR0; non-global leaves |
| `0xffff000000000000` through `0xffff7fffffffffff` | Sparse direct map, `base + PA`; PA capacity 128 TiB | Shared TTBR1; validated RAM only |
| `0xffff800000000000` | Fixed kernel Image virtual base, independent of load PA | Shared TTBR1; section permissions |
| `0xffff900000000000` | Separate virtual allocation area for MMIO and guarded mappings | Shared TTBR1; individually mapped regions |

Unallocated virtual space and physical holes remain unmapped. Boot must reject
physical ranges outside the selected layout or CPU PA capability, not truncate
them. The current board's highest bank ends at PA `0x600000000`, well within this
layout. For example, ordinary RAM at PA `0x00200000` is accessed by the kernel
at VA `0xffff000000200000` without occupying any user VA.

TTBR1 always contains the physical address of the shared kernel root. TTBR0
contains a process root's physical address plus its lifetime-owned ASID. Keep
TCR.A1=0 so TTBR0 supplies the ASID. Context switches do not replace TTBR1.
Select IPS from the actual CPU PA capability. The source audit found that the
full kernel encoded IPS=5 while its comment called that 36 bits/64 GiB; the
comment is corrected, and high bring-up selects the supported IPS explicitly.

The kernel Image is RX for text, RO/XN for constants, RW/XN for data. A second
direct-map alias must not make text or rodata writable: omit those aliases or
map them RO/XN. Normal RAM aliases use consistent cacheability/shareability;
device addresses use separately mapped Device memory. Stack guard VAs stay
unmapped. The direct-map formula does not grant ownership or permission to
access firmware reservations.

## Address contracts to introduce before the switch

* PMM allocation/free, frame grants, PTE outputs, DTB ranges and firmware entry
  addresses remain **physical addresses**. PMM must never return a high virtual
  pointer disguised as a physical address.
* C pointers returned by the heap and used to access page contents are **kernel
  virtual addresses**. Introduce explicit RAM PA-to-KVA and direct-map KVA-to-PA
  operations with defined range/ownership preconditions.
* Separate a page-table root's physical address from its dereferenceable C
  pointer. The architecture activation port must accept a root PA explicitly.
  Every page-table walk converts descriptor output PA before dereference;
  every table free returns its PA to the PMM.
* PMM metadata needs both a reserved physical span and its mapped pointer.
  Intrusive buddy-list nodes need the same PA/KVA conversion discipline.
* A linked Image symbol uses the Image load offset for translation, not direct
  map subtraction. MMIO/vmapped pointers require their own mapping records;
  there must be no universal unchecked `pointer - direct_map_base` conversion.
* DMA bus addresses remain a separate contract. The existing identity-DMA model
  must not accidentally send a high CPU pointer to a device; a future IOMMU
  mapping may make the bus address differ from PA as well.
* Cache maintenance operands are VAs. Instruction-page synchronization must
  operate on an accessible kernel alias and preserve the existing cross-CPU
  instruction visibility contract, including aliases used to execute code.

These operations belong behind ports/adapters. Core code retains physical
ownership and lifetime policy; it must not know a board-specific VA offset.

## Bounded source audit

This is a list of confirmed conversion sites, not a claim of an exhaustive audit.

| Area | Confirmed assumption | Required migration |
| --- | --- | --- |
| `core/mmu.c`: `alloc_table`, walks, clone/free, `mmu_init` | PAs cast to table pointers; pointers placed in descriptors/freed as PAs; RAM identity mapped | Explicit table PA/KVA; independent kernel root; shared kernel mappings removed from process clones |
| `adapters/arm64_address_space.c`: `asid_arch_activate` | `pgd` pointer written directly to TTBR0 | Accept physical root address |
| `core/pmm.c`: free-list helpers, `pmm_init_map`, invariants | Embedded node pointer equals frame PA; metadata argument is both reserved PA and pointer | Separate metadata PA/KVA; convert node access and reverse conversion |
| `core/memory.c`: dynamic heap initialization/growth | PMM result becomes heap-region pointer | Map/access RAM using KVA; retain PA for release |
| `core/user_access.c` | Translated user PA directly dereferenced | Copy through kernel RAM alias after existing permission/lifetime checks |
| `core/elf.c`, `core/frame_grant.c`, `core/kmain.c`, `core/trap.c` | Physical frames used as zero/copy/IPC pointers | Convert frame access, retaining physical ownership fields |
| `core/device_resource.c` | MMIO PA dereferenced; DMA frame zeroed via PA | Separate CPU mappings from physical/device addresses |
| `boot/boot.S`, `boot/vectors.S`, `linker.ld`, `core/kmain.c` | Low linked code/stacks/vectors; PSCI entry taken from symbol pointer | Physical entry trampoline; high execution/stacks/vectors; explicit physical PSCI entry |
| `core/mmu.c`: `mmu_sync_instruction_page` | Physical value used as cache-maintenance VA | Use mapped aliases and verify instruction visibility |

Before the migration, `mmu_copy_kernel_mapping` deep-copied the mixed PGD[0] subtree into
each process. With separate TTBR1 ownership this becomes unnecessary. Teardown,
fork, allocation-failure rollback and page-accounting tests must change together;
sharing TTBR1 must never transfer its ownership to a process.

## Implementation sequence and acceptance

1. Introduce and migrate address contracts while retaining an explicit identity
   backend for the current QEMU kernel and diagnostic. Audit both directions of
   each conversion, including PMM nodes, metadata and MMIO. Run host and QEMU
   1/4/8 regression suites. Host tests should use non-identity backing so accidental
   casts cannot pass merely because the numeric values coincide.
2. Build a small high-address entry milestone. Retain a bounded physical
   trampoline/temporary identity root; establish TTBR1, branch high, move stacks
   and VBAR, then install an empty TTBR0 and invalidate old translations. Prove
   UART and exception handling remain live without low identity mappings.
3. Start secondaries through the **physical** trampoline PA. Publish boot tables
   to PoC before CPU_ON; each core establishes the same high mapping before using
   shared virtual pointers. Retain the startup storage until no CPU can need it.
4. Move full-kernel QEMU entry onto the same split. Load existing EL0 binaries
   unchanged, exercise fork/exec, COW, pager, IPC and ASID retirement, and require
   consecutive clean SMP-8 runs. Add negative tests for low identity access,
   high kernel access from EL0, and writable aliases of protected Image pages.
5. Bind RK3588 resources and the complete reserved multi-bank map to that path.
   On the physical board, demonstrate a low user VA mapping a different frame
   from the PA with the same number while kernel code/data remain accessible
   through TTBR1. Repeat scheduler/VM and all-bank allocation checks on eight
   CPUs, preserving the exact booted Image and UART evidence.

U-Boot still loads a physical ARM64 Image. High virtual linking changes Neva's
entry/linker contract, not the firmware's load address. The Image header must
reserve the actual physical footprint including bootstrap tables/stacks, and
EL1/EL2 normalization must precede normal kernel entry. See the
[ARM64 boot protocol](https://docs.kernel.org/arch/arm64/booting.html).

## Alternatives considered

Moving only the load address leaves low physical-frame pointer assumptions in
place. Excluding everything below 1 GiB can make an interim identity-mapped
kernel possible, but sacrifices usable memory and leaves the portability issue
unresolved. Moving the user ABI above physical RAM would require changes across
Neva/Silt and make the process layout depend on a board's physical map. A shared
TTBR1 kernel root addresses the underlying assumption while preserving user ABI.
