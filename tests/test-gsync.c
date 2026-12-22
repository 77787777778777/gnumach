/*
 *  Copyright (C) 2024 Free Software Foundation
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

#include <syscalls.h>
#include <testlib.h>

#include <mach/machine/vm_param.h>
#include <mach/std_types.h>
#include <mach/mach_types.h>
#include <mach/vm_wire.h>
#include <mach/vm_statistics.h>
#include <mach_debug/slab_info.h>

#include <mach.user.h>
#include <gnumach.user.h>
#include <mach_debug.user.h>

/* Gsync flags.  */
#ifndef GSYNC_SHARED
# define GSYNC_SHARED      0x01
# define GSYNC_QUAD        0x02
# define GSYNC_TIMED       0x04
# define GSYNC_BROADCAST   0x08
# define GSYNC_MUTATE      0x10
#endif

static uint32_t single_shared;
static struct {
  uint32_t val1;
  uint32_t val2;
} single_shared_quad;

static void test_single()
{
  int err;
  single_shared = 0;
  err = gsync_wait(mach_task_self(), (vm_offset_t)&single_shared, 0, 0, 100, GSYNC_TIMED);
  ASSERT(err == KERN_TIMEDOUT, "gsync_wait did not timeout");

  single_shared = 1;
  err = gsync_wait(mach_task_self(), (vm_offset_t)&single_shared, 0, 0, 100, GSYNC_TIMED);
  ASSERT(err == KERN_INVALID_ARGUMENT, "gsync_wait on wrong value");
  err = gsync_wait(mach_task_self(), (vm_offset_t)&single_shared, 1, 0, 100, GSYNC_TIMED);
  ASSERT(err == KERN_TIMEDOUT, "gsync_wait again on correct value did not timeout");

  single_shared_quad.val1 = 1;
  single_shared_quad.val2 = 2;
  err = gsync_wait(mach_task_self(), (vm_offset_t)&single_shared_quad, 99, 88,
                   100, GSYNC_TIMED | GSYNC_QUAD);
  ASSERT(err == KERN_INVALID_ARGUMENT, "gsync_wait on wrong quad value");
  err = gsync_wait(mach_task_self(), (vm_offset_t)&single_shared_quad, 1, 2,
                   100, GSYNC_TIMED | GSYNC_QUAD);
  ASSERT(err == KERN_TIMEDOUT, "gsync_wait again on correct value did not timeout");

  err = gsync_wake(mach_task_self(), (vm_offset_t)&single_shared, 0, 0);
  ASSERT_RET(err, "gsync_wake with nobody waiting");

  err = gsync_wait(mach_task_self(), (vm_offset_t)&single_shared, 1, 0, 100, GSYNC_TIMED);
  ASSERT(err == KERN_TIMEDOUT, "gsync_wait not affected by previous gsync_wake");

  err = gsync_wake(mach_task_self(), (vm_offset_t)&single_shared, 0, GSYNC_BROADCAST);
  ASSERT_RET(err, "gsync_wake broadcast with nobody waiting");

  err = gsync_wait(mach_task_self(), (vm_offset_t)&single_shared, 1, 0, 100, GSYNC_TIMED);
  ASSERT(err == KERN_TIMEDOUT, "gsync_wait not affected by previous gsync_wake");

  err = gsync_wake(mach_task_self(), (vm_offset_t)&single_shared, 2, GSYNC_MUTATE);
  ASSERT_RET(err, "gsync_wake nobody + mutate");
  ASSERT(single_shared == 2, "gsync_wake single_shared did not mutate");

  err = gsync_wake(mach_task_self(), (vm_offset_t)&single_shared, 0, 0);
  ASSERT_RET(err, "gsync_wake nobody without mutate");
  err = gsync_wake(mach_task_self(), (vm_offset_t)&single_shared, 0, 0);
  ASSERT_RET(err, "gsync_wake 3a");
}

static void single_thread_setter(void *arg)
{
  int err;
  int val = (long)arg;

  /* It should be enough to sleep a bit for our creator to call
     gsync_wait(). To verify that the test is performed with the
     correct sequence, we also change the value so if the wait is
     called after our wake it will fail with KERN_INVALID_ARGUMENT */
  msleep(100);

  err = gsync_wake(mach_task_self(), (vm_offset_t)&single_shared, val, GSYNC_MUTATE);
  ASSERT_RET(err, "gsync_wake from thread + mutate");

  thread_terminate(mach_thread_self());
  FAILURE("thread_terminate");
}

static void test_single_from_thread()
{
  int err;
  single_shared = 10;
  test_thread_start(mach_task_self(), single_thread_setter, (void*)11);
  err = gsync_wait(mach_task_self(), (vm_offset_t)&single_shared, 10, 0, 0, 0);
  ASSERT_RET(err, "gsync_wait without timeout for wake from another thread");
  ASSERT(single_shared == 11, "wake didn't mutate");
}

