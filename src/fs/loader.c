/* SPDX-License-Identifier: GPL-2.0 */
/*
 * loader.c — ELF64 / a.out image loader. (GPLv2)
 *
 * Pure freestanding code, no allocations of its own beyond page frames.  Each
 * loadable segment is backed with fresh zeroed frames in the target address
 * space and then filled in through the direct map, so the image is complete
 * before anybody switches to it.
 */
#include <stddef.h>
#include <stdint.h>

#include <gnos/loader.h>
#include <gnos/vmm.h>
#include <gnos/kstring.h>
#include <gnos/debugcon.h>

/* ----------------------------- ELF64 ----------------------------- */
typedef struct {
    uint8_t  e_ident[16];
    uint16_t e_type;
    uint16_t e_machine;
    uint32_t e_version;
    uint64_t e_entry;
    uint64_t e_phoff;
    uint64_t e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize;
    uint16_t e_phentsize;
    uint16_t e_phnum;
    uint16_t e_shentsize;
    uint16_t e_shnum;
    uint16_t e_shstrndx;
} __attribute__((packed)) elf64_ehdr_t;

typedef struct {
    uint32_t p_type;
    uint32_t p_flags;
    uint64_t p_offset;
    uint64_t p_vaddr;
    uint64_t p_paddr;
    uint64_t p_filesz;
    uint64_t p_memsz;
    uint64_t p_align;
} __attribute__((packed)) elf64_phdr_t;

#define ELF_PT_LOAD    1
#define ELF_PT_DYNAMIC 2
#define ELF_ET_EXEC    2
#define ELF_ET_DYN     3
#define ELF_PT_INTERP  3
#define ELF_EM_X86_64  62

/* e_ident[] indexes and the values we can actually execute.  Linux validates
 * these before anything else; a 32-bit or big-endian image reaching the
 * PT_LOAD loop would be interpreted with 64-bit little-endian fields and
 * either map nonsense or take a page fault deep inside the loader. */
#define ELF_EI_CLASS   4
#define ELF_EI_DATA    5
#define ELF_EI_VERSION 6
#define ELFCLASS64     2
#define ELFDATA2LSB    1
#define EV_CURRENT     1

#define ELF_PF_X 1
#define ELF_PF_W 2

/* ELF dynamic table and x86-64 relocations.  A static PIE (ET_DYN with no
 * PT_INTERP) has no user-space linker to fix its pointers up: without these,
 * every R_X86_64_RELATIVE slot still holds its link-time (base 0) value and
 * the program faults on its first global access.  The dynamic linker's own
 * image is also loaded through here; applying RELATIVE twice with the same
 * base is idempotent, so no special case is needed. */
typedef struct {
    int64_t  d_tag;
    uint64_t d_val;
} __attribute__((packed)) elf64_dyn_t;

typedef struct {
    uint64_t r_offset;
    uint64_t r_info;
    int64_t  r_addend;
} __attribute__((packed)) elf64_rela_t;

typedef struct {
    uint64_t r_offset;
    uint64_t r_info;
} __attribute__((packed)) elf64_rel_t;

#define DT_NULL    0
#define DT_RELA    7
#define DT_RELASZ  8
#define DT_RELAENT 9
#define DT_REL     17
#define DT_RELSZ   18
#define DT_RELENT  19
#define DT_RELRSZ  35
#define DT_RELR    36
#define DT_RELRENT 37

#define R_X86_64_64        1
#define R_X86_64_RELATIVE  8
#define R_X86_64_IRELATIVE 37

extern uint64_t g_hhdm; /* HHDM offset, defined in kernel.c */

/* Translate a virtual address in `as` into a kernel-writable pointer through
 * the file table's page tables.  The segments are still mapped writable here
 * (protect happens after this pass), so the store cannot fault. */
static uint64_t *reloc_target(addrspace_t *as, uint64_t va)
{
    uint64_t phys = vmm_resolve(as, va & ~0xFFFULL);
    if (!phys)
        return NULL;
    return (uint64_t *)(uintptr_t)(phys + g_hhdm + (va & 0xFFF));
}

