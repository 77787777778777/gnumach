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
 * A wait of a few milliseconds ends at its time and not at the tick after it.
 *
 * One thread at a time waits, and many threads which begin together, in every
 * processor set: the first processor sets its timer itself, the others have to
 * ask it.  No wait may end before its time.  A quarter of the waits of a row
 * has to end within half a tick after it; if waits end only at ticks, that is
 * too much for many rows.  The other waits, and a few whole rows, may be later:
 * the machine under the kernel can be busy.
 */

#include <syscalls.h>
#include <testlib.h>

#include <mach/host_info.h>
#include <mach/message.h>
#include <mach/mach_types.h>

#include <mach.user.h>
#include <mach_host.user.h>
#include <mach_port.user.h>
#include <gnumach.user.h>

#ifndef GSYNC_TIMED
# define GSYNC_TIMED		0x04
#endif
#ifndef GSYNC_BROADCAST
# define GSYNC_BROADCAST	0x08
#endif

#define THREADS		16
#define WAITS		20	/* of each thread, for a row */
#define LIMIT_US	5000	/* half a tick */

enum way { RECEIVE, SEND, GSYNC };
static const char *const names[] = {
  "mach_msg receive", "mach_msg send", "gsync_wait"
};

static mach_port_t empty, full;
static uint32_t word;

/* What the threads do in this row.  */
static enum way way;
static uint32_t length;		/* of each wait, in milliseconds */
static unsigned int threads;	/* which take part */

static volatile unsigned int row;
static volatile unsigned int finished;
static int32_t late[THREADS * WAITS];	/* in microseconds */
static unsigned int early, late_rows;
static uint64_t cycles_per_us;

/* In microseconds.  */
static uint64_t uptime(void)
{
  time_value64_t t;
  int err = host_get_uptime64(mach_host_self(), &t);

  ASSERT_RET(err, "host_get_uptime64");
  return (uint64_t)t.seconds * 1000000 + (uint64_t)t.nanoseconds / 1000;
}

/* Not with uptime(): each call of the kernel leaves a reply port behind.  */
static void spin(uint32_t us)
{
  uint64_t start = __builtin_ia32_rdtsc();

  while (__builtin_ia32_rdtsc() - start < us * cycles_per_us)
    __builtin_ia32_pause();
}

static void find_cycles_per_us(void)
{
  uint64_t start = uptime(), cycles = __builtin_ia32_rdtsc();

  msleep(100);
  cycles_per_us = (__builtin_ia32_rdtsc() - cycles) / (uptime() - start);
}

static void send_to_full(mach_msg_option_t option, uint32_t timeout, int result)
{
  mach_msg_header_t msg = {
    .msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MAKE_SEND, 0),
    .msgh_size = sizeof msg,
    .msgh_remote_port = full,
  };
  int err = mach_msg(&msg, MACH_SEND_MSG | option, sizeof msg, 0,
                     MACH_PORT_NULL, timeout, MACH_PORT_NULL);

  ASSERT(err == result, "mach_msg send");
}

static void wait_once(void)
{
  mach_msg_header_t msg;
  int err;

  switch (way) {
  case RECEIVE:
    err = mach_msg(&msg, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof msg,
                   empty, length, MACH_PORT_NULL);
    ASSERT(err == MACH_RCV_TIMED_OUT, "mach_msg receive");
    break;
  case SEND:
    send_to_full(MACH_SEND_TIMEOUT, length, MACH_SEND_TIMED_OUT);
    break;
  case GSYNC:
    err = gsync_wait(mach_task_self(), (vm_offset_t)&word, 0, 0, length,
                     GSYNC_TIMED);
    ASSERT(err == KERN_TIMEDOUT, "gsync_wait");
    break;
  }
}

static void waiter(void *arg)
{
  unsigned int self = (long)arg, seen = 0, random = 12345;

  while (1) {
    while (row == seen)
      gsync_wait(mach_task_self(), (vm_offset_t)&row, seen, 0, 0, 0);
    seen = row;

    for (unsigned int i = 0; self < threads && i < WAITS; i++) {
      uint64_t start;

      /* A thread by itself begins its waits at any time between two ticks,
         and not only just after one.  */
      if (threads == 1) {
        random = random * 1103515245 + 12345;
        spin((random >> 16) % 10000);
      }
      start = uptime();
      wait_once();
      late[self * WAITS + i] = (int32_t)(uptime() - start) - length * 1000;
    }
    __atomic_add_fetch(&finished, 1, __ATOMIC_SEQ_CST);
  }
}

