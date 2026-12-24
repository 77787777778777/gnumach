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
 * A page table page which pmap_collect frees must not be walked any more.
 *
 * Thread A keeps the processor's cached directory entry for a 2 MB region of
 * its own loaded: it reads enough other pages to push translations out of the
 * TLB and then one page of the region.  Main takes memory until the pageout
 * daemon runs, which calls pmap_collect.  Thread B touches pages of its own in
 * 2 MB regions of their own, which keeps the daemon at it.  If A ever reads
 * anything but what main wrote into its region, its processor walked a page
 * table page which had been freed.
 *
 * Needs three processors at least, x86_64, and hardware which caches
 * directory entries, so KVM.  The window between the free and the flush is
 * short, so without a kernel which waits there the test is unlikely to catch
 * anything.  It names itself "pdc" for such a change to find, which counts in
 * the flag page the times it freed the page table page of the region, and
 * waits until A has read a page of the region which it had not in its TLB.
 */

#include <syscalls.h>
#include <testlib.h>

#include <mach/mach_types.h>
#include <mach/vm_statistics.h>
#include <mach.user.h>
#include <gnumach.user.h>
#include <mach_host.user.h>

#define A_ADDR		0x200000UL
#define A_PAGES		512
#define A_MARK		0xa1a10000UL
#define FLAG_ADDR	0x40000000UL
#define FILLER_PAGES	8192
#define B_ADDR		0x100000000UL
#define B_REGIONS	2048
#define B_MARK		0xb2000000UL
#define REGION		0x200000UL
/* About 2 ms between two regions of B.  */
#define B_PAUSE_CYCLES	5000000UL
/* Free memory, in thousandths: how far to take it at once, and no further than
   which to take it in small steps afterwards.  The pageout daemon starts when
   a segment is down to 6%, and allocations stop at 5%.  */
#define BULK_PERMILLE	90
#define FLOOR_PERMILLE	61
#define STEP_PAGES	128
#define WAIT_SECONDS	60
#define WINDOWS		5

struct flag {
  volatile unsigned long freed;	/* written by the kernel */
  volatile unsigned long ack;	/* written by A */
};

static struct flag *const flag = (struct flag *)FLAG_ADDR;
static vm_address_t fillers;
static unsigned long pages_taken;
static volatile unsigned long wrong_value, wrong_page;
static volatile int stop;
static volatile unsigned long a_loops, a_windows;

static void join_other_processors(void)
{
  processor_set_name_array_t psets = 0;
  mach_msg_type_number_t npsets = 0;
  mach_port_t own = MACH_PORT_NULL, control = MACH_PORT_NULL;
  int err;

  err = task_get_assignment(mach_task_self(), &own);
  ASSERT_RET(err, "task_get_assignment");
  err = host_processor_sets(mach_host_self(), &psets, &npsets);
  ASSERT_RET(err, "host_processor_sets");
  for (mach_msg_type_number_t i = 0; i < npsets; i++) {
    if (psets[i] == own)
      continue;
    err = host_processor_set_priv(host_priv(), psets[i], &control);
    ASSERT_RET(err, "host_processor_set_priv");
    err = thread_assign(mach_thread_self(), control);
    ASSERT_RET(err, "thread_assign");
    return;
  }
  FAILURE("no second processor set");
}

/* Push every other translation out of the TLB.  */
static unsigned long evict(void)
{
  unsigned long sum = 0;

  for (unsigned long i = 0; i < FILLER_PAGES; i++)
    sum += *(volatile unsigned long *)(fillers + i * vm_page_size);
  return sum;
}

static void check(unsigned long page)
{
  unsigned long value =
    *(volatile unsigned long *)(A_ADDR + page * vm_page_size);

  if (value != (A_MARK | page)) {
    wrong_value = value;
    wrong_page = page;
    stop = 1;
  }
}

static void thread_a(void *arg)
{
  (void)arg;
  unsigned long seen = 0;

  join_other_processors();
  while (!stop) {
    evict();
    check(0);
    for (unsigned long n = 0; n < 100000 && flag->freed == seen; n++)
      ;
    if (flag->freed != seen) {
      seen = flag->freed;
      /* A page whose translation evict() pushed out.  */
      check(16 + 8 * (seen % 32));
      flag->ack = seen;
      a_windows++;
    }
    a_loops++;
  }
  thread_terminate(mach_thread_self());
  FAILURE("thread_terminate");
}

static void thread_b(void *arg)
{
  (void)arg;
  join_other_processors();
  while (!stop)
    for (unsigned long j = 0; j < B_REGIONS && !stop; j++) {
      unsigned long value = *(volatile unsigned long *)(B_ADDR + j * REGION);
      if (value != (B_MARK | j)) {
        wrong_value = value;
        stop = 1;
      }
      unsigned long start = __builtin_ia32_rdtsc();
      while (__builtin_ia32_rdtsc() - start < B_PAUSE_CYCLES)
        ;
    }
  thread_terminate(mach_thread_self());
  FAILURE("thread_terminate");
}

