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
 * Two threads on two processors take turns.  Each round wakes up both
 * processors once, after a pause in which the other one has nothing to do and
 * is about to halt, halts or has halted.  How long is a round, and does a
 * wake-up get lost?  Then the thread waits for the next interrupt, for
 * milliseconds.
 */

#include <syscalls.h>
#include <testlib.h>

#include <mach/message.h>
#include <mach/mach_types.h>

#include <mach.user.h>
#include <mach_host.user.h>
#include <mach_port.user.h>

#define MASTER_TRIES 20

static mach_port_t ping, pong;
static volatile uint32_t pause_us, partner_pause_us;
static uint64_t cycles_per_us;

/* When the last message was sent, and how long the partner's one was on its
   way.  Only one of the two threads has a message to send at a time.  */
static volatile uint64_t sent;
static volatile int64_t partner_waited;

static uint64_t uptime(void)
{
  time_value64_t t;
  int err = host_get_uptime64(mach_host_self(), &t);

  ASSERT_RET(err, "host_get_uptime64");
  return (uint64_t)t.seconds * 1000000000ULL + (uint64_t)t.nanoseconds;
}

/* Returns how many cycles the message received was on its way.  */
static int64_t turn(mach_port_t to, mach_port_t from)
{
  mach_msg_header_t msg = {
    .msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MAKE_SEND, 0),
    .msgh_size = sizeof msg,
    .msgh_remote_port = to,
  };
  int err;

  sent = __builtin_ia32_rdtsc();
  err = mach_msg(&msg, MACH_SEND_MSG | MACH_RCV_MSG, sizeof msg, sizeof msg,
                 from, 0, MACH_PORT_NULL);
  ASSERT_RET(err, "mach_msg");
  return __builtin_ia32_rdtsc() - sent;
}

/* Not with uptime(): each call of the kernel leaves a reply port behind.  */
static void spin(uint32_t us)
{
  uint64_t start = __builtin_ia32_rdtsc();

  while (__builtin_ia32_rdtsc() - start < us * cycles_per_us)
    __builtin_ia32_pause();
}

static void partner(void *arg)
{
  mach_msg_header_t msg;
  int err = mach_msg(&msg, MACH_RCV_MSG, 0, sizeof msg, ping, 0, MACH_PORT_NULL);

  ASSERT_RET(err, "first mach_msg");
  while (1) {
    spin(partner_pause_us);
    partner_waited = turn(pong, ping);
  }
}

static uint32_t pause_below(uint32_t limit_us)
{
  static uint32_t random = 12345;

  random = random * 1103515245 + 12345;
  return (random >> 8) % limit_us;
}

/* With pauses of PAUSE microseconds, or of any length below that.  Returns in
   how many rounds one of the two messages was on its way for over 2 ms.  */
static unsigned int take_turns(const char *where, uint32_t pause, int random,
                               unsigned int rounds)
{
  uint64_t all = 0;
  int64_t longest = 0;
  unsigned int late = 0;

  for (unsigned int i = 0; i < rounds; i++) {
    int64_t late_after = 2000 * cycles_per_us;
    uint64_t start;
    int64_t taken, waited;

    pause_us = random ? pause_below(pause) : pause;
    partner_pause_us = random ? pause_below(pause) : pause;
    start = __builtin_ia32_rdtsc();
    spin(pause_us);
    waited = turn(ping, pong);
    taken = __builtin_ia32_rdtsc() - start
            - (pause_us + partner_pause_us) * cycles_per_us;
    /* The counters of two processors may differ a little.  */
    if (taken < 0)
      taken = 0;
    all += taken;
    if (taken > longest)
      longest = taken;
    late += waited > late_after || partner_waited > late_after;
  }
  printf("two-cpus: %s, pauses %s %4u us: %6u ns a round beside them,"
         " the longest %u us, %u of %u with a wake-up after 2 ms\n",
         where, random ? "below" : "of", pause,
         (unsigned int)(all * 1000 / rounds / cycles_per_us),
         (unsigned int)(longest / cycles_per_us), late, rounds);
  return late;
}

