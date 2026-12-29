/*
 * Copyright (C) 2026 Free Software Foundation, Inc.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License along
 * with this program; if not, write to the Free Software Foundation, Inc.,
 * 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.
 */

/* A thread which takes an exception owns a reply port for the kernel RPC.
   The port is cached in ith_rpc_reply for the next exception of the thread,
   and must be released however the thread ends.  Several hundred threads
   each fault and end in six ways: the handler answers success; the handler
   answers failure and the task ends; the thread is terminated while it waits
   for the answer; the thread is aborted; the thread is suspended while the
   answer waits and resumed; the handler's port is dead.  The kernel port and
   kalloc_64 objects in use before and after each way must be the same; a
   release too many trips the kernel assertions.  */

#include <syscalls.h>
#include <testlib.h>
#include <mach/mach_types.h>
#include <mach/message.h>
#include <mach/exception.h>
#include <mach/port.h>
#include <mach/task_special_ports.h>
#include <mach/thread_special_ports.h>
#include <mach_debug/slab_info.h>
#include <mach.user.h>
#include <mach_port.user.h>
#include <mach_host.user.h>
#include <mach_debug.user.h>
#include <mach/thread_info.h>
#include <mach/task_info.h>

/* MIG does not put the server entry point in its header.  */
boolean_t exc_server (mach_msg_header_t *InHeadP, mach_msg_header_t *OutHeadP);

#if defined(__x86_64__) || defined(__i386__)
#define THREAD_STATE_FLAVOR	i386_THREAD_STATE
#define THREAD_STATE_COUNT	i386_THREAD_STATE_COUNT
#else
#error "Don't know which state to use on this platform"
#endif

#define N 200
#define TOLERANCE 4

/* Where each faulting thread reads: one page per thread and way, so that a
   page mapped by an earlier fault never hides a later one.  */
#define FAULT_BASE 0x10000000UL

enum way
{
  WAY_SUCCESS,
  WAY_FAIL,
  WAY_TERMINATE,
  WAY_ABORT,
  WAY_SUSPEND,
  WAY_DEAD,
};

static mach_port_t exc_port;
static mach_port_t sleep_port;
static mach_port_t stopped_thread;
static enum way way;

static long
slab_count (const char *name)
{
  cache_info_t *info = NULL;
  mach_msg_type_number_t count = 0;
  kern_return_t kr;
  long n = -1;

  kr = host_slab_info (mach_host_self (), &info, &count);
  ASSERT_RET (kr, "host_slab_info");
  for (mach_msg_type_number_t i = 0; i < count; i++)
    if (!strcmp (info[i].name, name))
      {
	n = info[i].nr_objs;
	break;
      }
  if (info)
    vm_deallocate (mach_task_self (), (vm_address_t) info,
		   count * sizeof (*info));
  ASSERT (n >= 0, "the kernel does not list the cache");
  return n;
}

/* msleep() allocates a new port each time; wait on one port instead.  */
static void
sleep_ms (uint32_t timeout)
{
  mach_msg (NULL, MACH_RCV_MSG | MACH_RCV_TIMEOUT | MACH_RCV_INTERRUPT,
	    0, 0, sleep_port, timeout, MACH_PORT_NULL);
}

/* The port names of this task which have a port right.  A dead name has no
   port object, and msleep() and the MIG stubs leave a named reply port for
   each call; counting only names which own a port leaves whatever port the
   kernel holds in its reply space unnamed here.  */
static long
live_port_names (void)
{
  mach_port_name_array_t names = NULL;
  mach_port_type_array_t types = NULL;
  mach_msg_type_number_t names_count = 0, types_count = 0;
  kern_return_t kr;
  long n = 0;

  kr = mach_port_names (mach_task_self (), &names, &names_count,
			&types, &types_count);
  ASSERT_RET (kr, "mach_port_names");
  for (mach_msg_type_number_t i = 0; i < names_count; i++)
    if (types[i] & (MACH_PORT_TYPE_SEND | MACH_PORT_TYPE_RECEIVE
		    | MACH_PORT_TYPE_SEND_ONCE))
      n++;
  if (names)
    vm_deallocate (mach_task_self (), (vm_address_t) names,
		   names_count * sizeof (*names));
  if (types)
    vm_deallocate (mach_task_self (), (vm_address_t) types,
		   types_count * sizeof (*types));
  return n;
}