/* Nothing user-space is allowed to live at or above this line. */
#define USER_VA_LIMIT 0x0000800000000000ULL

/*
 * Where a PIE (ET_DYN) main program and its dynamic linker land.  ET_EXEC
 * images carry absolute addresses and ignore both; the two constants exist
 * so a dynamically linked process has a deterministic layout the loader
 * (ld-musl) can rely on when it computes AT_BASE - AT_PHDR deltas.  Both sit
 * far below the mmap arena (USER_MMAP_BASE), which is where musl's malloc
 * expects to be able to grow.
 */
#define DYN_PROG_BASE 0x0000000000400000ULL /* same slot as a static ET_EXEC */
#define LDSO_BASE     0x0000000004000000ULL /* 64 MiB, clear of the program */

static int is_elf(const uint8_t *img)
{
    return img[0] == 0x7F && img[1] == 'E' && img[2] == 'L' && img[3] == 'F';
}

/*
 * Apply the dynamic relocations of an ET_DYN image loaded at `base`.
 * Only the relocation types a freestanding kernel can resolve are handled:
 * RELATIVE (base + addend), its REL form (implicit addend), and R_X86_64_64
 * with a zero symbol index (an absolute address already in the addend).
 * Symbol-based types (GLOB_DAT/JUMP_SLOT/COPY) belong to the user-space
 * dynamic linker, which runs afterwards for images with PT_INTERP.  For a
 * static PIE there is none, and only RELATIVE-class relocations are emitted.
 *
 * R_X86_64_IRELATIVE is the one type a kernel must *not* silently skip: it
 * means "call this function, store what it returns".  Resolving it means
 * executing image code with ring-0 privilege, which is not something an
 * in-kernel loader can do safely.  A dynamically linked image is fine -- its
 * ld-musl runs the resolver -- so the type is ignored when an interpreter is
 * present, and an image that needs it with no interpreter is rejected below
 * instead of being loaded with an ifunc slot still holding its link-time
 * value (which faults on first use, far from the loader).
 */
static int apply_relocations(addrspace_t *as, const uint8_t *img, const elf64_ehdr_t *eh,
                             uint64_t base, int has_interp)
{
    const elf64_dyn_t *dyn  = NULL;
    uint64_t           rela = 0, relasz = 0, relaent = sizeof(elf64_rela_t);
    uint64_t           rel = 0, relsz = 0, relent = sizeof(elf64_rel_t);

    for (uint16_t i = 0; i < eh->e_phnum; i++) {
        const elf64_phdr_t *ph =
            (const elf64_phdr_t *)(img + eh->e_phoff + (uint64_t)i * eh->e_phentsize);
        if (ph->p_type != ELF_PT_DYNAMIC)
            continue;
        if (ph->p_offset + ph->p_filesz > (uint64_t)0xFFFFFFFFu)
            return -1;
        dyn        = (const elf64_dyn_t *)(img + ph->p_offset);
        uint64_t n = ph->p_filesz / sizeof(elf64_dyn_t);
        for (uint64_t j = 0; j < n; j++) {
            if (dyn[j].d_tag == DT_NULL)
                break;
            switch (dyn[j].d_tag) {
            case DT_RELA:
                rela = dyn[j].d_val;
                break;
            case DT_RELASZ:
                relasz = dyn[j].d_val;
                break;
            case DT_RELAENT:
                relaent = dyn[j].d_val;
                break;
            case DT_REL:
                rel = dyn[j].d_val;
                break;
            case DT_RELSZ:
                relsz = dyn[j].d_val;
                break;
            case DT_RELENT:
                relent = dyn[j].d_val;
                break;
            default:
                break;
            }
        }
        break;
    }
    if (!dyn)
        return 0; /* no dynamic section: nothing to fix up */

    /* The tables' virtual addresses are relative to base for ET_DYN.  The
     * image bytes in `img` are also laid out by vaddr, so find them in the
     * loaded address space through reloc_target(). */
    if (relasz && relaent == sizeof(elf64_rela_t)) {
        for (uint64_t off = 0; off + sizeof(elf64_rela_t) <= relasz; off += relaent) {
            uint64_t *src = reloc_target(as, base + rela + off);
            if (!src)
                continue;
            elf64_rela_t r;
            memcpy(&r, src, sizeof(r));
            uint64_t  type = r.r_info & 0xFFFFFFFFu;
            uint64_t  sym  = r.r_info >> 32;
            uint64_t *dst  = reloc_target(as, base + r.r_offset);
            if (!dst)
                continue;
            if (type == R_X86_64_RELATIVE)
                *dst = base + (uint64_t)r.r_addend;
            else if (type == R_X86_64_64 && sym == 0)
                *dst = base + (uint64_t)r.r_addend;
            else if (type == R_X86_64_IRELATIVE && !has_interp)
                return -1; /* needs a resolver we may not call from ring 0 */
        }
    }
    if (relsz && relent == sizeof(elf64_rel_t)) {
        for (uint64_t off = 0; off + sizeof(elf64_rel_t) <= relsz; off += relent) {
            uint64_t *src = reloc_target(as, base + rel + off);
            if (!src)
                continue;
            elf64_rel_t r;
            memcpy(&r, src, sizeof(r));
            uint64_t  type = r.r_info & 0xFFFFFFFFu;
            uint64_t  sym  = r.r_info >> 32;
            uint64_t *dst  = reloc_target(as, base + r.r_offset);
            if (!dst)
                continue;
            if (type == R_X86_64_RELATIVE)
                *dst += base;
            else if (type == R_X86_64_64 && sym == 0)
                *dst += base;
            else if (type == R_X86_64_IRELATIVE && !has_interp)
                return -1; /* same policy as the RELA path above */
        }
    }
    return 0;
}

