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
 * Two threads touch the same new pages at about the same time.  The memory
 * was copied before, as after a fork, so the kernel looks through the
 * objects behind it for each page, and meanwhile the other thread can find
 * the page busy.  That thread has to be woken when the page is there.
 */

#include <testlib.h>
#include <syscalls.h>
#include <mach.user.h>
#include <mach_host.user.h>

#define PAGES	4096	/* touched in a round */
#define COPIES	8	/* and so many objects behind them */
#define ROUNDS	16
#define SPREAD	64	/* of the time between the two threads, in loops */
#define LIMIT	1000	/* of 10 ms, without a new page */

static vm_address_t area;
static volatile unsigned int rounds;		/* begun so far */
static volatile unsigned int touched[2];	/* by each thread, in all */

static void write_page(unsigned int page)
{
  *(volatile unsigned int *)(area + page * vm_page_size) = page + 1;
}

static void toucher(void *arg)
{
  int self = (long)arg;
  unsigned int n;

  for (n = 0; n < ROUNDS * PAGES; n++)
    {
      /* Go on together, one of the two a little later than the other.  */
      while (rounds * PAGES <= n || touched[!self] < n)
        asm volatile("pause");
      if (n / SPREAD % 2 == self)
        for (volatile unsigned int delay = n % SPREAD; delay > 0; delay--)
          ;

      write_page(n % PAGES);
      touched[self] = n + 1;
    }

  while (1)
    msleep(1000);
}

/* Memory whose first PAGES pages nobody has touched, in front of a chain
   of objects.  The copies and one page in each object keep it from being
   shortened.  */
static void prepare(vm_address_t copies[COPIES])
{
  vm_size_t size = (PAGES + COPIES) * vm_page_size;
  int i, err;

  err = vm_allocate(mach_task_self(), &area, size, TRUE);
  ASSERT_RET(err, "vm_allocate");
  for (i = 0; i < COPIES; i++)
    {
      write_page(PAGES + i);
      err = vm_allocate(mach_task_self(), &copies[i], size, TRUE);
      ASSERT_RET(err, "vm_allocate for a copy");
      err = vm_copy(mach_task_self(), area, size, copies[i]);
      ASSERT_RET(err, "vm_copy");
    }
}

int main(int argc, char *argv[], int envc, char *envp[])
{
  vm_size_t size = (PAGES + COPIES) * vm_page_size;
  vm_address_t copies[COPIES];
  host_basic_info_data_t info;
  mach_msg_type_number_t count = HOST_BASIC_INFO_COUNT;
  int err;

  err = host_info(mach_host_self(), HOST_BASIC_INFO, (host_info_t)&info,
                  &count);
  ASSERT_RET(err, "host_info");
  if (info.avail_cpus < 2)
    {
      printf("only one processor, no two faults at a time\n");
      return 0;
    }

  test_thread_start(mach_task_self(), toucher, (void *)0);
  test_thread_start(mach_task_self(), toucher, (void *)1);

  for (unsigned int round = 0; round < ROUNDS; round++)
    {
      unsigned int end = (round + 1) * PAGES, before = 0, still = 0;

      prepare(copies);
      rounds = round + 1;

      while (touched[0] < end || touched[1] < end)
        {
          unsigned int now = touched[0] + touched[1];

          msleep(10);
          still = now == before ? still + 1 : 0;
          before = now;
          if (still == LIMIT)
            {
              printf("page %u: thread %d has it, thread %d still waits\n",
                     touched[0] < touched[1] ? touched[0] : touched[1],
                     touched[0] < touched[1], touched[0] >= touched[1]);
              FAILURE("a thread was not woken");
            }
        }

      err = vm_deallocate(mach_task_self(), area, size);
      ASSERT_RET(err, "vm_deallocate");
      for (int i = 0; i < COPIES; i++)
        {
          err = vm_deallocate(mach_task_self(), copies[i], size);
          ASSERT_RET(err, "vm_deallocate for a copy");
        }
    }

  printf("%d pages, touched by two threads each\n", ROUNDS * PAGES);
  return 0;
}
