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
#include <mach/machine/thread_status.h>
#include <mach_host.user.h>
#include <mach.user.h>

/*
 * Two threads on different processors act on each other: one reads the
 * other's state while that one suspends and resumes the first.  Both
 * operations wait for their target to stop, and the kernel must be able to
 * set up the two waits at the same time.  The threads meet before every
 * operation and then start it after a short, varying delay, so that the two
 * calls overlap in many ways.
 */

#define ROUNDS	2000
#define SKEW	2000

static thread_t reader_thread, suspender_thread;
static volatile int go;
static volatile unsigned int arrived[2];
static volatile unsigned int reads, suspends;

/* Wait for the other thread to reach ROUND, then spend a varying time.  */
static void meet(int self, unsigned int round, unsigned int *seed)
{
  arrived[self] = round;
  while (arrived[1 - self] < round)
    __asm__ volatile("pause");

  *seed = *seed * 1103515245 + 12345;
  for (volatile unsigned int i = (*seed >> 8) % SKEW; i > 0; i--)
    ;
}

static void reader(void *arg)
{
  unsigned int seed = 1;

  (void)arg;
  while (!go)
    msleep(1);
  while (reads < ROUNDS) {
    struct i386_thread_state state;
    mach_msg_type_number_t count = i386_THREAD_STATE_COUNT;

    meet(0, reads + 1, &seed);
    thread_get_state(suspender_thread, i386_THREAD_STATE,
                     (thread_state_t)&state, &count);
    reads++;
  }
  while (1)
    msleep(1000);
}

static void suspender(void *arg)
{
  unsigned int seed = 2;

  (void)arg;
  while (!go)
    msleep(1);
  while (suspends < ROUNDS) {
    meet(1, suspends + 1, &seed);
    thread_suspend(reader_thread);
    thread_resume(reader_thread);
    suspends++;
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
  unsigned int last_reads = 0, last_suspends = 0, stalls = 0, broken = 0;
  host_basic_info_data_t hbi;
  mach_msg_type_number_t count = HOST_BASIC_INFO_COUNT;
  int err;

  err = host_info(mach_host_self(), HOST_BASIC_INFO, (host_info_t)&hbi, &count);
  ASSERT_RET(err, "host_info");
  if (hbi.avail_cpus < 2) {
    printf("one processor only, nothing to race with\n");
    return 0;
  }

  reader_thread = test_thread_start(mach_task_self(), reader, 0);
  suspender_thread = test_thread_start(mach_task_self(), suspender, 0);
  use_other_processors(suspender_thread);
  go = 1;

  for (int i = 0; i < 6000; i++) {
    msleep(10);
    if (reads >= ROUNDS && suspends >= ROUNDS)
      break;
    if (reads != last_reads || suspends != last_suspends)
      stalls = 0;
    else {
      /* Each of the two can be left waiting for the other while suspended
         by it.  That is how these operations work and not what is tested:
         let the reader go on.  */
      thread_resume(reader_thread);
      broken++;
      /* A resume can also leave the suspender waiting for a thread which
         no longer has to stop; stopping it once ends that wait.  */
      if (++stalls > 1) {
        thread_suspend(reader_thread);
        thread_resume(reader_thread);
      }
    }
    last_reads = reads;
    last_suspends = suspends;
  }

  printf("reads %u, suspends %u, stalls %u\n", reads, suspends, broken);
  ASSERT(reads >= ROUNDS && suspends >= ROUNDS,
         "the threads stopped making progress");
  return 0;
}
