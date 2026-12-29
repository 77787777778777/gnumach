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
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with the program ; if not, write to the Free Software
 * Foundation, Inc., 59 Temple Place - Suite 330, Boston, MA 02111-1307, USA.
 */

/* Two tasks share memory.  A copy of it, taken from one task, must stay as it
   is when the memory changes, also if an older copy is deallocated just while
   the new one is made.  */

#include <syscalls.h>
#include <testlib.h>

#include <mach/std_types.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>

#include <gnumach.user.h>
#include <mach.user.h>
#include <mach_host.user.h>

#define PAGES	256
#define SECONDS	20
#define TRIALS	50

static vm_offset_t memory, old_copy;
static volatile unsigned int wanted, released;

static void
pause (void)
{
  asm volatile ("rep; nop");
}

/* Deallocate the old copy whenever the other thread asks for it.  */
static void
release (void *arg)
{
  unsigned int round;

  for (round = 1;; round++)
    {
      while (wanted != round)
        pause ();
      ASSERT_RET (vm_deallocate (mach_task_self (), old_copy,
                                 PAGES * vm_page_size), "vm_deallocate");
      released = round;
    }
}

static void
fill (unsigned int value)
{
  int i;

  for (i = 0; i < PAGES; i++)
    *(volatile unsigned int *) (memory + i * vm_page_size) = value;
}

static vm_offset_t
copy_from (task_t task)
{
  mach_msg_type_number_t count;
  vm_offset_t data;

  ASSERT_RET (vm_read (task, memory, PAGES * vm_page_size, &data, &count),
              "vm_read");
  return data;
}

static unsigned int
seconds (void)
{
  time_value64_t t;

  ASSERT_RET (host_get_uptime64 (mach_host_self (), &t), "host_get_uptime64");
  return t.seconds;
}

int
main (int argc, char *argv[], int envc, char *envp[])
{
  unsigned int start, round, spins, least = 0, seed = 1, wrong = 0, pages = 0;
  vm_offset_t copy;
  task_t other;
  int i, n;

  ASSERT_RET (vm_allocate (mach_task_self (), &memory, PAGES * vm_page_size,
                           TRUE), "vm_allocate");
  fill (0);
  ASSERT_RET (vm_inherit (mach_task_self (), memory, PAGES * vm_page_size,
                          VM_INHERIT_SHARE), "vm_inherit");
  ASSERT_RET (task_create (mach_task_self (), TRUE, &other), "task_create");
  test_thread_start (mach_task_self (), release, 0);

  start = seconds ();
  for (round = 1; seconds () - start < SECONDS; round++)
    {
      /* Each page that is changed now goes to the old copy.  */
      old_copy = copy_from (other);
      fill (2 * round);

      wanted = round;
      if (round <= TRIALS)
        {
          /* Find out how long it takes to deallocate a copy.  */
          for (spins = 0; released != round; spins++)
            pause ();
          if (round == 1 || spins < least)
            least = spins;
          continue;
        }

      seed = seed * 1103515245 + 12345;
      for (spins = (seed >> 8) % (least + 1); spins > 0; spins--)
        pause ();
      copy = copy_from (other);
      while (released != round)
        pause ();

      fill (2 * round + 1);
      for (n = i = 0; i < PAGES; i++)
        n += *(volatile unsigned int *) (copy + i * vm_page_size) != 2 * round;
      wrong += n > 0;
      pages += n;
      ASSERT_RET (vm_deallocate (mach_task_self (), copy,
                                 PAGES * vm_page_size), "vm_deallocate");
    }

  printf ("copy-release: %u of %u copies have changed, %u pages\n",
          wrong, round - 1 - TRIALS, pages);
  ASSERT_RET (task_terminate (other), "task_terminate");
  ASSERT (wrong == 0, "what was written later is in a copy");
  return 0;
}
