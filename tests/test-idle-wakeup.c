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
 * A thread on an otherwise idle processor is woken again and again, at
 * moments spread over the time it takes that processor to go to sleep.
 * No wakeup may be lost, also one which arrives between the processor's
 * last look for work and its halt.
 *
 * Then the same with a second thread, which goes to sleep on that
 * processor at about the moment when the first one is woken.  The first
 * one must not have to wait for the next clock tick.
 *
 * At last the first thread is not woken at that moment.  It is ready and
 * waits for the processor with a low priority, and gets its priority back.
 */

#include <testlib.h>
#include <syscalls.h>
#include <mach.user.h>
#include <mach_port.user.h>
#include <mach_host.user.h>
#include <mach/thread_switch.h>

#define ROUNDS		50000
#define ROUNDS_BESIDE	5000	/* with the second thread */
#define SPREAD		20000	/* of the delay before a wakeup, in loops */
#define BUSY		10000	/* of the second thread, in loops */
#define SPINS		100000	/* before going to sleep for an answer */
#define SLEEPS		200	/* of 10 ms, before giving a wakeup up */

static mach_port_t other_set;	/* the set with the other processors */
static mach_port_t wakeup_port;
static mach_port_t busy_port;
static mach_port_t yield_port;
static thread_t sleeper_thread;
static thread_t yielder_thread;
static volatile int answered;
static volatile int busy_done;

