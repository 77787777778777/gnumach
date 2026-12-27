/*
 *  Copyright (C) 2026 Free Software Foundation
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

/* When a program touches new memory page by page, the kernel puts the page
   before into the queue of the inactive pages and clears its reference bit.
   Another thread of the program, on another processor, must not be interrupted
   for each of these pages.  It looks at the time stamp counter all the time
   and counts the pauses.  What counts is the round with the fewest of them, as
   a virtual machine can have pauses of its own.  */

#include <syscalls.h>
#include <testlib.h>

#include <mach/machine/vm_param.h>

#include <mach.user.h>
#include <mach_host.user.h>

#define PAGES	4096
#define ROUNDS	10
#define LOOKS	100000

static mach_port_t other_set;
static volatile unsigned long looks, pauses;

/* The control port of a processor set beside the default one that has a
   processor.  All processors but the first are in it.  */
static mach_port_t
find_other_set (void)
{
  processor_set_name_t default_set;
  processor_set_name_array_t sets;
  mach_msg_type_number_t nsets, i;
  int err;

  err = processor_set_default (mach_host_self (), &default_set);
  ASSERT_RET (err, "processor_set_default");
  err = host_processor_sets (mach_host_self (), &sets, &nsets);
  ASSERT_RET (err, "host_processor_sets");

  for (i = 0; i < nsets; i++)
    {
      processor_set_basic_info_data_t info;
      mach_msg_type_number_t count = PROCESSOR_SET_BASIC_INFO_COUNT;
      mach_port_t owner, set;

      if (sets[i] == default_set)
	continue;

      err = processor_set_info (sets[i], PROCESSOR_SET_BASIC_INFO, &owner,
				(processor_set_info_t) &info, &count);
      ASSERT_RET (err, "processor_set_info");
      if (info.processor_count == 0)
	continue;

      err = host_processor_set_priv (host_priv (), sets[i], &set);
      ASSERT_RET (err, "host_processor_set_priv");
      return set;
    }

  return MACH_PORT_NULL;
}

static unsigned long long
cycles (void)
{
  unsigned int low, high;

  __asm__ volatile ("rdtsc" : "=a" (low), "=d" (high));
  return (unsigned long long) high << 32 | low;
}

static unsigned long
uptime (void)
{
  time_value64_t time;
  int err = host_get_uptime64 (mach_host_self (), &time);

  ASSERT_RET (err, "host_get_uptime64");
  return time.seconds * 1000000 + time.nanoseconds / 1000;
}

static void
watch (void *arg)
{
  unsigned long long first, last, now, usual;
  int i, err;

  err = thread_assign (mach_thread_self (), other_set);
  ASSERT_RET (err, "thread_assign");

  /* How long does it take to look once?  */
  first = last = cycles ();
  for (i = 0; i < LOOKS; i++)
    last = cycles ();
  usual = (last - first) / LOOKS;

  for (;;)
    {
      now = cycles ();
      if (now - last > 10 * usual)
	pauses++;
      last = now;
      looks++;
    }
}

int
main (int argc, char *argv[], int envc, char *envp[])
{
  unsigned long fewest = 0, took_then = 0;
  int round, i, err;

  other_set = find_other_set ();
  if (other_set == MACH_PORT_NULL)
    {
      printf ("only one processor, nobody to interrupt\n");
      return 0;
    }

  test_thread_start (mach_task_self (), watch, 0);
  while (looks == 0)
    msleep (10);

  for (round = 0; round < ROUNDS; round++)
    {
      vm_address_t address = 0;
      unsigned long looked, paused, took;

      err = vm_allocate (mach_task_self (), &address, PAGES * vm_page_size,
			 TRUE);
      ASSERT_RET (err, "vm_allocate");

      looked = looks;
      paused = pauses;
      took = uptime ();
      for (i = 0; i < PAGES; i++)
	*(volatile char *) (address + i * vm_page_size) = 1;
      took = uptime () - took;
      looked = looks - looked;
      paused = pauses - paused;

      err = vm_deallocate (mach_task_self (), address, PAGES * vm_page_size);
      ASSERT_RET (err, "vm_deallocate");

      ASSERT (looked > PAGES, "the other thread did not run");
      if (round == 0 || paused < fewest)
	{
	  fewest = paused;
	  took_then = took;
	}
    }

  printf ("reference-interrupts: %d pages touched in %lu us, with %lu pauses of"
	  " the other thread\n", PAGES, took_then, fewest);
  ASSERT (fewest < PAGES / 4, "interrupted for the pages of another thread");
  return 0;
}
