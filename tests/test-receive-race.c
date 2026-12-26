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
 * Messages which arrive just when the time of their receivers runs out.
 *
 * The receivers run on another processor than the main thread, which sends a
 * message to each of them around a clock tick.  The tick ends the waits of
 * many, and at times it comes when a message has been handed to a receiver
 * which has not been woken up for it yet.  This one takes the message and
 * waits again, and the late wake-up must not end that wait.
 */

#include <syscalls.h>
#include <testlib.h>

#include <mach/message.h>
#include <mach/mach_types.h>

#include <mach.user.h>
#include <mach_host.user.h>
#include <mach_port.user.h>

#define RECEIVERS	128
#define ROUNDS		600
#define TICK		10000000	/* nanoseconds */
/* In milliseconds, and as long as a tick: waits which do not have to end with
   one would leave a slow processor no time for anything else.  */
#define LIMIT		10

static struct receiver {
  mach_port_t port;
  volatile unsigned int received;
  volatile unsigned int timed_out;
} receivers[RECEIVERS];

static uint64_t cycles(void)
{
  return __builtin_ia32_rdtsc();
}

static uint64_t uptime(void)
{
  time_value64_t t;
  int err = host_get_uptime64(mach_host_self(), &t);

  ASSERT_RET(err, "host_get_uptime64");
  return (uint64_t)t.seconds * 1000000000 + (uint64_t)t.nanoseconds;
}

static void receive_for_ever(void *arg)
{
  struct receiver *r = arg;
  mach_msg_header_t msg;

  while (1) {
    int err = mach_msg(&msg, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof msg,
                       r->port, LIMIT, MACH_PORT_NULL);

    if (err == MACH_RCV_TIMED_OUT) {
      r->timed_out++;
      continue;
    }
    ASSERT_RET(err, "receiving");
    r->received++;
  }
}

static void send(struct receiver *r)
{
  mach_msg_header_t msg = {
    .msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MAKE_SEND, 0),
    .msgh_size = sizeof msg,
    .msgh_remote_port = r->port,
  };
  int err = mach_msg(&msg, MACH_SEND_MSG, sizeof msg, 0, MACH_PORT_NULL,
                     MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);

  ASSERT_RET(err, "sending");
}

int main(int argc, char *argv[], int envc, char *envp[])
{
  processor_set_name_array_t sets = 0;
  mach_msg_type_number_t nsets = 0;
  unsigned int random = 12345, received = 0, timed_out = 0;
  uint64_t start, begin, tick, length = 0;
  int err;

  err = host_processor_sets(mach_host_self(), &sets, &nsets);
  ASSERT_RET(err, "host_processor_sets");
  for (unsigned int i = 0; i < RECEIVERS; i++) {
    thread_t thread;
    mach_port_t set;

    receivers[i].port = mach_reply_port();
    thread = test_thread_start(mach_task_self(), receive_for_ever,
                               &receivers[i]);
    if (nsets < 2)
      continue;
    /* The clock's processor is in the first one, with the main thread.  */
    err = host_processor_set_priv(host_priv(), sets[nsets - 1], &set);
    ASSERT_RET(err, "host_processor_set_priv");
    err = thread_assign(thread, set);
    ASSERT_RET(err, "thread_assign");
  }

  /* Not by the clock below: each reading leaves a reply port behind.  */
  start = uptime();
  begin = cycles();
  msleep(100);
  tick = (cycles() - begin) * TICK / (uptime() - start);

  for (unsigned int round = 0; round < ROUNDS; round++) {
    /* This ends with a tick.  Have the next one in the middle.  */
    msleep(1);
    begin = cycles() + tick - length / 2;
    while ((int64_t)(cycles() - begin) < 0)
      __builtin_ia32_pause();
    random = random * 1103515245 + 12345;
    for (unsigned int i = 0; i < RECEIVERS; i++)
      send(&receivers[(i + (random >> 16)) % RECEIVERS]);
    length = cycles() - begin;
    if (length > tick)
      length = tick;
  }

  /* The last ones may take a while on a slow machine.  */
  for (unsigned int n = 0; n < 100 && received < ROUNDS * RECEIVERS; n++) {
    msleep(100);
    received = timed_out = 0;
    for (unsigned int i = 0; i < RECEIVERS; i++) {
      received += receivers[i].received;
      timed_out += receivers[i].timed_out;
    }
  }
  printf("receive-race: %u of %u messages received, %u waits timed out\n",
         received, ROUNDS * RECEIVERS, timed_out);
  ASSERT(received == ROUNDS * RECEIVERS, "messages got lost");
  ASSERT(timed_out > 0, "no wait timed out");
  return 0;
}