static int load_elf(addrspace_t *as, const uint8_t *img, uint32_t size, uint64_t dyn_base,
                    uint64_t *entry, uint64_t *phdr, uint16_t *phnum, char *interp,
                    uint32_t interp_cap, int is_ldso)
{
    const elf64_ehdr_t *eh = (const elf64_ehdr_t *)img;

    if (size < sizeof(*eh))
        return -1;
    if (eh->e_ident[ELF_EI_CLASS] != ELFCLASS64 ||
        eh->e_ident[ELF_EI_DATA] != ELFDATA2LSB ||
        eh->e_ident[ELF_EI_VERSION] != EV_CURRENT)
        return -1;
    if (eh->e_type != ELF_ET_EXEC && eh->e_type != ELF_ET_DYN)
        return -1;
    if (eh->e_machine != ELF_EM_X86_64)
        return -1;
    if (eh->e_phoff == 0 || eh->e_phnum == 0)
        return -1;
    if (eh->e_phentsize < sizeof(elf64_phdr_t))
        return -1;
    if (eh->e_phoff + (uint64_t)eh->e_phnum * eh->e_phentsize > size)
        return -1;

    /* ET_DYN images are position independent: every address below (program
     * header virtual addresses, the entry point, the PT_INTERP string's
     * location) is relative and gets shifted by dyn_base.  ET_EXEC images
     * carry absolute addresses, so the shift is zero. */
    uint64_t base = (eh->e_type == ELF_ET_DYN) ? dyn_base : 0;

    /* Whether a user-space dynamic linker will be started for this image.
     * Needed before the relocation pass: with one, ld-musl resolves anything
     * we decline to; without one, an unresolvable relocation is fatal.
     *
     * The interpreter image itself (is_ldso) is exempt: it never carries a
     * PT_INTERP -- it IS the linker -- yet legitimately holds IRELATIVE slots
     * of its own that it resolves in ring 3 once started.  Rejecting those
     * here would make every dynamically linked program unexecutable (the
     * ENOEXEC-on-/sbin/init regression).  Only a main program with no
     * interpreter and an unresolvable IRELATIVE is refused. */
    int has_interp = is_ldso;
    if (!is_ldso) {
        for (uint16_t i = 0; i < eh->e_phnum; i++) {
            const elf64_phdr_t *ph =
                (const elf64_phdr_t *)(img + eh->e_phoff + (uint64_t)i * eh->e_phentsize);
            if (ph->p_type == ELF_PT_INTERP) {
                has_interp = 1;
                break;
            }
        }
    }

    /* The program header table normally lives inside the first loadable
     * segment, so its virtual address is that segment's vaddr plus the
     * offset of the table within the file.  musl's _start needs AT_PHDR. */
    uint64_t phdr_vaddr = 0;

    for (uint16_t i = 0; i < eh->e_phnum; i++) {
        const elf64_phdr_t *ph =
            (const elf64_phdr_t *)(img + eh->e_phoff + (uint64_t)i * eh->e_phentsize);
        if (ph->p_type != ELF_PT_LOAD)
            continue;
        if (ph->p_filesz > ph->p_memsz)
            return -1;
        if (ph->p_offset + ph->p_filesz > size)
            return -1;
        if (base + ph->p_vaddr >= USER_VA_LIMIT || base + ph->p_vaddr + ph->p_memsz > USER_VA_LIMIT)
            return -1;

        if (!phdr_vaddr && eh->e_phoff >= ph->p_offset && eh->e_phoff < ph->p_offset + ph->p_filesz)
            phdr_vaddr = base + ph->p_vaddr + (eh->e_phoff - ph->p_offset);

        /* We map every segment writable for the fill-in below; read-only
         * segments get their write permission taken back afterwards.  The
         * dynamic linker's symbol tables (.hash/.gnu.hash/.dynsym/.dynstr)
         * live in a read-only LOAD segment; leaving it writable lets any
         * stray relocation write silently corrupt find_sym(), after which
         * the loader bounces between __dls2b and reloc_all forever instead
         * of ever reaching the app (observed for every dynamic binary). */
        unsigned flags = VM_USER | VM_WRITE;
        if (ph->p_flags & ELF_PF_X)
            flags |= VM_EXEC;

        if (!vmm_alloc_range(as, base + ph->p_vaddr, ph->p_memsz, flags))
            return -1;

        /* Frames come out of the allocator zeroed, so .bss needs no work. */
        if (ph->p_filesz &&
            !vmm_copy_to_user(as, base + ph->p_vaddr, img + ph->p_offset, ph->p_filesz))
            return -1;
    }

    /* Fix up relative relocations while every segment is still writable.  A
     * static PIE has no PT_INTERP, so this is the only relocation pass it
     * gets; for a dynamic binary ld-musl repeats the same base + addend
     * writes, which is harmless. */
    if (base && apply_relocations(as, img, eh, base, has_interp) < 0)
        return -1;

    /* Take back write on segments the ELF marks read-only.  PROT_READ=1,
     * PROT_EXEC=4 (loader.c does not include sysnum.h). */
    for (uint16_t i = 0; i < eh->e_phnum; i++) {
        const elf64_phdr_t *ph =
            (const elf64_phdr_t *)(img + eh->e_phoff + (uint64_t)i * eh->e_phentsize);
        if (ph->p_type != ELF_PT_LOAD || (ph->p_flags & ELF_PF_W))
            continue;
        uint64_t prot = 1;
        if (ph->p_flags & ELF_PF_X)
            prot |= 4;
        vmm_protect(as, base + ph->p_vaddr, (ph->p_memsz + 0xFFF) & ~0xFFFULL, prot);
    }

    /* A PT_INTERP segment names the dynamic linker to hand the entry point
     * to.  Copy the path out for the caller to resolve through the VFS and
     * load in turn; the interpreter's own load is what turns a shared
     * object's entry into the process entry. */
    if (interp && interp_cap) {
        interp[0] = 0;
        for (uint16_t i = 0; i < eh->e_phnum; i++) {
            const elf64_phdr_t *ph =
                (const elf64_phdr_t *)(img + eh->e_phoff + (uint64_t)i * eh->e_phentsize);
            if (ph->p_type != ELF_PT_INTERP)
                continue;
            if (ph->p_offset + ph->p_filesz > size || ph->p_filesz == 0)
                return -1;
            uint32_t n = ph->p_filesz < interp_cap - 1 ? ph->p_filesz : interp_cap - 1;
            memcpy(interp, img + ph->p_offset, n);
            interp[n] = 0;
            break;
        }
    }

    if (eh->e_entry == 0 || base + eh->e_entry >= USER_VA_LIMIT)
        return -1;

    *entry = base + eh->e_entry;
    /* Report the table only if it actually landed in the address space.  A
     * bare phdr_vaddr of 0 paired with a non-zero count is what used to make
     * musl dereference NULL in __init_tls. */
    if (phdr)
        *phdr = phdr_vaddr;
    if (phnum)
        *phnum = phdr_vaddr ? eh->e_phnum : 0;
    return 1;
}

