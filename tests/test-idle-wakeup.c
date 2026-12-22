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
 */

#include <testlib.h>
#include <syscalls.h>
#include <mach.user.h>
#include <mach_port.user.h>
#include <mach_host.user.h>

#define ROUNDS		50000
#define SPREAD		20000	/* of the delay before a wakeup, in loops */
#define SPINS		100000	/* before going to sleep for an answer */
#define SLEEPS		200	/* of 10 ms, before giving a wakeup up */

static mach_port_t other_set;	/* the set with the other processors */
static mach_port_t wakeup_port;
static volatile int answered;

static void sleeper(void *arg)
{
  mach_msg_header_t msg;
  int err;

  err = thread_assign(mach_thread_self(), other_set);
  ASSERT_RET(err, "thread_assign");

  while (1)
    {
      err = mach_msg(&msg, MACH_RCV_MSG, 0, sizeof(msg), wakeup_port,
                     MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
      ASSERT_RET(err, "mach_msg receive");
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

static void wake(int round)
{
  mach_msg_header_t msg = {
    .msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MAKE_SEND, 0),
    .msgh_size = sizeof(msg),
    .msgh_remote_port = wakeup_port,
    .msgh_local_port = MACH_PORT_NULL,
    .msgh_id = round,
  };
  int err;

  err = mach_msg(&msg, MACH_SEND_MSG, sizeof(msg), 0, MACH_PORT_NULL,
                 MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
  ASSERT_RET(err, "mach_msg send");
}

int main(int argc, char *argv[], int envc, char *envp[])
{
  int late = 0;
  int err;

  other_set = find_other_set();
  if (other_set == MACH_PORT_NULL)
    {
      printf("only one processor, nothing to wake\n");
      return 0;
    }

  err = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
                           &wakeup_port);
  ASSERT_RET(err, "mach_port_allocate");
  test_thread_start(mach_task_self(), sleeper, NULL);

  for (int round = 1; round <= ROUNDS; round++)
    {
      for (volatile int delay = (round * 97) % SPREAD; delay > 0; delay--)
        ;

      wake(round);

      for (int spin = 0; answered != round && spin < SPINS; spin++)
        asm volatile("pause");
      if (answered == round)
        continue;

      late++;
      for (int i = 0; answered != round && i < SLEEPS; i++)
        msleep(10);
      if (answered != round)
        {
          printf("wakeup %d of %d was not answered\n", round, ROUNDS);
          FAILURE("lost wakeup");
        }
    }

  printf("%d wakeups, %d answered late\n", ROUNDS, late);
  return 0;
}
