# Retry transient COW contention during syscall copyout

During D5 eight-CPU boot verification, the initial shell's C7 fork/exec membership
check twice failed with a successful child exit but no copied membership result.
The shell exited; manager and terminal recovery then failed. Logs are retained in
Silt `build/d5-boot-failures-focus` and `build/d5-boot-failures-debug`.

Source inspection found that `vm_user_range_prepare` converted `VM_FAULT_RETRY`
into FAULT. A parent syscall writing its result into a COW stack page can encounter
a frame claim held by the child on another CPU. This is transient contention,
not invalid user memory. The copyout path now retries that page while retaining
the address-space lifetime pin. It holds no VM/PMM lock across retries. The claim
owner performs bounded allocation/copy/commit in the non-preempted exception path
and does not wait for the reader. Terminal allocation failures and invalid ranges
still fail without publishing the output.

`tests/host/cow_copyout_test.c` exercises the actual resolver, VM metadata and
copyout implementation with deterministic PMM claim contention. The old behavior
fails the valid copyout assertion; the corrected behavior copies private bytes,
leaves the peer's source unchanged, rejects a range crossing an unmapped page,
and preserves the old mapping on allocation failure. This is a modeled-contention
host control, not proof of a particular physical CPU interleaving. The failed
guest did not capture the query return code or frame-claim owner, so attributing
those two historical boots specifically to this bug remains an inference.

Validation on the reviewed build: all 38 host tests; canonical kernel 1/4/8/8
CPU gates (94/97/101/101 checks); VM allocation rollback 1/4/8 gates; and the
455-check Silt rootfs regression on one CPU. Standalone old/fixed control source,
binaries and logs are retained under
`build-meson/d5-release-20260913-v3/cow-control`. The full release matrix is
recorded separately in Silt's D5 acceptance evidence.