static long
unseen_ports (void)
{
  /* The names first: this call's own reply port is a named port then and
     is counted in both numbers.  */
  long names = live_port_names ();
  long ports = slab_count ("ipc_port");
  return ports - names;
}

static mach_port_t
new_port (void)
{
  mach_port_t p;
  kern_return_t kr;

  kr = mach_port_allocate (mach_task_self (), MACH_PORT_RIGHT_RECEIVE, &p);
  ASSERT_RET (kr, "mach_port_allocate");
  kr = mach_port_insert_right (mach_task_self (), p, p,
			       MACH_MSG_TYPE_MAKE_SEND);
  ASSERT_RET (kr, "mach_port_insert_right");
  return p;
}

/* The faulting thread reads an unmapped address.  When a handler answers
   success or aborts the RPC after mapping the page, the read succeeds and
   the thread ends itself.  */
static void
faulting_routine (void *arg)
{
  volatile int *p = (volatile int *) arg;
  int x = *p;
  (void) x;
  thread_terminate (mach_thread_self ());
  FAILURE ("faulting thread did not end");
  for (;;)
    ;
}

/* Starts a suspended thread in TASK at ROUTINE(ARG), with a stack of its
   own.  The thread port is deallocated here; the thread keeps its own.  */
static void
start_one (task_t task, vm_offset_t fault_addr, mach_port_t thread_exc,
	   enum way w, uintptr_t index)
{
  const vm_size_t stack_size = vm_page_size * 4;
  vm_address_t stack, local_stack;
  thread_t thread;
  kern_return_t kr;
  struct i386_thread_state state;
  mach_msg_type_number_t state_count = THREAD_STATE_COUNT;
  long *top;

  kr = vm_allocate (mach_task_self (), &local_stack, vm_page_size, TRUE);
  ASSERT_RET (kr, "vm_allocate local stack");
  kr = vm_allocate (task, &stack, stack_size, TRUE);
  ASSERT_RET (kr, "vm_allocate stack");
  kr = vm_protect (task, stack, vm_page_size, FALSE, VM_PROT_NONE);
  ASSERT_RET (kr, "vm_protect stack");

  /* The argument and return address go at the top of the thread's stack.  */
  top = (long *) (local_stack + vm_page_size) - 1;
#ifdef __i386__
  *top = (long) (uintptr_t) fault_addr;
  *(top - 1) = 0;
#elif defined(__x86_64__)
  *top = 0;
#endif
  kr = vm_write (task, stack + stack_size - vm_page_size, local_stack,
		 vm_page_size);
  ASSERT_RET (kr, "vm_write stack");
  kr = vm_deallocate (mach_task_self (), local_stack, vm_page_size);
  ASSERT_RET (kr, "vm_deallocate local stack");

  kr = thread_create (task, &thread);
  ASSERT_RET (kr, "thread_create");
  if (thread_exc != MACH_PORT_NULL)
    {
      kr = thread_set_exception_port (thread, thread_exc);
      ASSERT_RET (kr, "thread_set_exception_port");
    }

  kr = thread_get_state (thread, THREAD_STATE_FLAVOR,
			 (thread_state_t) &state, &state_count);
  ASSERT_RET (kr, "thread_get_state");
  ASSERT (state_count == THREAD_STATE_COUNT, "bad state count");
#ifdef __i386__
  state.eip = (long) faulting_routine;
  state.uesp = (long) (stack + stack_size - sizeof (long) * 2);
  state.ebp = 0;
#elif defined(__x86_64__)
  state.rip = (long) faulting_routine;
  state.ursp = (long) (stack + stack_size - sizeof (long));
  state.rbp = 0;
  state.rdi = fault_addr;
#endif
  kr = thread_set_state (thread, THREAD_STATE_FLAVOR, (thread_state_t) &state,
			 THREAD_STATE_COUNT);
  ASSERT_RET (kr, "thread_set_state");

  kr = thread_resume (thread);
  ASSERT_RET (kr, "thread_resume");

