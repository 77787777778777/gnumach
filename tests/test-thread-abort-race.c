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
#include <mach_host.user.h>
#include <mach.user.h>

/*
 * Two threads on different processors abort each other.  The kernel breaks
 * such a cycle by failing one of the calls; both threads must go on.
 */

#define ROUNDS	20000

static thread_t threads[2];
static volatile int go;
static volatile unsigned int aborts[2];

static void aborter(void *arg)
{
  long self = (long)arg;

  while (!go)
    msleep(1);
  while (aborts[self] < ROUNDS) {
    thread_abort(threads[1 - self]);
    aborts[self]++;
  }
  while (1)
    msleep(1000);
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

int main(int argc, char *argv[], int envc, char *envp[])
{
  threads[0] = test_thread_start(mach_task_self(), aborter, (void *)0);
  threads[1] = test_thread_start(mach_task_self(), aborter, (void *)1);
  use_other_processors(threads[1]);
  go = 1;

  for (int i = 0; i < 600; i++) {
    msleep(100);
    if (aborts[0] >= ROUNDS && aborts[1] >= ROUNDS)
      break;
  }

  printf("aborts %u and %u\n", aborts[0], aborts[1]);
  ASSERT(aborts[0] >= ROUNDS && aborts[1] >= ROUNDS,
         "the threads stopped making progress");
  return 0;
}
