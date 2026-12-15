/* 
 * Mach Operating System
 * Copyright (c) 1993,1992,1991,1990,1989,1988 Carnegie Mellon University
 * All Rights Reserved.
 * 
 * Permission to use, copy, modify and distribute this software and its
 * documentation is hereby granted, provided that both the copyright
 * notice and this permission notice appear in all copies of the
 * software, derivative works or modified versions, and any portions
 * thereof, and that both notices appear in supporting documentation.
 * 
 * CARNEGIE MELLON ALLOWS FREE USE OF THIS SOFTWARE IN ITS "AS IS"
 * CONDITION.  CARNEGIE MELLON DISCLAIMS ANY LIABILITY OF ANY KIND FOR
 * ANY DAMAGES WHATSOEVER RESULTING FROM THE USE OF THIS SOFTWARE.
 * 
 * Carnegie Mellon requests users of this software to return to
 * 
 *  Software Distribution Coordinator  or  Software.Distribution@CS.CMU.EDU
 *  School of Computer Science
 *  Carnegie Mellon University
 *  Pittsburgh PA 15213-3890
 * 
 * any improvements or extensions that they make and grant Carnegie Mellon
 * the rights to redistribute these changes.
 */
/*
 *	File:	mach/host_info.h
 *
 *	Definitions for host_info call.
 */

#ifndef	_MACH_HOST_INFO_H_
#define	_MACH_HOST_INFO_H_

#include <mach/machine.h>
#include <mach/machine/vm_types.h>

/*
 *	Generic information structure to allow for expansion.
 */
typedef integer_t	*host_info_t;	/* varying array of integers */

#define	HOST_INFO_MAX	(1024)		/* max array size */
typedef integer_t	host_info_data_t[HOST_INFO_MAX];

#define KERNEL_VERSION_MAX (512)
typedef char	kernel_version_t[KERNEL_VERSION_MAX];

/*
 *	Currently defined information.
 */
#define HOST_BASIC_INFO		1	/* basic info */
#define HOST_PROCESSOR_SLOTS	2	/* processor slot numbers */
#define HOST_SCHED_INFO		3	/* scheduling info */
#define	HOST_LOAD_INFO		4	/* avenrun/mach_factor info */
#ifdef __x86_64__
#define	HOST_EFI_SYSTAB		5	/* EFI System table. */
#endif /* __x86_64__ */
/* Kernel profiler counters (mach_msg block paths, handoff/invoke
 * hits and misses); only present in --enable-counters kernels,
 * flavor returns KERN_INVALID_ARGUMENT otherwise. */
#define	HOST_COUNTERS_INFO	6	/* kernel counters snapshot */

struct host_basic_info {
	integer_t	max_cpus;	/* max number of cpus possible */
	integer_t	avail_cpus;	/* number of cpus now available */
	rpc_vm_size_t	memory_size;	/* size of memory in bytes */
	cpu_type_t	cpu_type;	/* cpu type */
	cpu_subtype_t	cpu_subtype;	/* cpu subtype */
};

typedef	struct host_basic_info	host_basic_info_data_t;
typedef struct host_basic_info	*host_basic_info_t;
#define HOST_BASIC_INFO_COUNT \
		(sizeof(host_basic_info_data_t)/sizeof(integer_t))

struct host_sched_info {
	integer_t	min_timeout;	/* minimum timeout in milliseconds */
	integer_t	min_quantum;	/* minimum quantum in milliseconds */
};

typedef	struct host_sched_info	host_sched_info_data_t;
typedef struct host_sched_info	*host_sched_info_t;
#define HOST_SCHED_INFO_COUNT \
		(sizeof(host_sched_info_data_t)/sizeof(integer_t))

struct host_load_info {
	integer_t	avenrun[3];	/* scaled by LOAD_SCALE */
	integer_t	mach_factor[3];	/* scaled by LOAD_SCALE */
};

typedef struct host_load_info	host_load_info_data_t;
typedef struct host_load_info	*host_load_info_t;
#define	HOST_LOAD_INFO_COUNT \
		(sizeof(host_load_info_data_t)/sizeof(integer_t))

#ifdef __x86_64__
typedef uint64_t host_efi_systab_data_t;
typedef uint64_t *host_efi_systab_t;
#define	HOST_EFI_SYSTAB_COUNT \
		(sizeof(host_efi_systab_data_t)/sizeof(integer_t))

/* This is the address returned for the EFI system table in the case
   where UEFI is not available. */
#define HOST_NO_UEFI (~0ULL)

#endif /* __x86_64__ */

/* Snapshot layout for HOST_COUNTERS_INFO. Field order must match
 * the fill order in kern/host.c host_info(). Values are raw
 * mach_counter_t (unsigned int) widened to integer_t slots. */
struct host_counters_info {
	integer_t	invoke_hits;
	integer_t	invoke_misses;
	integer_t	invoke_csw;
	integer_t	handoff_hits;
	integer_t	handoff_misses;
	integer_t	msg_block_fast;
	integer_t	msg_block_slow;
	integer_t	msg_block_exc;
	integer_t	mqueue_send_block;
	integer_t	mqueue_receive_block_user;
	integer_t	exception_raise_block;
	integer_t	ast_taken_block;
	integer_t	swtch_block;
	integer_t	thread_switch_block;
	integer_t	thread_switch_handoff;
	integer_t	vm_fault_block_user;
	integer_t	vm_page_wait_block_user;
	/* Appended at the end so older readers of the first 17
	 * slots keep working: host_info() validates against its
	 * own build's count and returns the full current count. */
	integer_t	pv_eoi_hits;
	integer_t	pv_eoi_misses;
	/* Appended after PV EOI slots: thread_invoke TH_EV_STATE wakeups
	 * that found a waiter and took the full wakeup fallback. */
	integer_t	invoke_state_wakeups;
	/* Appended after invoke slot: mach_port_deallocate inline
	 * fast-path hits and generic-path fallbacks. */
	integer_t	port_dealloc_fast;
	integer_t	port_dealloc_slow;
	/* Appended after dealloc slots: mach_task_self /
	 * mach_thread_self inline copyout hits and fallbacks. */
	integer_t	self_copyout_fast;
	integer_t	self_copyout_slow;
	/* Appended after self slots: mach_port_allocate /
	 * mach_reply_port inline allocation hits and fallbacks. */
	integer_t	port_alloc_fast;
	integer_t	port_alloc_slow;
	/* Appended after alloc slots: mach_port_type and
	 * mach_port_get_refs read-lock fast-path hits/fallbacks. */
	integer_t	port_type_fast;
	integer_t	port_type_slow;
	integer_t	port_get_refs_fast;
	integer_t	port_get_refs_slow;
};

typedef	struct host_counters_info	host_counters_info_data_t;
typedef struct host_counters_info	*host_counters_info_t;
#define	HOST_COUNTERS_INFO_COUNT \
		(sizeof(host_counters_info_data_t)/sizeof(integer_t))

#endif	/* _MACH_HOST_INFO_H_ */