/* ----------------------------- a.out ----------------------------- *
 * Classic a.out with 8-byte fields.  The magic lives in the low 24 bits of
 * the first word.  OMAGIC puts text and data right after the header; ZMAGIC
 * page-aligns the text at file offset 0x1000.
 * ----------------------------------------------------------------- */
typedef struct {
    uint64_t a_magic;
    uint64_t a_text;
    uint64_t a_data;
    uint64_t a_bss;
    uint64_t a_syms;
    uint64_t a_entry;
    uint64_t a_trsize;
    uint64_t a_drsize;
} __attribute__((packed)) aout_exec_t;

#define AOUT_OMAGIC 0407
#define AOUT_NMAGIC 0410
#define AOUT_ZMAGIC 0411
#define AOUT_BASE   0x800000ULL

static uint32_t aout_magic(const uint8_t *img)
{
    return (uint32_t)img[0] | ((uint32_t)img[1] << 8) | ((uint32_t)img[2] << 16);
}

static int is_aout(const uint8_t *img, uint32_t size)
{
    if (size < sizeof(aout_exec_t))
        return 0;
    uint32_t m = aout_magic(img);
    return m == AOUT_OMAGIC || m == AOUT_NMAGIC || m == AOUT_ZMAGIC;
}

static int load_aout(addrspace_t *as, const uint8_t *img, uint32_t size, uint64_t *entry)
{
    const aout_exec_t *e        = (const aout_exec_t *)img;
    uint64_t           text_off = (aout_magic(img) == AOUT_ZMAGIC) ? 0x1000 : sizeof(aout_exec_t);
    uint64_t           data_off = text_off + e->a_text;

    if (data_off > size)
        return -2;

    uint64_t total = e->a_text + e->a_data + e->a_bss;
    if (total == 0 || AOUT_BASE + total > USER_VA_LIMIT)
        return -2;

    if (!vmm_alloc_range(as, AOUT_BASE, total, VM_USER | VM_WRITE | VM_EXEC))
        return -2;

    if (e->a_text && !vmm_copy_to_user(as, AOUT_BASE, img + text_off, e->a_text))
        return -2;

    uint64_t dsize = e->a_data;
    if (data_off + dsize > size)
        dsize = size - data_off;
    if (dsize && !vmm_copy_to_user(as, AOUT_BASE + e->a_text, img + data_off, dsize))
        return -2;

    *entry = AOUT_BASE + e->a_entry;
    return 2;
}

/* --------------------------- dispatch --------------------------- */
int load_executable(addrspace_t *as, const uint8_t *img, uint32_t size, uint64_t dyn_base,
                    uint64_t *entry, uint64_t *phdr, uint16_t *phnum, char *interp,
                    uint32_t interp_cap, int is_ldso)
{
    if (phdr)
        *phdr = 0;
    if (phnum)
        *phnum = 0;
    if (interp && interp_cap)
        interp[0] = 0;
    if (size < 4)
        return 0;
    if (is_elf(img))
        return load_elf(as, img, size, dyn_base, entry, phdr, phnum, interp, interp_cap, is_ldso);
    if (is_aout(img, size))
        return load_aout(as, img, size, entry);
    return 0;
}