static void sleeper(void *arg)
{
  mach_msg_header_t msg;
  int err;

  sleeper_thread = mach_thread_self();
  err = thread_assign(sleeper_thread, other_set);
  ASSERT_RET(err, "thread_assign");

  while (1)
    {
      err = mach_msg(&msg, MACH_RCV_MSG, 0, sizeof(msg), wakeup_port,
                     MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
      ASSERT_RET(err, "mach_msg receive");
      answered = msg.msgh_id;
    }
}

/* The second thread: each message keeps it busy for a while.  */
static void busy(void *arg)
{
  mach_msg_header_t msg;
  int err;

  err = thread_assign(mach_thread_self(), *(mach_port_t *)arg);
  ASSERT_RET(err, "thread_assign");

  while (1)
    {
      err = mach_msg(&msg, MACH_RCV_MSG, 0, sizeof(msg), busy_port,
                     MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
      ASSERT_RET(err, "mach_msg receive");
      for (volatile int i = BUSY; i > 0; i--)
        ;
      busy_done = msg.msgh_id;
    }
}

/* The first thread in the last part: with each message it leaves the
   processor to the second thread until that one is done.  */
static void yielder(void *arg)
{
  mach_msg_header_t msg;
  int err;

  yielder_thread = mach_thread_self();
  err = thread_assign(yielder_thread, *(mach_port_t *)arg);
  ASSERT_RET(err, "thread_assign");

  while (1)
    {
      err = mach_msg(&msg, MACH_RCV_MSG, 0, sizeof(msg), yield_port,
                     MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
      ASSERT_RET(err, "mach_msg receive");
      while (busy_done != msg.msgh_id)
        thread_switch(MACH_PORT_NULL, SWITCH_OPTION_DEPRESS, 1000);
      answered = msg.msgh_id;
    }
}

/* Return a set with processors other than the default one, if any.  */
static mach_port_t find_other_set(void)
{
  processor_set_name_t default_set;
  processor_set_name_array_t sets;
  mach_msg_type_number_t nsets;
  int err;

  err = processor_set_default(mach_host_self(), &default_set);
  ASSERT_RET(err, "processor_set_default");
  err = host_processor_sets(mach_host_self(), &sets, &nsets);
  ASSERT_RET(err, "host_processor_sets");

  for (mach_msg_type_number_t i = 0; i < nsets; i++)
    {
      processor_set_basic_info_data_t info;
      mach_msg_type_number_t count = PROCESSOR_SET_BASIC_INFO_COUNT;
      mach_port_t owner, set;

      if (sets[i] == default_set)
        continue;

      err = processor_set_info(sets[i], PROCESSOR_SET_BASIC_INFO, &owner,
                               (processor_set_info_t)&info, &count);
      ASSERT_RET(err, "processor_set_info");
      if (info.processor_count == 0)
        continue;

      err = host_processor_set_priv(host_priv(), sets[i], &set);
      ASSERT_RET(err, "host_processor_set_priv");
      return set;
    }

  return MACH_PORT_NULL;
}

/* Return a new set with one processor, which is not the first one.  */
static mach_port_t one_processor_set(void)
{
  processor_array_t processors;
  mach_msg_type_number_t count;
  mach_port_t set, name;
  int err;

  err = host_processors(host_priv(), &processors, &count);
  ASSERT_RET(err, "host_processors");
  ASSERT(count > 1, "one processor");
  err = processor_set_create(host_priv(), &set, &name);
  ASSERT_RET(err, "processor_set_create");
  err = processor_assign(processors[count - 1], set, TRUE);
  ASSERT_RET(err, "processor_assign");
  return set;
}

static void send(mach_port_t port, int round)
{
  mach_msg_header_t msg = {
    .msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MAKE_SEND, 0),
    .msgh_size = sizeof(msg),
    .msgh_remote_port = port,
    .msgh_local_port = MACH_PORT_NULL,
    .msgh_id = round,
  };
  int err;

  err = mach_msg(&msg, MACH_SEND_MSG, sizeof(msg), 0, MACH_PORT_NULL,
                 MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
  ASSERT_RET(err, "mach_msg send");
}

static void wait_loops(int loops)
{
  while (loops-- > 0)
    asm volatile("" : "+m" (loops));
}

/* Wait for the answer of the first thread.  Return whether it came late.  */
static int answer(int round)
{
  for (int spin = 0; answered != round && spin < SPINS; spin++)
    asm volatile("pause");
  if (answered == round)
    return 0;

  for (int i = 0; answered != round && i < SLEEPS; i++)
    msleep(10);
  if (answered != round)
    {
      printf("round %d was not answered\n", round);
      FAILURE("lost wakeup");
    }
  return 1;
}

static mach_port_t new_port(void)
{
  mach_port_t port;
  int err;

  err = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &port);
  ASSERT_RET(err, "mach_port_allocate");
  return port;
}

static void check(const char *what, int late)
{
  printf("%d %s beside another thread, %d answered late\n",
         ROUNDS_BESIDE, what, late);
  ASSERT(late < ROUNDS_BESIDE / 20, "a thread waits beside an idle processor");
}

int main(int argc, char *argv[], int envc, char *envp[])
{
  static mach_port_t one_set;
  int round = 0;
  int late = 0;
  int err;

  other_set = find_other_set();
  if (other_set == MACH_PORT_NULL)
    {
      printf("only one processor, nothing to wake\n");
      return 0;
    }

  wakeup_port = new_port();
  test_thread_start(mach_task_self(), sleeper, NULL);

  while (round++ < ROUNDS)
    {
      wait_loops((round * 97) % SPREAD);
      send(wakeup_port, round);
      late += answer(round);
    }
  printf("%d wakeups, %d answered late\n", ROUNDS, late);

  one_set = one_processor_set();
  err = thread_assign(sleeper_thread, one_set);
  ASSERT_RET(err, "thread_assign");
  busy_port = new_port();
  test_thread_start(mach_task_self(), busy, &one_set);

  late = 0;
  for (int i = 0; i < ROUNDS_BESIDE; i++, round++)
    {
      send(busy_port, round);
      wait_loops((round * 97) % SPREAD);
      send(wakeup_port, round);
      late += answer(round);
      while (busy_done != round)
        asm volatile("pause");
    }
  check("wakeups", late);

  yield_port = new_port();
  test_thread_start(mach_task_self(), yielder, &one_set);

  late = 0;
  for (int i = 0; i < ROUNDS_BESIDE; i++, round++)
    {
      send(yield_port, round);
      send(busy_port, round);
      wait_loops((round * 97) % SPREAD);
      if (yielder_thread != MACH_PORT_NULL)
        {
          err = thread_depress_abort(yielder_thread);
          ASSERT_RET(err, "thread_depress_abort");
        }
      late += answer(round);
    }
  check("changes of priority", late);
  return 0;
}
