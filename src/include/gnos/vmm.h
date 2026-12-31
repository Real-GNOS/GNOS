/* SPDX-License-Identifier: GPL-2.0 */
/*
 * vmm.h — per-process virtual address spaces. (GPLv2)
 *
 * Each process gets its own PML4.  The upper half (entries 256..511: the
 * kernel image and the HHDM direct map) is *shared* by copying Limine's
 * entries into every new table, so a trap taken in any process can still
 * reach kernel code and any physical page.  The lower half is private, which
 * is what actually isolates one user program from another.
 */
#ifndef GNUCOS_VMM_H
#define GNUCOS_VMM_H

#include <stdint.h>

/* MAP_SHARED tmpfs file mappings hold a reference on the backing node (see
 * the addrspace_t.shared list below); only the pointer is stored here. */
struct tmpfs_node;

#define VM_READ  0x0
#define VM_WRITE 0x1
#define VM_USER  0x2
#define VM_EXEC  0x4
/* The page belongs to a SysV shared-memory segment: the physical frame is
 * owned by the segment, not by this address space, so unmap/teardown must
 * clear the PTE without freeing the frame.  Marks the PTE with the x86
 * "available" bit (bit 9) and the as->mmaps record with this flag. */
#define VM_EXTSHM 0x8

/* Where a user process is laid out.
 *
 * The lower half is carved into three non-overlapping arenas:
 *   - brk heap:       USER_BRK_BASE .. USER_BRK_CEIL   (grows upward)
 *   - mmap arena:     USER_MMAP_BASE .. USER_MMAP_CEIL (grows upward)
 *   - stack:          USER_STACK_TOP - USER_STACK_SIZE .. USER_STACK_TOP
 * The brk heap and the mmap arena must NOT overlap: musl's malloc hands out
 * both brk-backed and mmap-backed chunks, and if their ranges interleave the
 * heap metadata gets corrupted and malloc aborts.  Keep a gap before the stack
 * too, or a growing heap collides with a growing stack. */
#define USER_STACK_TOP 0x0000700000000000ULL
/*
 * The stack is committed up front and then extended on demand: a fault
 * anywhere in the reserved window below the committed part maps one more
 * page (see vmm_grow_stack).  Committing all of USER_STACK_MAX instead
 * would be paid twice over, once in physical frames and again on every
 * fork(), which copies each mapped page -- and almost none of it is ever
 * touched.  Anything below the window is left permanently unmapped, so a
 * runaway recursion still dies of SIGSEGV instead of quietly walking into
 * the heap.
 *
 * bash is the reason the ceiling is generous: its parser recurses once per
 * level of nesting, and a deeply nested case/if inside a function can go a
 * long way down before it reaches anything a shell script author would
 * consider unreasonable.
 */
#define USER_STACK_SIZE (64 * 0x1000ULL)     /* 256 KiB committed */
#define USER_STACK_MAX  (8 * 1024 * 1024ULL) /* 8 MiB reserved */
#define USER_BRK_BASE   0x0000600000000000ULL
#define USER_BRK_CEIL   0x00006F0000000000ULL /* leave room above for stack */
#define USER_MMAP_BASE  0x0000500000000000ULL
#define USER_MMAP_CEIL  0x0000600000000000ULL /* stops where the brk heap starts */

/* Everything a user process is allowed to point at lives below the canonical
 * lower-half boundary; anything else is either kernel memory or a bad
 * pointer, and we refuse to touch it. */
#define USER_LIMIT 0x0000800000000000ULL

/* True if [p, p+len) lies entirely inside the user half.  A null pointer or
 * a range that wraps/overruns USER_LIMIT is rejected -- this is the gate every
 * syscall that touches a user buffer goes through.  Defined in vmm.c so the
 * network ioctl path (net.c) can use it too. */
int user_ptr_ok(uint64_t p, uint64_t len);

