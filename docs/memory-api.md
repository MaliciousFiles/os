# Memory API for the Minecraft kernel

Reference for the integrated memory-group implementation at [bc1bb6a](https://github.com/anshulmago1/os/tree/bc1bb6a). User programs call the C library. Kernel components can use the address-space and physical allocator interfaces below.

## Basic user-space methods

Include `<sys/mman.h>` for mappings, protection, residency, and advice. Include `<unistd.h>` for heap operations and `<errno.h>` to inspect errors. Addresses are virtual addresses in the calling process. Lengths are in bytes. An ordinary page is 4,096 bytes.

| C interface | What the caller gets | Failure |
|---|---|---|
| `void *mmap(void *addr, size_t length, int prot, int flags, int fd, off_t offset)` | Reserves a region and returns its actual base. Pass address 0 to let the kernel choose. | `MAP_FAILED` |
| `int mprotect(void *addr, size_t length, int prot)` | Changes access permissions over a mapped range. Start on a page boundary. Returns 0. | −1 with `EINVAL` for invalid alignment or protection bits, `ENOMEM` for a hole, or `EACCES` for a prohibited write upgrade. |
| `int munmap(void *addr, size_t length)` | Releases the mapping over the range. Start on a page boundary. Returns 0. Already unmapped pages within a valid range are allowed. | −1 |
| `int mincore(void *addr, size_t length, unsigned char *vec)` | Reports residency, one byte per ordinary page. Allocate at least ceil(length / 4096) bytes. Return value 0 means success. Each output byte is 1 for resident or 0 for nonresident. | −1 with `EINVAL` for unaligned start, `ENOMEM` for unmapped memory, or `EFAULT` for an invalid output buffer. |
| `int madvise(void *addr, size_t length, int advice)` | With `MADV_DONTNEED`, discards the contents of private anonymous pages. The mapping remains valid and reading a discarded page yields zeros. Returns 0. | −1, including `EINVAL` for unsupported advice, unaligned addresses, or unsupported mapping types. |
| `int brk(void *addr)` | Sets the native process heap end to an absolute address. Returns 0 if it reaches that address. | −1 with `ENOMEM`. The old break survives failed growth. |
| `void *sbrk(intptr_t increment)` | Adjusts the heap end by a signed byte count and returns the previous end. Pass 0 to query it. | `(void *)-1` with `ENOMEM`. |

### Reserve, enable, inspect, release

This example reserves one page with access disabled, enables reads and writes, then checks residency after storing one byte. It returns 0 on success.

```c
#include <sys/mman.h>

int test_reservation(void) {
    const size_t page = 4096;
    unsigned char resident;
    volatile unsigned char *p = mmap(0, page, PROT_NONE,
                                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) return -1;

    int rc = mprotect((void *)p, page, PROT_READ | PROT_WRITE);
    if (rc == 0) {
        p[0] = 7;
        rc = mincore((void *)p, page, &resident);
        if (rc == 0 && resident != 1) rc = -1;
    }
    if (munmap((void *)p, page) < 0) return -1;
    return rc;
}
```

### Mapping choices

- Select exactly one of `MAP_PRIVATE` and `MAP_SHARED`. For anonymous memory add `MAP_ANONYMOUS`, use fd −1 and offset 0. File-backed mappings require a readable, seekable file and a page-aligned offset. A writable shared mapping also requires a writable descriptor.
- A normal address hint allows fallback elsewhere. Always use the returned pointer. `MAP_FIXED_NOREPLACE` requires the exact page-aligned address and reports `EEXIST` on overlap. `MAP_FIXED` can replace an existing mapping.
- Use `PROT_NONE` for an inaccessible reservation. Combine `PROT_READ`, `PROT_WRITE`, and `PROT_EXEC` for usable pages. Changing permissions preserves contents. Discarding contents uses `madvise`.
- `MAP_HUGE_HINT` is a course-kernel extension for private anonymous mappings. An eligible aligned 2 MiB region can receive a huge page on first use, with a 4 KiB fallback. A partial protection change or discard can split the huge mapping. Keep using 4 KiB units for the `mincore` output.
- The main stack has 8 MiB of usable space and a separate inaccessible 4 KiB guard at its lower end. The loader sets the native heap start after the executable’s loadable segments. Heap growth reserves whole pages as needed while retaining a byte-accurate break. Concurrent callers that rely on distinct `sbrk` allocations should serialize calls because the wrapper queries and updates in separate operations.

## Kernel integration methods

### Virtual memory areas

Include `kernel/memory/vmm.h`. VMA helpers take an `impl::AddressSpace *`. Hold its `vma_list_lock` while using these helpers. Their page positions are virtual **page numbers**, and their lengths are **counts of base pages**. The default implementation uses an AVL tree.

| Method | Contract |
|---|---|
| `VMM::vma_find(as, vpn)` | Finds the region for an in-range page. Inspect its `free` field because holes are represented as regions too. |
| `VMM::vma_first(as)`, `VMM::vma_next(as, area)` | Walk regions in ascending address order. The last successor is null. |
| `VMM::range_is_free(as, base, frames)` | Checks whether the whole interval fits in a single free region. |
| `VMM::find_free(as, frames, hint, alignment)` | Returns a suitable base page number, or 0. Alignment defaults to one page. |
| `VMM::carve(as, base, frames)` | Isolates a known-free interval. It remains marked free until the caller uses `vma_set_free`. |
| `VMM::vma_split(as, vpn)`, `VMM::vma_merge(as, area)` | Create a boundary or fold compatible neighbors together. Use the pointer returned by merge because the input node may be deleted. |
| `VMM::vma_set_free(as, area, free)` | Changes allocation status and updates the free-space index. |

### Physical memory

Include `kernel/memory/physmem.h`. Use the global `physMem` allocator. A `PPN` is a physical page number. Order N requests a contiguous block of 2 to the power of N base frames.

| Method | Contract |
|---|---|
| `physMem.try_alloc(order)` | Returns an optional zeroed block. Order 0 is 4 KiB, order 9 is 2 MiB. Check the optional before use. |
| `physMem.alloc()` | Returns one zeroed 4 KiB frame. Exhaustion panics. Use `try_alloc` for recoverable requests. |
| `physMem.free(ppn, order)` | Returns the block using the same base and order as the allocation. Default order is 0. |
| `physMem.split_allocation(ppn, order)` | Converts an owned block into individually owned order-0 frames for separate release. |
| `physMem.allocated()`, `physMem.total_frames()` | Report allocated and total capacity in 4 KiB base frames. |

## Implementation and test references

The checked-in regression covers heap growth and shrinkage, fork inheritance, mapping collisions, residency, and the stack guard. [Regression test](https://github.com/anshulmago1/os/blob/bc1bb6a/vm_layout.dir/src/init.c)

For exact signatures and behavior, see the [C mapping header](https://github.com/anshulmago1/os/blob/bc1bb6a/user/libc/include/sys/mman.h), [heap wrappers](https://github.com/anshulmago1/os/blob/bc1bb6a/user/libc/mman.c), [syscall dispatcher](https://github.com/anshulmago1/os/blob/bc1bb6a/kernel/syscall.cc), [VMM implementation](https://github.com/anshulmago1/os/blob/bc1bb6a/kernel/memory/vmm.cc), and [physical allocator interface](https://github.com/anshulmago1/os/blob/bc1bb6a/kernel/memory/physmem.h).
