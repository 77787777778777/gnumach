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

/*
 * Copies of memory which is mapped twice.  The kernel makes such a copy by
 * taking away write access to the pages: who writes to one later leaves the
 * old contents to the copy.  It goes over the pages only if one was mapped for
 * writing since the last copy, so a copy has to stay as it is whatever
 * happened before it.  And the copy of one page must not take longer because
 * there are many others.
 */

#include <syscalls.h>
#include <testlib.h>

#include <mach/std_types.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>

#include <gnumach.user.h>
#include <mach.user.h>
#include <mach4.user.h>
#include <mach_host.user.h>
#include <mach_port.user.h>

#define RW	(VM_PROT_READ | VM_PROT_WRITE)

#define PAGES	8

/* Sizes in pages, and how many copies are made of one page.  For pages after
   these, the kernel would ask the memory manager.  */
#define SMALL	16
#define LARGE	8192
#define COPIES	100

static volatile int *word(vm_offset_t memory, int page)
{
  return (volatile int *)(memory + page * vm_page_size);
}

static vm_offset_t copy(vm_offset_t memory, vm_size_t size)
{
  mach_msg_type_number_t count;
  vm_offset_t data;

  ASSERT_RET(vm_read(mach_task_self(), memory, size, &data, &count),
             "vm_read");
  return data;
}

static void release(vm_offset_t memory, vm_size_t size)
{
  ASSERT_RET(vm_deallocate(mach_task_self(), memory, size), "vm_deallocate");
}

/* Allocate memory and map it a second time at *AGAIN.  */
static vm_offset_t allocate(vm_size_t size, vm_offset_t *again)
{
  vm_offset_t memory;
  mach_port_t proxy;

  ASSERT_RET(vm_allocate(mach_task_self(), &memory, size, TRUE),
             "vm_allocate");
  *word(memory, 0) = 0;
  ASSERT_RET(vm_region_create_proxy(mach_task_self(), memory, RW, size,
                                    &proxy), "vm_region_create_proxy");
  *again = 0;
  ASSERT_RET(vm_map(mach_task_self(), again, size, 0, TRUE, proxy, 0, FALSE,
                    RW, RW, VM_INHERIT_NONE), "vm_map");
  ASSERT_RET(mach_port_deallocate(mach_task_self(), proxy),
             "mach_port_deallocate");
  return memory;
}

/* The pages at READ are also at WRITE.  Copy them and write to them.  The copy
   has to stay as it is.  */
static void copy_and_write(vm_offset_t read, vm_offset_t write,
                           const char *when)
{
  static int number;
  int old[PAGES], i, wrong = 0;
  vm_offset_t data;

  for (i = 0; i < PAGES; i++)
    old[i] = *word(read, i);
  data = copy(read, PAGES * vm_page_size);
  for (i = 0; i < PAGES; i++)
    *word(write, i) = ++number;
  for (i = 0; i < PAGES; i++)
    wrong += *word(data, i) != old[i];
  printf("copy-shared: %s: %d of %d pages of the copy have changed\n", when,
         wrong, PAGES);
  ASSERT(wrong == 0, "what was written later is in the copy");
  release(data, PAGES * vm_page_size);
}

static void look_only(vm_offset_t memory)
{
  release(copy(memory, PAGES * vm_page_size), PAGES * vm_page_size);
}

static void one_thread(void)
{
  vm_size_t size = PAGES * vm_page_size;
  vm_offset_t second, first = allocate(size, &second);
  int i;

  for (i = 0; i < 3; i++)
    {
      copy_and_write(first, second, "written before");
      copy_and_write(first, first, "written through the other mapping");
    }
  look_only(first);
  copy_and_write(first, second, "copied before");

  /* This maps the pages for writing, and nobody writes to them.  */
  look_only(first);
  ASSERT_RET(vm_wire(host_priv(), mach_task_self(), second, size, RW),
             "vm_wire");
  copy_and_write(first, second, "wired before");
  look_only(first);
  copy_and_write(first, second, "wired, and copied before");
}

/* How long COPIES copies of one page take, in microseconds.  */
static int time_copies(int pages)
{
  vm_offset_t second, memory = allocate(pages * vm_page_size, &second);
  time_value64_t from, to;
  int i, k, us, best = 0;

  for (i = 0; i < pages; i++)
    *word(memory, i) = i;
  release(copy(memory, vm_page_size), vm_page_size);

  /* The best of some rounds, others can be longer for other reasons.  */
  for (k = 0; k < 5; k++)
    {
      ASSERT_RET(host_get_uptime64(mach_host_self(), &from),
                 "host_get_uptime64");
      for (i = 0; i < COPIES; i++)
        release(copy(memory, vm_page_size), vm_page_size);
      ASSERT_RET(host_get_uptime64(mach_host_self(), &to),
                 "host_get_uptime64");
      us = (int)(to.seconds - from.seconds) * 1000000
        + (int)(to.nanoseconds - from.nanoseconds) / 1000;
      if (k == 0 || us < best)
        best = us;
    }
  release(memory, pages * vm_page_size);
  release(second, pages * vm_page_size);
  return best;
}

int main(int argc, char *argv[], int envc, char *envp[])
{
  mach_port_t manager;
  int small, large;

  /* Memory gets a pager before it is mapped a second time.  Its messages can
     wait, the test never needs an answer.  */
  ASSERT_RET(mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
                                &manager), "mach_port_allocate");
  ASSERT_RET(vm_set_default_memory_manager(host_priv(), &manager),
             "vm_set_default_memory_manager");

  one_thread();

  small = time_copies(SMALL);
  large = time_copies(LARGE);
  printf("copy-shared: %d copies of a page: %d us with %d pages, "
         "%d us with %d\n", COPIES, small, SMALL, large, LARGE);
  /* A copy which goes over all pages takes much longer than this.  */
  ASSERT(large < 10 * small + 10000,
         "the copy of a page takes longer when there are others");
  return 0;
}