static void send_empty(mach_port_t to)
{
  mach_msg_header_t msg = {
    .msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MAKE_SEND, 0),
    .msgh_size = sizeof msg,
    .msgh_remote_port = to,
  };
  int err = mach_msg(&msg, MACH_SEND_MSG, sizeof msg, 0, MACH_PORT_NULL, 0,
                     MACH_PORT_NULL);

  ASSERT_RET(err, "mach_msg, send");
}

static void receive_empty(mach_port_t from)
{
  mach_msg_header_t msg;
  int err = mach_msg(&msg, MACH_RCV_MSG, 0, sizeof msg, from, 0,
                     MACH_PORT_NULL);

  ASSERT_RET(err, "mach_msg, receive");
}

static volatile int waker_runs;

/* Wakes up the main thread as soon as that one waits.  Send and receive are
   two calls: with one, the kernel would switch from one thread to the other on
   the same processor.  */
static void waker(void *main_thread)
{
  while (1) {
    thread_basic_info_data_t info;
    mach_msg_type_number_t count;

    receive_empty(ping);
    waker_runs = 1;
    do {
      count = THREAD_BASIC_INFO_COUNT;
      ASSERT_RET(thread_info(*(thread_t *)main_thread, THREAD_BASIC_INFO,
                             (thread_info_t)&info, &count), "thread_info");
    } while (info.run_state != TH_STATE_WAITING);
    send_empty(pong);
  }
}

static int processor_of(thread_t thread)
{
  thread_sched_info_data_t info;
  mach_msg_type_number_t count = THREAD_SCHED_INFO_COUNT;

  ASSERT_RET(thread_info(thread, THREAD_SCHED_INFO, (thread_info_t)&info,
                         &count), "thread_info");
  return info.last_processor;
}

static unsigned int processors_in(mach_port_t set)
{
  processor_set_basic_info_data_t info;
  mach_msg_type_number_t count = PROCESSOR_SET_BASIC_INFO_COUNT;
  mach_port_t host = MACH_PORT_NULL;

  ASSERT_RET(processor_set_info(set, PROCESSOR_SET_BASIC_INFO, &host,
                                (processor_set_info_t)&info, &count),
             "processor_set_info");
  return info.processor_count;
}

/*
 * The master processor is the last one which gets a thread, to have time for
 * the interrupts.  But when a thread has just begun to wait on it, it is awake
 * and looks for work, and any other idle processor has to be woken up.  So the
 * thread should go on there.
 */