typedef struct addrspace {
    uint64_t pml4_phys;
    /*
     * How many processes are running on this address space.  fork() clones
     * (refs == 1), clone(CLONE_VM) shares (refs > 1): threads point at the
     * same page tables and each drops a reference when it dies.  The last
     * reference out destroys the space.
     */
    int refs;

    /*
     * Resident user pages in this address space (counted at every map and
     * unmap of a lower-half frame; shared spaces count their pages once).
     * The cgroup memory controller sums this over member processes; the
     * counter is a plain aligned u32 update (atomic on x86-64), good
     * enough for statistics read under the scheduler lock.
     */
    uint32_t pages;

    /*
     * Leaf cgroup slot (cgroup.h) that owns this address space.  Set when the
     * first process attaches; inherited across clone(CLONE_VM) and fork().
     * The memory controller uses this to charge/uncharge page allocations
     * against the correct cgroup hierarchy.  -1 = unattached (no charging).
     */
    int cg;

    /*
     * mlockall(2): the owner asked for this whole address space to stay
     * resident.  Honouring it is one line in the swap scan -- vmm_swap_scan()
     * skips a pinned space entirely -- because the eviction pass works per
     * address space, not per PTE.  The flag deliberately does not survive
     * fork(): a fresh space starts at zero, exactly as Linux drops the lock
     * across fork(2); threads share the space and therefore share the flag.
     */
    uint8_t mlock_all;

    /*
     * Anonymous/file mappings handed out in this address space, shared by
     * every thread that runs on it (clone(CLONE_VM) shares the page tables
     * and these records).  Keeping them here -- not per-proc -- means a
     * mmap done by one thread is visible to the fault handler when another
     * thread touches it, and munmap drops the record for all of them so a
     * freed region is never lazily re-mapped as a zeroed page.
     *
     * `flags' carries the VM_* protection the mapping was created with (and
     * whatever mprotect later rewrote it to).  Anonymous mappings are backed
     * lazily -- the pages are allocated by the #PF handler on first touch --
     * so the fault path needs the original protection to back a page with
     * the right permissions and to keep PROT_NONE guard pages faulting.
     */
    /* mmap records back the lazy-fault path (idt.c fault_back_lazy).  A
     * dynamically linked program with dozens of shared libraries easily
     * makes more mappings than you would guess -- Xorg plus its libraries
     * overflowed 128, and a GTK client mmaps over a thousand times before
     * its first window.  first-fit allocation now reuses freed holes, but a
     * process that keeps many small live spans still needs real headroom. */
    struct {
        uint64_t base;
        uint64_t size;
        unsigned flags;
    } mmaps[2048];
    int nmmaps;

    /*
     * MAP_SHARED tmpfs file mappings (POSIX shared memory / named
     * semaphores): each entry names the frame-backed tmpfs file whose
     * frames are mapped at [base, base+size), so address-space teardown
     * can drop the file's mapper reference (which is what eventually frees
     * an unlinked file).  Managed by the mmap syscall path; vmm_destroy
     * walks it after the page tables are gone.
     */
    struct {
        struct tmpfs_node *node;
        uint64_t           base;
        uint64_t           size;
    } shared[16];
    uint32_t nshared;

    /*
     * Top of the user stack the current image was exec'd with.  exec slides
     * the stack top below USER_STACK_TOP (proc.c STACK_ASLR_SPAN), so the
     * reserved growth window and the guard below it are anchored here, not
     * at the constant.  Zero before the first exec (and for the kernel's
     * own address space).
     */
    uint64_t stack_top;
} addrspace_t;

/* True if every page of [p, p+len) can take the kernel copy the caller is
 * about to make: already present with the right permissions, or covered by
 * an mmap record fault_back_lazy() could honour on the spot.  `writing' says
 * the kernel is the destination (a read(2) buffer) rather than the source.
 * Defined in vmm.c; call through buf_ok() in syscall.c. */
int user_buf_ok(addrspace_t *as, uint64_t p, uint64_t len, int writing);

/* Record the kernel's own PML4 so new address spaces can inherit its upper
 * half.  Call once, before any process is created. */
void vmm_init(void);

/* Make sure the kernel's BSS is backed by mapped, writable pages.  Some
 * bootloaders leave the BSS unmapped; call right after vmm_init(). */
void vmm_map_kernel_bss(void);

/* Create an address space whose lower half is empty.  NULL on failure. */
addrspace_t *vmm_create(void);

/* Free every lower-half frame and page table, then the address space. */
void vmm_destroy(addrspace_t *as);

/* Take another reference to `as` (clone with CLONE_VM).  Returns `as`. */
addrspace_t *vmm_share(addrspace_t *as);

/*
 * Drop one reference to `as`; the last one tears the space down.  The
 * caller must not currently be running on `as` when this destroys it --
 * exactly like vmm_destroy, switch away first.
 */
void vmm_put(addrspace_t *as);

/* Map one page.  Allocates intermediate tables as needed.  1 on success. */
int vmm_map(addrspace_t *as, uint64_t vaddr, uint64_t paddr, unsigned flags);

/* Back [vaddr, vaddr+size) with freshly zeroed frames.  1 on success. */
int vmm_alloc_range(addrspace_t *as, uint64_t vaddr, uint64_t size, unsigned flags);

/* Physical address backing `vaddr`, or 0 if unmapped. */
uint64_t vmm_resolve(addrspace_t *as, uint64_t vaddr);

/* Is the page at vaddr mapped with the "shared" marker bit (a SysV shared
 * memory or MAP_SHARED tmpfs page)?  Used to pick the futex keying rule:
 * words on shared pages must wake across address spaces by physical
 * address. */
int vmm_page_shared(addrspace_t *as, uint64_t vaddr);

