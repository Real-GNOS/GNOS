/* SPDX-License-Identifier: GPL-2.0 */
/*
 * cpuid.h — x86 CPUID: kernel API plus the /dev/cpu/N/cpuid device. (GPLv2)
 */
#ifndef GNUCOS_CPUID_H
#define GNUCOS_CPUID_H

#include <stdint.h>

/* Execute CPUID(leaf, subleaf) and return EAX/EBX/ECX/EDX through a/b/c/d.
 * cpuid() is the subleaf-0 form.  Available to any kernel code that needs
 * feature bits; user space reaches the same instruction through the device. */
void cpuid_count(uint32_t leaf, uint32_t subleaf, uint32_t *a, uint32_t *b, uint32_t *c,
                 uint32_t *d);
void cpuid(uint32_t leaf, uint32_t *a, uint32_t *b, uint32_t *c, uint32_t *d);

/* Publish /dev/cpu/N/cpuid for every online CPU.  Call before
 * chrdev_populate(), which creates the nodes. */
void cpuid_init(void);

#endif /* GNUCOS_CPUID_H */