static void allocate(vm_address_t *addr, vm_size_t size, boolean_t anywhere)
{
  int err = vm_allocate(mach_task_self(), addr, size, anywhere);
  ASSERT_RET(err, "vm_allocate");
}

static void wire(vm_address_t addr, vm_size_t size)
{
  int err = vm_wire(host_priv(), mach_task_self(), addr, size,
                    VM_PROT_READ | VM_PROT_WRITE);
  ASSERT_RET(err, "vm_wire");
}

static void statistics(vm_statistics_data_t *stats)
{
  int err = vm_statistics(mach_task_self(), stats);
  ASSERT_RET(err, "vm_statistics");
}

static void take_pages(unsigned long pages)
{
  vm_address_t addr = 0;
  allocate(&addr, pages * vm_page_size, TRUE);
  for (unsigned long i = 0; i < pages; i++)
    *(volatile unsigned long *)(addr + i * vm_page_size) = i;
  pages_taken += pages;
}

/* Take memory until the pageout daemon runs, which shows as faults on pages
   which were there already.  */
static void take_memory(void)
{
  vm_statistics_data_t stats;
  statistics(&stats);
  unsigned long total = (unsigned long)stats.free_count + stats.active_count
    + stats.inactive_count + stats.wire_count;
  unsigned long bulk = total * BULK_PERMILLE / 1000;
  unsigned long floor = total * FLOOR_PERMILLE / 1000;

  printf("pages: %lu in all, %lu free\n", total,
         (unsigned long)stats.free_count);
  while (!stop) {
    statistics(&stats);
    if ((unsigned long)stats.free_count <= bulk)
      break;
    unsigned long pages = (stats.free_count - bulk) / 2 + 1;
    take_pages(pages > 4096 ? 4096 : pages);
  }

  statistics(&stats);
  unsigned long faults = stats.faults, stepped = 0;
  while (!stop) {
    statistics(&stats);
    if ((unsigned long)stats.faults - faults > stepped + FILLER_PAGES / 2) {
      printf("pages were unmapped\n");
      break;
    }
    if ((unsigned long)stats.free_count <= floor) {
      printf("reached the floor\n");
      break;
    }
    take_pages(STEP_PAGES);
    stepped += STEP_PAGES;
    msleep(20);
  }
  statistics(&stats);
  printf("took %lu pages, %lu free\n", pages_taken,
         (unsigned long)stats.free_count);
}

int main(int argc, char *argv[], int envc, char *envp[])
{
  host_basic_info_data_t hbi;
  mach_msg_type_number_t count = HOST_BASIC_INFO_COUNT;
  int err = host_info(mach_host_self(), HOST_BASIC_INFO,
                      (host_info_t)&hbi, &count);
  ASSERT_RET(err, "host_info");
  if (hbi.avail_cpus < 3) {
    printf("fewer than three processors, nothing to race with\n");
    return 0;
  }

  vm_address_t a = A_ADDR, f = FLAG_ADDR, b = B_ADDR;
  allocate(&a, A_PAGES * vm_page_size, FALSE);
  for (unsigned long i = 0; i < A_PAGES; i++)
    *(volatile unsigned long *)(A_ADDR + i * vm_page_size) = A_MARK | i;
  allocate(&f, vm_page_size, FALSE);
  flag->freed = 0;
  flag->ack = 0;
  wire(FLAG_ADDR, vm_page_size);
  allocate(&fillers, FILLER_PAGES * vm_page_size, TRUE);
  wire(fillers, FILLER_PAGES * vm_page_size);

  allocate(&b, B_REGIONS * REGION, FALSE);
  for (unsigned long j = 0; j < B_REGIONS; j++)
    *(volatile unsigned long *)(B_ADDR + j * REGION) = B_MARK | j;

  /* The debugging change in the kernel watches this task.  */
  err = task_set_name(mach_task_self(), "pdc");
  ASSERT_RET(err, "task_set_name");

  test_thread_start(mach_task_self(), thread_a, 0);
  test_thread_start(mach_task_self(), thread_b, 0);
  msleep(500);
  take_memory();

  for (int i = 0; i < WAIT_SECONDS * 2 && !stop && a_windows < WINDOWS; i++) {
    msleep(500);
    if (i % 20 == 19) {
      vm_statistics_data_t stats;
      statistics(&stats);
      printf("after %d s: A went round %lu times, the table was freed %lu "
             "times, %lu faults, %lu pages free\n", (i + 1) / 2, a_loops,
             flag->freed, (unsigned long)stats.faults,
             (unsigned long)stats.free_count);
    }
  }
  stop = 1;
  printf("the table was freed %lu times, A read right after %lu of them, "
         "wrong value 0x%lx in page %lu\n", flag->freed, a_windows,
         wrong_value, wrong_page);
  ASSERT(wrong_value == 0,
         "a thread read through a freed page table");
  return 0;
}