static void measure(unsigned int set, unsigned int n, enum way w, uint32_t ms)
{
  unsigned int count = n * WAITS;

  threads = n;
  way = w;
  length = ms;
  finished = 0;
  __atomic_add_fetch(&row, 1, __ATOMIC_SEQ_CST);
  gsync_wake(mach_task_self(), (vm_offset_t)&row, 0, GSYNC_BROADCAST);
  /* The others, too: none of them may look at this row later.  */
  while (finished < THREADS)
    msleep(20);

  for (unsigned int i = 1; i < count; i++)
    for (unsigned int j = i; j > 0 && late[j - 1] > late[j]; j--) {
      int32_t other = late[j];

      late[j] = late[j - 1];
      late[j - 1] = other;
    }
  for (unsigned int i = 0; i < count && late[i] < 0; i++)
    early++;
  if (late[count / 4] > LIMIT_US)
    late_rows++;
  printf("timeout-fine: set %u, %2u threads, %-16s %2u ms: first %d, "
         "quarter %d, middle %d, 9 in 10 %d, last %d us late\n", set, n,
         names[w], ms, late[0], late[count / 4], late[count / 2],
         late[count * 9 / 10], late[count - 1]);
}

/* A kernel for one 32-bit processor may be without a local APIC, and then has
   nothing finer than its tick.  */
static boolean_t may_lack_fine_timer(void)
{
#ifdef __x86_64__
  return FALSE;
#else
  host_basic_info_data_t info;
  mach_msg_type_number_t count = HOST_BASIC_INFO_COUNT;
  int err = host_info(mach_host_self(), HOST_BASIC_INFO, (host_info_t)&info,
                      &count);

  ASSERT_RET(err, "host_info");
  return info.max_cpus == 1;
#endif
}

int main(int argc, char *argv[], int envc, char *envp[])
{
  static const uint32_t alone[] = { 1, 2, 3, 12 }, together[] = { 1, 2, 12 };
  processor_set_name_array_t sets = 0;
  mach_msg_type_number_t nsets = 0;
  host_sched_info_data_t info;
  mach_msg_type_number_t count = HOST_SCHED_INFO_COUNT;
  thread_t thread[THREADS];
  int err;

  err = host_info(mach_host_self(), HOST_SCHED_INFO, (host_info_t)&info,
                  &count);
  ASSERT_RET(err, "host_info");
  if (info.min_timeout != 1 && may_lack_fine_timer()) {
    printf("timeout-fine: this kernel has only its tick, nothing to test\n");
    return 0;
  }

  find_cycles_per_us();
  empty = mach_reply_port();
  full = mach_reply_port();
  err = mach_port_set_qlimit(mach_task_self(), full, 1);
  ASSERT_RET(err, "mach_port_set_qlimit");
  send_to_full(0, 0, MACH_MSG_SUCCESS);

  for (long i = 0; i < THREADS; i++)
    thread[i] = test_thread_start(mach_task_self(), waiter, (void *)i);

  err = host_processor_sets(mach_host_self(), &sets, &nsets);
  ASSERT_RET(err, "host_processor_sets");
  for (unsigned int set = 0; set < nsets; set++) {
    mach_port_t control;

    err = host_processor_set_priv(host_priv(), sets[set], &control);
    ASSERT_RET(err, "host_processor_set_priv");
    /* A kernel for one processor can't assign threads.  */
    for (int i = 0; nsets > 1 && i < THREADS; i++) {
      err = thread_assign(thread[i], control);
      ASSERT_RET(err, "thread_assign");
    }
    for (enum way w = RECEIVE; w <= GSYNC; w++) {
      for (unsigned int i = 0; i < sizeof alone / sizeof alone[0]; i++)
        measure(set, 1, w, alone[i]);
      for (unsigned int i = 0; i < sizeof together / sizeof together[0]; i++)
        measure(set, THREADS, w, together[i]);
    }
  }

  printf("timeout-fine: %u waits ended early, %u of %u rows are late\n", early,
         late_rows, row);
  ASSERT(early == 0, "a wait ended before its time");
  ASSERT(late_rows <= row / 8, "the waits end too late");
  ASSERT(info.min_timeout == 1, "the kernel tells another shortest timeout");
  return 0;
}