/* Setter that mutates the word without waking: models an unlock
   whose wakeup RPC is lost (fault/cancel/suspend between the
   atomic exchange and gsync_wake).  The waiter must still return
   KERN_INVALID_ARGUMENT via its periodic recheck instead of
   sleeping forever (untimed) or for the full budget (timed). */
static void lost_wakeup_setter(void *arg)
{
  msleep(100);
  single_shared = (uint32_t)(long)arg;
  thread_terminate(mach_thread_self());
  FAILURE("thread_terminate");
}

static void test_lost_wakeup()
{
  int err;

  /* Untimed wait on a word mutated without a wake. */
  single_shared = 20;
  test_thread_start(mach_task_self(), lost_wakeup_setter, (void*)21);
  err = gsync_wait(mach_task_self(), (vm_offset_t)&single_shared, 20, 0, 0, 0);
  ASSERT(err == KERN_INVALID_ARGUMENT,
         "untimed wait did not notice lost wakeup via recheck");
  ASSERT(single_shared == 21, "lost wakeup setter didn't store");

  /* Timed with a budget far longer than the setter delay: the
     recheck must surface the change mid-budget, not at expiry
     (which would return KERN_TIMEDOUT after 5000 ms). */
  single_shared = 22;
  test_thread_start(mach_task_self(), lost_wakeup_setter, (void*)23);
  err = gsync_wait(mach_task_self(), (vm_offset_t)&single_shared, 22, 0,
                   5000, GSYNC_TIMED);
  ASSERT(err == KERN_INVALID_ARGUMENT,
         "timed wait did not notice lost wakeup via recheck");
  ASSERT(single_shared == 23, "timed lost wakeup setter didn't store");
}

/* Number of objects in the kernel's cache called NAME.  */
static unsigned long cache_objects(const char *name)
{
  cache_info_t *info = NULL;
  mach_msg_type_number_t count = 0;
  unsigned long objects = 0;
  int err, found = 0;

  err = host_slab_info(mach_host_self(), &info, &count);
  ASSERT_RET(err, "host_slab_info");
  for (mach_msg_type_number_t i = 0; i < count; i++)
    if (!strcmp(info[i].name, name))
      {
        objects = info[i].nr_objs;
        found = 1;
      }
  ASSERT(found, "no such kernel cache");
  err = vm_deallocate(mach_task_self(), (vm_address_t) info,
                      count * sizeof(*info));
  ASSERT_RET(err, "vm_deallocate");
  return objects;
}

/* Storing a value in another task with a wake maps its page into the
   kernel for a moment.  A mapping left behind uses a kernel map entry and
   keeps the memory object, and so its pages, after the task has
   deallocated it.  */
static void test_remote_wake()
{
  const vm_size_t pages = 2048;
  const vm_size_t size = pages * vm_page_size;
  unsigned long entries_before, entries_after;
  vm_statistics_data_t before, after;
  vm_address_t addr = 0;
  task_t child;
  vm_size_t o;
  int err;

  err = task_create(mach_task_self(), FALSE, &child);
  ASSERT_RET(err, "task_create");
  err = vm_allocate(child, &addr, size, TRUE);
  ASSERT_RET(err, "vm_allocate");
  entries_before = cache_objects("vm_map_entry");
  for (o = 0; o < size; o += vm_page_size)
    {
      /* Nobody waits, so the only effect is the store.  */
      err = gsync_wake(child, addr + o, 1, GSYNC_MUTATE);
      ASSERT_RET(err, "wake with nobody waiting");
    }
  entries_after = cache_objects("vm_map_entry");

  err = vm_statistics(mach_task_self(), &before);
  ASSERT_RET(err, "vm_statistics");
  err = vm_deallocate(child, addr, size);
  ASSERT_RET(err, "vm_deallocate");
  err = vm_statistics(mach_task_self(), &after);
  ASSERT_RET(err, "vm_statistics");

  printf("remote wake: map entries %lu before, %lu after %lu wakes\n",
         entries_before, entries_after, (unsigned long) pages);
  printf("remote wake: free pages %d before, %d after deallocating %lu\n",
         before.free_count, after.free_count, (unsigned long) pages);
  ASSERT(entries_after < entries_before + pages / 4,
         "a wake left a mapping in the kernel map");
  ASSERT(after.free_count >= before.free_count + pages - pages / 4,
         "pages of memory written by a wake not freed");

  err = task_terminate(child);
  ASSERT_RET(err, "task_terminate");
}

int main(int argc, char *argv[], int envc, char *envp[])
{
  test_single_from_thread();
  test_lost_wakeup();
  test_single();
  test_remote_wake();
  return 0;
}