/*
 * Kernel-address-space helpers for the module loader.  The kernel's own
 * page table (the one CR3 points at while running) is not a proc
 * address space, so these wrap the same walker with a kernel space.
 * vmm_map_kernel maps one page, vmm_unmap_kernel unmaps a range and frees
 * its frames (like vmm_unmap), vmm_kernel_present asks whether a page is
 * mapped.  All return 1/0.
 */
int vmm_map_kernel(uint64_t vaddr, uint64_t paddr, unsigned flags);
int vmm_unmap_kernel(uint64_t vaddr, uint64_t size);
int vmm_kernel_present(uint64_t vaddr);

/*
 * Handle a page fault that may be the stack asking to grow.  Returns 1 if a
 * page was mapped and the faulting instruction should simply be retried, 0
 * if the address has nothing to do with the stack -- in which case the
 * caller must treat the fault as the error it is.
 */
int vmm_grow_stack(addrspace_t *as, uint64_t addr);

/* Map a physical MMIO region into the kernel address space with the
 * uncacheable attribute device registers require; returns its virtual base. */
uint64_t vmm_map_mmio(uint64_t phys, uint64_t size);

/* Drop the mapping for [vaddr, vaddr+size), freeing the backing frames.
 * 1 on success.  Intermediate page tables are left in place. */
int vmm_unmap(addrspace_t *as, uint64_t vaddr, uint64_t size);

/* Rewrite the permission bits of every present page in [vaddr, vaddr+size)
 * to match `prot` (PROT_READ/PROT_WRITE/PROT_EXEC from sysnum.h).  Holes in
 * the range are skipped.  1 on success. */
int vmm_protect(addrspace_t *as, uint64_t vaddr, uint64_t size, unsigned prot);

/* Deep-copy the lower half of `src` into a brand new address space (fork).
 * Private writable pages are shared read-only instead of copied -- see
 * vmm_cow_break(). */
addrspace_t *vmm_clone(addrspace_t *src);
int          vmm_share_frame(uint64_t frame);     /* mark shared, one owner */
int          vmm_share_ref(uint64_t frame);       /* another mapper arrives */
int          vmm_share_unref(uint64_t frame);     /* a mapper leaves; last frees */
int          vmm_frame_ref_inc(uint64_t frame);   /* one more PTE points at it */
int          vmm_frame_ref_count(uint64_t frame); /* refs, or -1 if untracked */
uint32_t     vmm_frame_ref_slots(void);           /* live entries (self tests) */

/* Give the address space a private, writable copy of the page at `va`.
 *
 * Three invariants hold for every leaf PTE in a user address space, and
 * every line of this file that touches one has to keep them true:
 *   1. PTE_COW implies PTE_RW is clear -- nobody may hold write permission
 *      on a frame somebody else can still see;
 *   2. PTE_COW and PTE_AVL are mutually exclusive (AVL means "owned by an
 *      external object", COW means "shared between two page tables");
 *   3. PTE_COW implies the frame is in the refcount table, so unmapping it
 *      drops a reference instead of freeing it outright.
 *
 * Returns 1 if the caller may write to `va` now, 0 if there is no COW page
 * there or a new frame could not be allocated. */
int vmm_cow_break(addrspace_t *as, uint64_t va);

/* Swap: evict a few anonymous user pages (tick callback under memory
 * pressure) and restore a swapped page on fault (fault_back_lazy hook). */
int vmm_swap_scan(void);

/* mlockall(2)/munlockall(2): pin or unpin the whole space.  This only flips
 * the swap-scan bypass -- it does not prefault, so pages the process never
 * touched stay non-resident, exactly like Linux' MCL_CURRENT on an untouched
 * mapping.  Returns 0 on success, -1 on a NULL space. */
int vmm_mlock_all(addrspace_t *as, int on);

/* swapoff(2) support: fault every swapped page in all address spaces back
 * into memory.  Returns pages restored, or -1 if memory ran out. */
int vmm_swap_drain(void);
int vmm_swap_restore(addrspace_t *as, uint64_t vaddr);

/* True when the page holding `va` is a fork() page still being shared, i.e.
 * one vmm_cow_break() away from being this address space's own. */
int vmm_page_is_cow(addrspace_t *as, uint64_t vaddr);

/* Load this address space into CR3. */
void vmm_switch(addrspace_t *as);

/* Go back to the bootloader's (kernel-only) page tables.  Needed before an
 * address space can be torn down by the very task that is running on it. */
void vmm_switch_kernel(void);

/* A static address space over the running kernel's own page tables, for
 * kernel threads: vmm_switch() needs a valid addrspace_t and a kthread has
 * no user memory of its own, so it runs on the kernel PML4 instead. */
addrspace_t *vmm_kernel_as(void);

/* Boot-time proof that sharing, separation and teardown leave nothing
 * behind; see the comment over its body. */
void vmm_cow_self_test(void);

/* Copy into a user address space that may not be the current one. */
int vmm_copy_to_user(addrspace_t *as, uint64_t dst, const void *src, uint64_t n);

#endif