  /* Our name for the thread; the handler gets its own from the exception.  */
  kr = mach_port_deallocate (mach_task_self (), thread);
  ASSERT_RET (kr, "mach_port_deallocate thread");
}

/* The thread-level and task-level exception handler.  */
kern_return_t
catch_exception_raise (mach_port_t exception_port, thread_t thread,
		       mach_port_t task, integer_t exception, integer_t code,
		       long_integer_t subcode)
{
  kern_return_t kr = KERN_SUCCESS;

  (void) exception_port;
  ASSERT (exception == EXC_BAD_ACCESS, "the fault was not EXC_BAD_ACCESS");
  ASSERT (code == KERN_INVALID_ADDRESS, "the fault was not invalid address");

  switch (way)
    {
    case WAY_SUCCESS:
    case WAY_ABORT:
    case WAY_SUSPEND:
      {
	vm_address_t addr = (vm_address_t) subcode;
	kr = vm_allocate (task, &addr, vm_page_size, FALSE);
	ASSERT_RET (kr, "vm_allocate fault page");
	if (way == WAY_ABORT)
	  {
	    kr = thread_abort (thread);
	    ASSERT_RET (kr, "thread_abort");
	  }
	else if (way == WAY_SUSPEND)
	  {
	    kr = thread_suspend (thread);
	    ASSERT_RET (kr, "thread_suspend");
	    stopped_thread = thread;
	  }
	kr = KERN_SUCCESS;
	break;
      }
    case WAY_FAIL:
      kr = KERN_FAILURE;
      break;
    case WAY_TERMINATE:
      kr = thread_terminate (thread);
      ASSERT_RET (kr, "thread_terminate");
      kr = KERN_SUCCESS;
      break;
    }
  if (way != WAY_SUSPEND)
    {
      kr = mach_port_deallocate (mach_task_self (), thread);
      ASSERT_RET (kr, "mach_port_deallocate exception thread");
    }
  kr = mach_port_deallocate (mach_task_self (), task);
  ASSERT_RET (kr, "mach_port_deallocate exception task");
  return way == WAY_FAIL ? KERN_FAILURE : KERN_SUCCESS;
}

/* Number of threads of TASK; the thread ports task_threads returns are
   deallocated here.  */
static int
task_nthreads (task_t task)
{
  thread_t *threads = NULL;
  mach_msg_type_number_t n = 0;
  kern_return_t kr;

  kr = task_threads (task, &threads, &n);
  ASSERT_RET (kr, "task_threads");
  for (mach_msg_type_number_t i = 0; i < n; i++)
    {
      kr = mach_port_deallocate (mach_task_self (), threads[i]);
      ASSERT_RET (kr, "mach_port_deallocate listed thread");
    }
  if (n)
    {
      kr = vm_deallocate (mach_task_self (), (vm_address_t) threads,
			  n * sizeof (*threads));
      ASSERT_RET (kr, "vm_deallocate thread list");
    }
  return n;
}

static void
wait_thread_gone (thread_t thread)
{
  struct thread_basic_info info;
  kern_return_t kr;

  for (int tries = 0; tries < 2000; tries++)
    {
      mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;
      kr = thread_info (thread, THREAD_BASIC_INFO, (thread_info_t) &info,
			&count);
      if (kr == MACH_SEND_INVALID_DEST)
	return;
      ASSERT_RET (kr, "thread_info");
      sleep_ms (10);
    }
  FAILURE ("the thread did not end");
}

static void
wait_task_gone (task_t task)
{
  struct task_basic_info info;
  kern_return_t kr;

  for (int tries = 0; tries < 2000; tries++)
    {
      mach_msg_type_number_t count = TASK_BASIC_INFO_COUNT;
      kr = task_info (task, TASK_BASIC_INFO, (task_info_t) &info, &count);
      if (kr == MACH_SEND_INVALID_DEST)
	return;
      ASSERT_RET (kr, "task_info");
      sleep_ms (10);
    }
  FAILURE ("the task did not end");
}

static void
wait_victim_empty (task_t victim)
{
  for (int tries = 0; tries < 2000; tries++)
    {
      if (task_nthreads (victim) == 0)
	return;
      sleep_ms (10);
    }
  FAILURE ("threads of the victim task did not end");
}

