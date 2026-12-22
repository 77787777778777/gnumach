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

#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <mach_debug/vm_info.h>
#include <mach_host.user.h>
#include <mach_port.user.h>
#include <mach_debug.user.h>
#include <mach.user.h>

/*
 * A processor writing to a page for the first time marks its page table
 * entry dirty.  The kernel rewrites live entries, for instance when it
 * unwires memory, and must not lose such a mark.  One thread writes to the
 * pages of a region from the last to the first while another unwires the
 * region on another processor, from the first to the last; every page
 * written must be reported dirty afterwards.
 */

#define PAGES	64
#define ROUNDS	3000

static volatile char *region;
static volatile unsigned int mapped, ready, start, done;
static volatile int writes;

static void writer(void *arg)
{
  (void)arg;
  for (unsigned int round = 1; ; round++) {
    while (mapped < round)
      __asm__ volatile("pause");
    for (int i = 0; i < PAGES; i++)
      (void)region[i * vm_page_size];
    ready = round;
    while (start < round)
      __asm__ volatile("pause");
    for (volatile unsigned int d = (round % 64) * 20; d > 0; d--)
      ;
    if (writes)
      for (int i = PAGES - 1; i >= 0; i--)
        region[i * vm_page_size] = 1;
    done = round;
  }
}

/* Where there is a second processor set, move THREAD to it, so that it
   runs on another processor than the rest of the task.  */
static void use_other_processors(thread_t thread)
{
  processor_set_name_array_t psets = 0;
  mach_msg_type_number_t npsets = 0;
  mach_port_t assigned = MACH_PORT_NULL;
  int err;

  err = task_get_assignment(mach_task_self(), &assigned);
  ASSERT_RET(err, "task_get_assignment");
  err = host_processor_sets(mach_host_self(), &psets, &npsets);
  ASSERT_RET(err, "host_processor_sets");
  for (mach_msg_type_number_t i = 0; i < npsets; i++) {
    if (psets[i] == assigned)
      continue;
    mach_port_t control = MACH_PORT_NULL;
    err = host_processor_set_priv(host_priv(), psets[i], &control);
    ASSERT_RET(err, "host_processor_set_priv");
    err = thread_assign(thread, control);
    ASSERT_RET(err, "thread_assign");
    return;
  }
}

/* One region: map it, race the writes against unwiring it, and return how
   many of its pages are reported dirty.  */
static int dirty_pages(unsigned int round)
{
  vm_address_t address = 0;
  vm_size_t size = PAGES * vm_page_size;
  vm_region_info_t info;
  mach_port_t object = MACH_PORT_NULL;
  vm_page_info_t buffer[4 * PAGES];
  vm_page_info_array_t pages = buffer;
  mach_msg_type_number_t count = 4 * PAGES;
  int err, dirty = 0, found = 0;

  err = vm_allocate(mach_task_self(), &address, size, TRUE);
  ASSERT_RET(err, "vm_allocate");
  region = (volatile char *)address;
  mapped = round;
  while (ready < round)
    __asm__ volatile("pause");

  err = vm_wire(host_priv(), mach_task_self(), address, size,
                VM_PROT_READ | VM_PROT_WRITE);
  ASSERT_RET(err, "vm_wire");
  start = round;
  err = vm_wire(host_priv(), mach_task_self(), address, size, VM_PROT_NONE);
  ASSERT_RET(err, "vm_wire to unwire");
  while (done < round)
    __asm__ volatile("pause");

  err = mach_vm_region_info(mach_task_self(), address, &info, &object);
  ASSERT_RET(err, "mach_vm_region_info");
  err = mach_vm_object_pages(object, &pages, &count);
  ASSERT_RET(err, "mach_vm_object_pages");
  vm_offset_t first = info.vri_offset + (address - info.vri_start);
  for (mach_msg_type_number_t i = 0; i < count; i++) {
    if (pages[i].vpi_offset < first || pages[i].vpi_offset >= first + size)
      continue;
    found++;
    if (pages[i].vpi_state & VPI_STATE_DIRTY)
      dirty++;
  }
  ASSERT(found == PAGES, "not every page of the region was reported");

  if (pages != buffer)
    vm_deallocate(mach_task_self(), (vm_address_t)pages,
                  count * sizeof pages[0]);
  mach_port_deallocate(mach_task_self(), object);
  err = vm_deallocate(mach_task_self(), address, size);
  ASSERT_RET(err, "vm_deallocate");
  return dirty;
}

int main(int argc, char *argv[], int envc, char *envp[])
{
  host_basic_info_data_t hbi;
  mach_msg_type_number_t count = HOST_BASIC_INFO_COUNT;
  unsigned int lost = 0, bad = 0;
  int err, dirty;

  err = host_info(mach_host_self(), HOST_BASIC_INFO, (host_info_t)&hbi, &count);
  ASSERT_RET(err, "host_info");
  if (hbi.avail_cpus < 2) {
    printf("one processor only, nothing to race with\n");
    return 0;
  }

  thread_t thread = test_thread_start(mach_task_self(), writer, 0);
  use_other_processors(thread);

  /* Pages which were only read must be clean, or nothing can be told.  */
  dirty = dirty_pages(1);
  ASSERT(dirty == 0, "pages which were only read are reported dirty");

  writes = 1;
  for (unsigned int round = 2; round < ROUNDS; round++) {
    dirty = dirty_pages(round);
    if (dirty != PAGES) {
      lost += PAGES - dirty;
      bad++;
    }
  }

  printf("pages left clean: %u, in %u of %d rounds\n", lost, bad, ROUNDS - 2);
  ASSERT(lost == 0, "a write left its page clean");
  return 0;
}
