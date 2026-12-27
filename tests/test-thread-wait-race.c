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
 * Two threads on different processors act on each other: one reads or sets
 * the other's state while that one suspends and resumes the first.  Both
 * operations wait for their target to stop, and the kernel must be able to
 * set up the two waits at the same time.  The first one also holds its
 * target until it is done, so it must not be suspended before that: the
 * target could not resume it any more.  Then the suspended thread is also
 * aborted, as before a signal handler, and both read each other's state.
 * The threads meet before every operation and then start it after a short,
 * varying delay, so that the two calls overlap in many ways.
 */

#define ROUNDS	2000
#define SKEW	2000
#define STALL	2000	/* times 10 ms without progress */

static thread_t threads[2];
static volatile unsigned int arrived[2];
static volatile unsigned int done[2];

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

static void read_state(thread_t thread)
{
  struct i386_thread_state state;
  mach_msg_type_number_t count = i386_THREAD_STATE_COUNT;
  int err;

  err = thread_get_state(thread, i386_THREAD_STATE,
                         (thread_state_t)&state, &count);
  ASSERT_RET(err, "thread_get_state");
}

/* The same when this thread can be aborted meanwhile.  */
static void read_state_aborted(thread_t thread)
{
  struct i386_thread_state state;
  mach_msg_type_number_t count = i386_THREAD_STATE_COUNT;

  thread_get_state(thread, i386_THREAD_STATE, (thread_state_t)&state, &count);
}

/* Set state which does not disturb THREAD: no breakpoints.  */
static void set_state(thread_t thread)
{
  struct i386_debug_state state;
  int err;

  memset(&state, 0, sizeof(state));
  err = thread_set_state(thread, i386_DEBUG_STATE,
                         (thread_state_t)&state, i386_DEBUG_STATE_COUNT);
  ASSERT_RET(err, "thread_set_state");
}

static void suspend(thread_t thread)
{
  int err;

  err = thread_suspend(thread);
  ASSERT_RET(err, "thread_suspend");
  err = thread_resume(thread);
  ASSERT_RET(err, "thread_resume");
}

static void suspend_and_abort(thread_t thread)
{
  int err;

  err = thread_suspend(thread);
  ASSERT_RET(err, "thread_suspend");
  err = thread_abort(thread);
  ASSERT_RET(err, "thread_abort");
  err = thread_resume(thread);
  ASSERT_RET(err, "thread_resume");
}

static const struct {
  const char *name;
  void (*act[2])(thread_t);
} parts[] = {
  { "one reads, one suspends", { read_state, suspend } },
  { "one sets, one suspends", { set_state, suspend } },
  { "one reads, one suspends and aborts",
    { read_state_aborted, suspend_and_abort } },
  { "both read", { read_state, read_state } },
};

#define PARTS	(sizeof(parts) / sizeof(parts[0]))

static void act(void *arg)
{
  int self = (long)arg;
  unsigned int seed = 1 + self;

  while (threads[1] == MACH_PORT_NULL)
    msleep(1);
  while (done[self] < PARTS * ROUNDS) {
    meet(self, done[self] + 1, &seed);
    parts[done[self] / ROUNDS].act[self](threads[1 - self]);
    done[self]++;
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
  unsigned int last = 0, sum, stalls = 0;
  thread_t second;
  host_basic_info_data_t hbi;
  mach_msg_type_number_t count = HOST_BASIC_INFO_COUNT;
  int err;

  err = host_info(mach_host_self(), HOST_BASIC_INFO, (host_info_t)&hbi, &count);
  ASSERT_RET(err, "host_info");
  if (hbi.avail_cpus < 2) {
    printf("one processor only, nothing to race with\n");
    return 0;
  }

  threads[0] = test_thread_start(mach_task_self(), act, (void *)0);
  second = test_thread_start(mach_task_self(), act, (void *)1);
  use_other_processors(second);
  threads[1] = second;

  do {
    msleep(10);
    sum = done[0] + done[1];
    stalls = sum == last ? stalls + 1 : 0;
    last = sum;
  } while (sum < 2 * PARTS * ROUNDS && stalls < STALL);

  if (sum < 2 * PARTS * ROUNDS)
    printf("%s: stopped after %u and %u operations\n",
           parts[(done[0] < done[1] ? done[0] : done[1]) / ROUNDS].name,
           done[0] % ROUNDS, done[1] % ROUNDS);
  ASSERT(sum >= 2 * PARTS * ROUNDS, "the threads stopped making progress");
  return 0;
}