static void
run_victim_way (enum way w, const char *name)
{
  long before_ports, before_64, after_ports, after_64;
  kern_return_t kr;
  mach_msg_return_t mr;
  task_t victim;

  /* The task ends after the threads: the names the threads left in its
     space (their own calls) go with it, while a kernel reply port which
     the thread should have released is in no task's space and stays.  */
  sleep_ms (100);
  before_ports = unseen_ports ();
  before_64 = slab_count ("kalloc_64");
  kr = task_create (mach_task_self (), TRUE, &victim);
  ASSERT_RET (kr, "task_create victim");
  way = w;

  for (uintptr_t i = 0; i < N; i++)
    {
      vm_offset_t addr = FAULT_BASE
	+ ((vm_offset_t) w * N + i) * vm_page_size;
      start_one (victim, addr, exc_port, w, i);
      mr = mach_msg_server_once (exc_server, 4096, exc_port,
				 MACH_MSG_OPTION_NONE);
      if (w == WAY_TERMINATE || w == WAY_ABORT)
	ASSERT (mr == MACH_SEND_INVALID_DEST, "the reply port was alive");
      else
	ASSERT (mr == MACH_MSG_SUCCESS, "the handler did not reply");
      if (w == WAY_SUSPEND)
	{
	  ASSERT (stopped_thread != MACH_PORT_NULL,
		  "the suspended thread port was not kept");
	  kr = thread_resume (stopped_thread);
	  ASSERT_RET (kr, "thread_resume");
	  kr = mach_port_deallocate (mach_task_self (), stopped_thread);
	  ASSERT_RET (kr, "mach_port_deallocate suspended thread");
	  stopped_thread = MACH_PORT_NULL;
	}
    }

  wait_victim_empty (victim);
  kr = task_terminate (victim);
  ASSERT_RET (kr, "task_terminate victim");
  wait_task_gone (victim);
  kr = mach_port_deallocate (mach_task_self (), victim);
  ASSERT_RET (kr, "mach_port_deallocate victim");
  sleep_ms (100);
  after_ports = unseen_ports ();
  after_64 = slab_count ("kalloc_64");
  printf ("%s: unseen ports %ld -> %ld, kalloc_64 %ld -> %ld\n",
	  name, before_ports, after_ports, before_64, after_64);
  ASSERT (after_ports <= before_ports + TOLERANCE,
	  "ports were left for a thread which took an exception");
  ASSERT (after_64 <= before_64 + TOLERANCE,
	  "kalloc_64 blocks were left for a thread which took an exception");
}

