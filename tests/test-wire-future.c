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
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.
 */

/*
 * After vm_wire_all with VM_WIRE_FUTURE all new memory of a task is wired,
 * also next to memory which it had before and which is not.
 */

#include <syscalls.h>
#include <testlib.h>

#include <mach/vm_statistics.h>
#include <mach/vm_wire.h>

#include <mach.user.h>
#include <gnumach.user.h>

#define PAGES	256
#define SIZE	(PAGES * vm_page_size)

static int wired(void)
{
  struct vm_statistics st;
  int err = vm_statistics(mach_task_self(), &st);

  ASSERT_RET(err, "vm_statistics");
  return st.wire_count;
}

/* How many more pages are wired after memory was allocated at ADDR.  */
static int wired_by(const char *where, vm_offset_t addr)
{
  int before = wired(), after;
  int err = vm_allocate(mach_task_self(), &addr, SIZE, FALSE);

  ASSERT_RET(err, "vm_allocate");
  after = wired();
  printf("wire-future: %s: %d of %d pages wired\n", where, after - before,
         PAGES);
  return after - before;
}

int main(int argc, char *argv[], int envc, char *envp[])
{
  vm_offset_t start = 0, older;
  int before, behind, alone, err;

  /* Of seven free pieces in a row allocate the third.  The second and the
     fourth are next to it, and the sixth is next to nothing.  The third is
     allocated by itself: what vm_allocate finds a place for can become a part
     of the memory in front of it, and that is not extended any more.  */
  err = vm_allocate(mach_task_self(), &start, 7 * SIZE, TRUE);
  ASSERT_RET(err, "vm_allocate");
  err = vm_deallocate(mach_task_self(), start, 7 * SIZE);
  ASSERT_RET(err, "vm_deallocate");
  older = start + 2 * SIZE;
  err = vm_allocate(mach_task_self(), &older, SIZE, FALSE);
  ASSERT_RET(err, "vm_allocate");

  err = vm_wire_all(host_priv(), mach_task_self(), VM_WIRE_FUTURE);
  ASSERT_RET(err, "vm_wire_all");

  alone = wired_by("next to nothing", start + 5 * SIZE);
  before = wired_by("in front of older memory", start + SIZE);
  behind = wired_by("behind older memory", start + 3 * SIZE);
  ASSERT(alone >= PAGES, "new memory is not wired");
  ASSERT(before >= PAGES, "new memory in front of older memory is not wired");
  ASSERT(behind >= PAGES, "new memory behind older memory is not wired");

  err = vm_wire_all(host_priv(), mach_task_self(), VM_WIRE_NONE);
  ASSERT_RET(err, "vm_wire_all");
  return 0;
}