static void stay_on_master(mach_port_t master_set, mach_port_t other_set)
{
  processor_array_t processors;
  mach_msg_type_number_t count;
  mach_port_t others[2];
  unsigned int nothers = 0, moved = 0, stayed = 0;
  int master = -1;
  static thread_t self;
  thread_t thread;

  ASSERT_RET(host_processors(host_priv(), &processors, &count),
             "host_processors");
  for (mach_msg_type_number_t i = 0; i < count; i++) {
    processor_basic_info_data_t info;
    mach_msg_type_number_t size = PROCESSOR_BASIC_INFO_COUNT;
    mach_port_t host = MACH_PORT_NULL;

    ASSERT_RET(processor_info(processors[i], PROCESSOR_BASIC_INFO, &host,
                              (processor_info_t)&info, &size),
               "processor_info");
    if (info.is_master)
      master = info.slot_num;
    else if (nothers < 2)
      others[nothers++] = processors[i];
  }
  if (nothers < 2) {
    printf("two-cpus: fewer than three processors, nothing to choose from\n");
    return;
  }
  ASSERT(master >= 0, "no master processor");

  self = mach_thread_self();
  thread = test_thread_start(mach_task_self(), waker, &self);
  for (int try = 0; try < MASTER_TRIES; try++) {
    /* While the master is alone in the set, this thread is on it.  Then two
       more join it.  This thread must not wait for them: it would go on on one
       of them.  After a moment they have nothing to do and halt.  */
    for (int i = 0; i < 2; i++)
      ASSERT_RET(processor_assign(others[i], other_set, TRUE),
                 "processor_assign");
    ASSERT(processor_of(self) == master, "not on the only processor");
    for (int i = 0; i < 2; i++)
      ASSERT_RET(processor_assign(others[i], master_set, FALSE),
                 "processor_assign");
    while (processors_in(master_set) < 3)
      __builtin_ia32_pause();
    spin(5000);

    /* The other thread gets one of the two, the second one has nothing to do.
       This one starts to wait when the other one is there.  */
    waker_runs = 0;
    send_empty(ping);
    while (!waker_runs)
      __builtin_ia32_pause();
    if (processor_of(self) != master)
      moved++;
    receive_empty(pong);
    stayed += processor_of(self) == master;
  }
  for (int i = 0; i < 2; i++)
    ASSERT_RET(processor_assign(others[i], other_set, TRUE),
               "processor_assign");
  ASSERT_RET(thread_terminate(thread), "thread_terminate");

  printf("two-cpus: %u times on the master, woken up there again %u times\n",
         MASTER_TRIES - moved, stayed);
  ASSERT(stayed >= MASTER_TRIES / 4,
         "another processor was woken up beside one that is awake");
}

int main(int argc, char *argv[], int envc, char *envp[])
{
  static const struct {
    uint32_t pause;
    unsigned int rounds;
  } rows[] = {
    { 0, 20000 }, { 5, 20000 }, { 20, 10000 }, { 50, 5000 }, { 100, 5000 },
    { 1000, 1000 }, { 5000, 200 },
  };
  processor_set_name_array_t sets = 0;
  mach_msg_type_number_t nsets = 0;
  mach_port_t control;
  thread_t thread;
  int err;

  {
    uint64_t start = uptime(), cycles = __builtin_ia32_rdtsc();

    msleep(100);
    cycles = __builtin_ia32_rdtsc() - cycles;
    cycles_per_us = cycles * 1000 / (uptime() - start);
    printf("two-cpus: %u cycles a microsecond\n", (unsigned int)cycles_per_us);
  }

  ping = mach_reply_port();
  pong = mach_reply_port();
  thread = test_thread_start(mach_task_self(), partner, 0);

  for (int apart = 0; apart < 2; apart++) {
    if (apart) {
      err = host_processor_sets(mach_host_self(), &sets, &nsets);
      ASSERT_RET(err, "host_processor_sets");
      if (nsets < 2)
        break;
      err = host_processor_set_priv(host_priv(), sets[nsets - 1], &control);
      ASSERT_RET(err, "host_processor_set_priv");
      err = thread_assign(thread, control);
      ASSERT_RET(err, "thread_assign");

      /* An idle processor halts before a pause of two milliseconds ends.  If
         the wake-ups after it get lost, nearly all of them are late, and the
         rounds below would take minutes.  A busy machine below makes some late
         too, but not half of them each time.  */
      for (int try = 0; take_turns("two processors", 2000, 0, 200) > 100; try++)
        ASSERT(try < 2, "wake-ups got lost");
    }
    for (unsigned int i = 0; i < sizeof rows / sizeof rows[0]; i++)
      take_turns(apart ? "two processors" : "one processor ", rows[i].pause, 0,
                 rows[i].rounds);
  }
  if (nsets > 1) {
    mach_port_t master_control;

    take_turns("two processors", 200, 1, 20000);

    /* The partner waits for ever.  */
    ASSERT_RET(thread_terminate(thread), "thread_terminate");
    err = host_processor_set_priv(host_priv(), sets[0], &master_control);
    ASSERT_RET(err, "host_processor_set_priv");
    stay_on_master(master_control, control);
  }
  return 0;
}