static void
run_task_way (enum way w, const char *name)
{
  long before_ports, before_64, after_ports, after_64;
  kern_return_t kr;

  sleep_ms (100);
  before_ports = unseen_ports ();
  before_64 = slab_count ("kalloc_64");
  way = w;

  for (uintptr_t i = 0; i < N; i++)
    {
      task_t child;
      thread_t thread;
      mach_port_t dead = MACH_PORT_NULL;
      vm_address_t stack, local_stack;
      const vm_size_t stack_size = vm_page_size * 4;
      struct i386_thread_state state;
      mach_msg_type_number_t state_count = THREAD_STATE_COUNT;
      long *top;

      kr = task_create (mach_task_self (), TRUE, &child);
      ASSERT_RET (kr, "task_create");

      /* Set the exception port before the thread runs.  */
      if (w == WAY_FAIL)
	{
	  kr = task_set_exception_port (child, exc_port);
	  ASSERT_RET (kr, "task_set_exception_port");
	}
      else
	{
	  /* A port whose receive right is gone: the handler's port is dead.  */
	  dead = new_port ();
	  kr = task_set_exception_port (child, dead);
	  ASSERT_RET (kr, "task_set_exception_port dead");
	  kr = mach_port_mod_refs (mach_task_self (), dead,
				   MACH_PORT_RIGHT_RECEIVE, -1);
	  ASSERT_RET (kr, "mach_port_mod_refs dead");
	}

      kr = vm_allocate (mach_task_self (), &local_stack, vm_page_size, TRUE);
      ASSERT_RET (kr, "vm_allocate local stack");
      kr = vm_allocate (child, &stack, stack_size, TRUE);
      ASSERT_RET (kr, "vm_allocate stack");
      kr = vm_protect (child, stack, vm_page_size, FALSE, VM_PROT_NONE);
      ASSERT_RET (kr, "vm_protect stack");
      top = (long *) (local_stack + vm_page_size) - 1;
#ifdef __i386__
      *top = (long) (FAULT_BASE + (i * vm_page_size));
      *(top - 1) = 0;
#elif defined(__x86_64__)
      *top = 0;
#endif
      kr = vm_write (child, stack + stack_size - vm_page_size, local_stack,
		     vm_page_size);
      ASSERT_RET (kr, "vm_write stack");
      kr = vm_deallocate (mach_task_self (), local_stack, vm_page_size);
      ASSERT_RET (kr, "vm_deallocate local stack");

      kr = thread_create (child, &thread);
      ASSERT_RET (kr, "thread_create");
      if (w == WAY_FAIL)
	{
	  kr = thread_set_exception_port (thread, exc_port);
	  ASSERT_RET (kr, "thread_set_exception_port");
	}

      kr = thread_get_state (thread, THREAD_STATE_FLAVOR,
			     (thread_state_t) &state, &state_count);
      ASSERT_RET (kr, "thread_get_state");
      ASSERT (state_count == THREAD_STATE_COUNT, "bad state count");
#ifdef __i386__
      state.eip = (long) faulting_routine;
      state.uesp = (long) (stack + stack_size - sizeof (long) * 2);
      state.ebp = 0;
      /* The fault address is the argument at the top of the stack.  */
#elif defined(__x86_64__)
      state.rip = (long) faulting_routine;
      state.ursp = (long) (stack + stack_size - sizeof (long));
      state.rbp = 0;
      state.rdi = FAULT_BASE + (i * vm_page_size);
#endif
      kr = thread_set_state (thread, THREAD_STATE_FLAVOR,
			     (thread_state_t) &state, THREAD_STATE_COUNT);
      ASSERT_RET (kr, "thread_set_state");
      kr = thread_resume (thread);
      ASSERT_RET (kr, "thread_resume");

      if (w == WAY_FAIL)
	{
	  /* The thread's handler answers failure; the exception goes to the
	     task's handler, which answers failure too, and the task ends.  */
	  mach_msg_return_t mr;
	  mr = mach_msg_server_once (exc_server, 4096, exc_port,
				     MACH_MSG_OPTION_NONE);
	  ASSERT (mr == MACH_MSG_SUCCESS, "thread-level failure reply");
	  mr = mach_msg_server_once (exc_server, 4096, exc_port,
				     MACH_MSG_OPTION_NONE);
	  ASSERT (mr == MACH_MSG_SUCCESS, "task-level failure reply");
	}

      wait_task_gone (child);
      wait_thread_gone (thread);
      kr = mach_port_deallocate (mach_task_self (), thread);
      ASSERT_RET (kr, "mach_port_deallocate thread");
      kr = mach_port_deallocate (mach_task_self (), child);
      ASSERT_RET (kr, "mach_port_deallocate child");
      if (dead != MACH_PORT_NULL)
	{
	  kr = mach_port_deallocate (mach_task_self (), dead);
	  ASSERT_RET (kr, "mach_port_deallocate dead");
	}
    }

  sleep_ms (100);
  after_ports = unseen_ports ();
  after_64 = slab_count ("kalloc_64");
  printf ("%s: unseen ports %ld -> %ld, kalloc_64 %ld -> %ld\n",
	  name, before_ports, after_ports, before_64, after_64);
  ASSERT (after_ports <= before_ports + TOLERANCE,
	  "ports were left for a task which took an exception");
  ASSERT (after_64 <= before_64 + TOLERANCE,
	  "kalloc_64 blocks were left for a task which took an exception");
}

int
main (int argc, char *argv[], int envc, char *envp[])
{
  exc_port = new_port ();
  sleep_port = mach_reply_port ();

  run_victim_way (WAY_SUCCESS, "success");
  run_victim_way (WAY_TERMINATE, "terminate");
  run_victim_way (WAY_ABORT, "abort");
  run_victim_way (WAY_SUSPEND, "suspend");
  run_task_way (WAY_FAIL, "failure");
  run_task_way (WAY_DEAD, "dead port");
  return 0;
}
