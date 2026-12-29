/*
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 675 Mass Ave, Cambridge, MA 02139, USA.
 */

#include <syscalls.h>
#include <testlib.h>

#include <mach/mach_types.h>
#include <mach.user.h>
#include <gnumach.user.h>
#include <mach_host.user.h>

/*
 * Many threads use the same bucket of gsync.  Its mutex must not be handed
 * from one sleeping thread to the next: then each call takes a wake-up, once
 * some of them wait for it, and all threads together make far less calls than
 * one alone.  And with a lock like the one of a C library, everybody has to
 * get it, one at a time.
 */

#define THREADS		8
#define RUN_MS		1000
#define TURNS		300

/* Taken once: every call of mach_task_self takes a reference.  */
static mach_port_t self_task;

static volatile unsigned int stop;
static struct
{
  volatile unsigned int n;
  char pad[60];
} calls[THREADS];

static unsigned int word __attribute__((aligned(64)));

/* gsync_wake has no reply, so it can be called without a pause: in the tests
   reply ports are never freed.  */
static void caller(void *arg)
{
  long me = (long)arg;

  while (!stop) {
    int err = gsync_wake(self_task, (vm_offset_t)&word, 0, 0);
    ASSERT_RET(err, "gsync_wake");
    calls[me].n++;
  }
  thread_terminate(mach_thread_self());
  FAILURE("thread_terminate");
}

static unsigned int calls_in_a_while(void)
{
  unsigned int before = 0, after = 0;

  for (int i = 0; i < THREADS; i++)
    before += calls[i].n;
  msleep(RUN_MS);
  for (int i = 0; i < THREADS; i++)
    after += calls[i].n;
  return after - before;
}

/* 0: free, 1: taken, 2: taken and somebody may wait.  */
static volatile unsigned int lock __attribute__((aligned(64)));
static volatile unsigned int inside, turns, finished;

static void locker(void *arg)
{
  (void)arg;
  for (int i = 0; i < TURNS; i++) {
    if (!__sync_bool_compare_and_swap(&lock, 0, 1))
      while (__atomic_exchange_n(&lock, 2, __ATOMIC_ACQUIRE) != 0) {
        int err = gsync_wait(self_task, (vm_offset_t)&lock, 2, 0, 0, 0);
        ASSERT(err == KERN_SUCCESS || err == KERN_INVALID_ARGUMENT,
               "gsync_wait");
      }

    ASSERT(inside == 0, "two threads have the lock");
    inside = 1;
    turns++;
    inside = 0;

    if (__atomic_exchange_n(&lock, 0, __ATOMIC_RELEASE) == 2)
      ASSERT_RET(gsync_wake(self_task, (vm_offset_t)&lock, 0, 0),
                 "gsync_wake");
  }
  __atomic_add_fetch(&finished, 1, __ATOMIC_RELAXED);
  thread_terminate(mach_thread_self());
  FAILURE("thread_terminate");
}

int main(int argc, char *argv[], int envc, char *envp[])
{
  host_basic_info_data_t hbi;
  mach_msg_type_number_t count = HOST_BASIC_INFO_COUNT;
  int err = host_info(mach_host_self(), HOST_BASIC_INFO,
                      (host_info_t)&hbi, &count);
  ASSERT_RET(err, "host_info");
  self_task = mach_task_self();

  test_thread_start(self_task, caller, (void *)0);
  msleep(RUN_MS / 10);
  unsigned int one = calls_in_a_while();
  for (long i = 1; i < THREADS; i++)
    test_thread_start(self_task, caller, (void *)i);
  msleep(RUN_MS / 10);
  unsigned int all = calls_in_a_while();
  stop = 1;
  printf("%d processors: %u calls by one thread, %u by %d threads\n",
         hbi.avail_cpus, one, all, THREADS);
  ASSERT(all > one / 6, "the threads mostly wait for each other");

  for (long i = 0; i < THREADS; i++)
    test_thread_start(self_task, locker, 0);
  for (int i = 0; i < 300 && finished < THREADS; i++)
    msleep(100);
  printf("%u threads finished, %u turns\n", finished, turns);
  ASSERT(finished == THREADS, "a thread did not get the lock");
  ASSERT(turns == THREADS * TURNS, "turns were lost");
  return 0;
}
