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
 * The time since boot, read on each processor.  It must not go back there
 * while the first processor sleeps and wakes up again and again, and two
 * threads on two processors which take turns must see each other's times in
 * their order.
 *
 * With KVM the time comes from each processor's time stamp counter.  Whether
 * two counters show the same is up to the host.
 */

#include <syscalls.h>
#include <testlib.h>

#include <mach/message.h>
#include <mach/mach_types.h>

#include <mach.user.h>
#include <mach_host.user.h>
#include <mach_port.user.h>

/* Every reading is an RPC, and leaves a reply port behind.  */
#define READS	100000
#define TURNS	50000

static mach_port_t ping, pong;
static volatile int alone_done;
static volatile uint64_t last;	/* the time which the other one has read */

struct order
{
  const char *name;
  volatile unsigned int back;
  volatile uint32_t worst;	/* in nanoseconds */
};

static struct order alone = { "on its own processor" };
static struct order here = { "of the first processor" };
static struct order there = { "of the other processor" };

static uint64_t uptime(void)
{
  time_value64_t t;
  int err = host_get_uptime64(mach_host_self(), &t);

  ASSERT_RET(err, "host_get_uptime64");
  return (uint64_t)t.seconds * 1000000000ULL + (uint64_t)t.nanoseconds;
}

/* The time now, which must not be before EARLIER.  */
static uint64_t read_after(uint64_t earlier, struct order *order)
{
  uint64_t now = uptime();

  if (now < earlier) {
    order->back++;
    if (earlier - now > order->worst)
      order->worst = earlier - now;
  }
  return now;
}

static void show(struct order *order, unsigned int reads)
{
  printf("clock-processors: the time %s went back in %u of %u readings,"
         " by up to %u ns\n", order->name, order->back, reads, order->worst);
}

static void turn(mach_port_t to, mach_port_t from)
{
  mach_msg_header_t msg = {
    .msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MAKE_SEND, 0),
    .msgh_size = sizeof msg,
    .msgh_remote_port = to,
  };
  int err = mach_msg(&msg, MACH_SEND_MSG | MACH_RCV_MSG, sizeof msg, sizeof msg,
                     from, 0, MACH_PORT_NULL);

  ASSERT_RET(err, "mach_msg");
}

static void partner(void *arg)
{
  mach_msg_header_t msg;
  uint64_t now = 0;
  int err;

  err = mach_msg(&msg, MACH_RCV_MSG, 0, sizeof msg, ping, 0, MACH_PORT_NULL);
  ASSERT_RET(err, "first mach_msg");
  for (unsigned int i = 0; i < READS; i++) {
    now = read_after(now, &alone);
    /* Some microseconds, for the first one to wake up more often.  */
    for (volatile int j = 0; j < 5000; j++)
      ;
  }
  alone_done = 1;

  while (1) {
    turn(pong, ping);
    last = read_after(last, &there);
  }
}

int main(int argc, char *argv[], int envc, char *envp[])
{
  processor_set_name_array_t sets = 0;
  mach_msg_type_number_t nsets = 0;
  mach_port_t control;
  thread_t thread;
  int err;

  ping = mach_reply_port();
  pong = mach_reply_port();
  thread = test_thread_start(mach_task_self(), partner, 0);

  err = host_processor_sets(mach_host_self(), &sets, &nsets);
  ASSERT_RET(err, "host_processor_sets");
  if (nsets > 1) {
    err = host_processor_set_priv(host_priv(), sets[nsets - 1], &control);
    ASSERT_RET(err, "host_processor_set_priv");
    err = thread_assign(thread, control);
    ASSERT_RET(err, "thread_assign");
  }

  /* This processor sleeps meanwhile, and wakes up for each tick.  */
  {
    mach_msg_header_t msg = {
      .msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MAKE_SEND, 0),
      .msgh_size = sizeof msg,
      .msgh_remote_port = ping,
    };

    err = mach_msg(&msg, MACH_SEND_MSG, sizeof msg, 0, MACH_PORT_NULL, 0,
                   MACH_PORT_NULL);
    ASSERT_RET(err, "first mach_msg");
  }
  while (!alone_done)
    msleep(10);
  show(&alone, READS);

  err = mach_msg((mach_msg_header_t [1]){}, MACH_RCV_MSG, 0,
                 sizeof(mach_msg_header_t), pong, 0, MACH_PORT_NULL);
  ASSERT_RET(err, "second mach_msg");
  for (unsigned int i = 0; i < TURNS; i++) {
    last = read_after(last, &here);
    turn(ping, pong);
  }
  show(&here, TURNS);
  show(&there, TURNS);

  ASSERT(alone.back == 0, "the time went back");
  ASSERT(here.back == 0 && there.back == 0, "two processors differ");
  return 0;
}
