/*
 * KVM paravirtualized clock source.
 *
 * Copyright (C) 2026 Free Software Foundation
 *
 * This program is free software ; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation ; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY ; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with the program ; if not, write to the Free Software
 * Foundation, Inc., 675 Mass Ave, Cambridge, MA 02139, USA.
 */

#include <stdint.h>

#include <mach/boolean.h>

#include <kern/cpu_number.h>
#include <kern/debug.h>
#include <kern/lock.h>

#include <i386/kvmclock.h>
#include <i386/locore.h>
#include <i386/msr.h>
#include <i386/proc_reg.h>
#include <i386/smp.h>
#include <i386/spl.h>
#include <i386/vm_param.h>

/* One for each processor: the host puts its time next to a reading of
 * that processor's time stamp counter, and those of two processors can
 * differ.  Cache line aligned so the host never shares the line with
 * anything else the kernel writes.  Volatile because the host writes it
 * asynchronously to guest execution.  */
static volatile struct {
	struct pvclock_vcpu_time_info	info;
} __attribute__((__aligned__(64))) kvmclock_pvti[NCPUS];

static boolean_t kvmclock_used = FALSE;

#if NCPUS > 1
/* The flag by which this host says that the times of all processors agree,
 * or 0 when it does not know that flag.  */
static uint8_t kvmclock_stable_flag = 0;

/* The last time that was read, by any processor.  */
static uint64_t kvmclock_last;
def_simple_lock_irq_data(static, kvmclock_last_lock)

/*
 * The times that the host gives two processors can differ by some
 * microseconds.  Give nobody an earlier one than what another has got.
 */
static uint64_t
kvmclock_not_before_last(uint64_t ns)
{
	spl_t	s = simple_lock_irq(&kvmclock_last_lock);

	if (ns < kvmclock_last)
		ns = kvmclock_last;
	else
		kvmclock_last = ns;
	simple_unlock_irq(s, &kvmclock_last_lock);
	return ns;
}
#endif

/*
 * Scale a TSC delta by the host supplied fraction, the result is
 * nanoseconds.  The product of the 64 bit delta and the 32 bit
 * fraction has up to 96 bits, and a 64 bit product overflows once the
 * delta stands for 2^32 ns, about 4.3 seconds after the host last
 * wrote the time info struct.  It is therefore taken in two halves:
 * the high word of the delta times the fraction, plus the low word
 * times the fraction shifted right by 32, which is the 96 bit product
 * shifted right by 32 exactly.
 */
uint64_t
kvmclock_scale(uint64_t delta, uint32_t mul, int8_t shift)
{
	if (shift < 0)
		delta >>= -shift;
	else
		delta <<= shift;
	return (delta >> 32) * (uint64_t) mul
	    + (((delta & 0xffffffff) * (uint64_t) mul) >> 32);
}

/*
 * Read the nanosecond clock.  The version protocol makes a tear free
 * read of the host fields possible, the barriers keep the compiler
 * from moving the field reads across the version reads.
 */
uint64_t
kvmclock_read_ns(void)
{
	volatile struct pvclock_vcpu_time_info *src
		= &kvmclock_pvti[cpu_number()].info;
	uint32_t	version;
	uint8_t		flags __attribute__((unused));
	uint64_t	delta, ns;

	do {
		version = src->version & ~1;
		__sync_synchronize();
		delta = read_tsc() - src->tsc_timestamp;
		ns = src->system_time
		    + kvmclock_scale(delta, src->tsc_to_system_mul,
				     src->tsc_shift);
		flags = src->flags;
		__sync_synchronize();
	} while (version != src->version);

#if NCPUS > 1
	if (!(flags & kvmclock_stable_flag))
		ns = kvmclock_not_before_last(ns);
#endif
	return ns;
}

/*
 * Register the time info struct of this processor with the host.  Returns
 * FALSE when the host does not fill it.
 */
static boolean_t
kvmclock_register(void)
{
	volatile struct pvclock_vcpu_time_info *info
		= &kvmclock_pvti[cpu_number()].info;
	int		i;

	wrmsr(MSR_KVM_SYSTEM_TIME_NEW,
	      (uint64_t) _kvtophys((vm_offset_t) info) | KVM_MSR_ENABLED);

	/* The host fills the struct when it next enters the guest,
	 * so make each poll an MSR read, the exit it causes hands the
	 * host the entry it needs.  The host fills on the first exit
	 * after the write above, so the loop is typically done after
	 * one iteration, the bound only guards a host that never
	 * fills, which falls back to the HPET read.  */
	for (i = 0; i < 100000 && info->version == 0; i++)
		(void) rdmsr(MSR_KVM_SYSTEM_TIME_NEW);
	return info->version != 0;
}

/*
 * Detect the KVM hypervisor and its kvmclock feature, register the
 * time info struct with the host and take over the high precision
 * clock read.  Returns TRUE when the kvmclock was taken, FALSE
 * when anything was missing, KVM, the feature, a responding host,
 * and the caller keeps the previous clock source.
 */
boolean_t
kvmclock_init(void)
{
	uint32_t	eax, ebx, ecx, edx;
	spl_t		s;

	/* kvmclock reads the TSC, no TSC means no CPUID and no
	 * kvmclock either.  */
	if (!CPU_HAS_FEATURE(CPU_FEATURE_TSC))
		return FALSE;

	eax = KVM_CPUID_SIGNATURE;
	ecx = 0;
	eax = KVM_CPUID_SIGNATURE;
	ecx = 0;
	cpuid(eax, ebx, ecx, edx);
	/* EBX carries the first four bytes of the KVMKVMKVM
	 * signature, enough to know the hypervisor.  */
	if (ebx != KVM_CPUID_SIGNATURE_EBX)
		return FALSE;

	eax = KVM_CPUID_FEATURES;
	ecx = 0;
	eax = KVM_CPUID_FEATURES;
	ecx = 0;
	cpuid(eax, ebx, ecx, edx);
	if (!(eax & KVM_FEATURE_CLOCKSOURCE2))
		return FALSE;

#if NCPUS > 1
	if (eax & KVM_FEATURE_CLOCKSOURCE_STABLE_BIT)
		kvmclock_stable_flag = PVCLOCK_TSC_STABLE_BIT;
#endif

	kvmclock_used = kvmclock_register();
	if (!kvmclock_used)
		return FALSE;

	/* hpc_init publishes the read and rebases the per tick
	 * reference, one place for every clock that can win.  */
	return TRUE;
}

/*
 * On the start of another processor, when the clock is in use already.
 */
void
kvmclock_init_ap(void)
{
	if (kvmclock_used && !kvmclock_register())
		panic("the host gives processor %d no time", cpu_number());
}
