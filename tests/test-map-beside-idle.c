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
 * Two threads on different processors map and unmap memory in the same task
 * and, by big messages, in the kernel.  Others sleep and are woken all the
 * time, so that their processors go in and out of the idle loop.  A processor
 * which changes a mapping waits for the others, and must notice that they have
 * done their part whatever they do next.  Here they compute, without calling
 * the kernel, until the first thread has gone on.  If it does not go on, it
 * waits for them for ever.
 */

#include <syscalls.h>
#include <testlib.h>

#include <mach/std_types.h>
#include <mach/mach_types.h>

#include <mach.user.h>
#include <mach_host.user.h>

#define SECONDS		10
#define LIMIT		30000	/* milliseconds */
#define MAPPERS		2
#define SLEEPERS	3
#define SMALL		64
#define BIG		(160 * 1024)	/* more than the caches of kalloc hold */

static mach_port_t port[SLEEPERS];
static vm_address_t received_in[SLEEPERS], sent_from[MAPPERS];
static volatile uint32_t received[SLEEPERS], timed_out[SLEEPERS];
static volatile uint32_t rounds[MAPPERS];
static uint64_t longest[SLEEPERS];
static volatile int stop, stopped;
static uint64_t cycles;		/* in a millisecond */

static inline uint64_t timestamp(void)
{
  uint32_t low, high;

  __asm__ volatile("rdtsc" : "=a" (low), "=d" (high));
  return ((uint64_t)high << 32) | low;
}

static vm_address_t allocate(vm_size_t size)
{
  vm_address_t address = 0;
  int err = syscall_vm_allocate(mach_task_self(), &address, size, TRUE);

  ASSERT_RET(err, "vm_allocate");
  return address;
}

static void compute_until_mapped(unsigned int me)
{
  uint32_t before = rounds[0];
  uint64_t began = timestamp();

  while (rounds[0] == before && !stop)
    ASSERT(timestamp() - began < LIMIT * cycles,
           "a thread which maps memory stands still");
  if (timestamp() - began > longest[me])
    longest[me] = timestamp() - began;
}

static void sleeper(void *arg)
{
  unsigned int me = (unsigned long)arg;

  for (uint32_t i = 0; ; i++)
    {
      /* Also some timed sleeps, which end by the clock.  */
      int timed = i % 8 == 0;
      int err = mach_msg((mach_msg_header_t *)received_in[me],
                         MACH_RCV_MSG | (timed ? MACH_RCV_TIMEOUT : 0),
                         0, BIG, port[me], timed ? 1 : 0, MACH_PORT_NULL);

      if (err == MACH_RCV_TIMED_OUT)
        timed_out[me]++;
      else
        {
          ASSERT_RET(err, "mach_msg receive");
          received[me]++;
        }
      compute_until_mapped(me);
    }
}

static void mapper(void *arg)
{
  unsigned int me = (unsigned long)arg;
  mach_msg_header_t *message = (mach_msg_header_t *)sent_from[me];

  for (uint32_t i = 1; !stop; i++)
    {
      vm_address_t page = allocate(vm_page_size);
      int err;

      *(volatile int *)page = i;
      err = syscall_vm_deallocate(mach_task_self(), page, vm_page_size);
      ASSERT_RET(err, "vm_deallocate");

      message->msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MAKE_SEND, 0);
      message->msgh_size = i % 16 ? SMALL : BIG - 1024;
      message->msgh_remote_port = port[(i + me) % SLEEPERS];
      message->msgh_local_port = MACH_PORT_NULL;
      message->msgh_id = i;
      err = mach_msg(message, MACH_SEND_MSG | MACH_SEND_TIMEOUT,
                     message->msgh_size, 0, MACH_PORT_NULL, 0, MACH_PORT_NULL);
      if (err != MACH_SEND_TIMED_OUT)
        ASSERT_RET(err, "mach_msg send");

      /* Now and then let them fall asleep.  */
      for (volatile int k = 0; k < (int)(i % 7) * 300; k++)
        ;
      rounds[me] = i;
    }
  __sync_fetch_and_add(&stopped, 1);
  while (1)
    msleep(1000);
}

/* The set of the processors which are not in the default one.  */
static processor_set_t other_processors(void)
{
  processor_set_name_array_t psets = 0;
  mach_msg_type_number_t npsets = 0;
  mach_port_t assigned = MACH_PORT_NULL, control = MACH_PORT_NULL;
  int err = task_get_assignment(mach_task_self(), &assigned);

  ASSERT_RET(err, "task_get_assignment");
  err = host_processor_sets(mach_host_self(), &psets, &npsets);
  ASSERT_RET(err, "host_processor_sets");
  for (mach_msg_type_number_t i = 0; i < npsets; i++)
    {
      if (psets[i] == assigned)
        continue;
      err = host_processor_set_priv(host_priv(), psets[i], &control);
      ASSERT_RET(err, "host_processor_set_priv");
    }
  return control;
}

static void start(void (*routine)(void *), unsigned long arg,
                  processor_set_t set)
{
  thread_t thread = test_thread_start(mach_task_self(), routine, (void *)arg);
  int err = thread_assign(thread, set);

  ASSERT_RET(err, "thread_assign");
}

int main(int argc, char *argv[], int envc, char *envp[])
{
  processor_set_t others = other_processors();
  unsigned long i;
  uint64_t began;
  int err;

  if (others == MACH_PORT_NULL)
    {
      printf("only one processor, nothing to test\n");
      return 0;
    }

  began = timestamp();
  msleep(200);
  cycles = (timestamp() - began) / 200;

  for (i = 0; i < SLEEPERS; i++)
    {
      err = syscall_mach_port_allocate(mach_task_self(),
                                       MACH_PORT_RIGHT_RECEIVE, &port[i]);
      ASSERT_RET(err, "mach_port_allocate");
      received_in[i] = allocate(BIG + vm_page_size);
      start(sleeper, i, others);
    }
  for (i = 0; i < MAPPERS; i++)
    sent_from[i] = allocate(BIG);
  /* One stays beside this thread, which sleeps.  */
  test_thread_start(mach_task_self(), mapper, (void *)0);
  for (i = 1; i < MAPPERS; i++)
    start(mapper, i, others);

  msleep(SECONDS * 1000);
  stop = 1;
  while (stopped < MAPPERS)
    msleep(10);

  printf("%d and %d rounds; received %d %d %d, timed out %d %d %d\n",
         rounds[0], rounds[1], received[0], received[1], received[2],
         timed_out[0], timed_out[1], timed_out[2]);
  printf("longest waits for the first one: %d %d %d ms\n",
         (int)(longest[0] / cycles), (int)(longest[1] / cycles),
         (int)(longest[2] / cycles));
  for (i = 0; i < SLEEPERS; i++)
    ASSERT(received[i] > 0, "a thread did not run");
  return 0;
}
