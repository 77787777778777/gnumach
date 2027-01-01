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
 * Waits of a few milliseconds which others end.
 *
 * Threads in every processor set wait for one to three milliseconds, again and
 * again.  At any moment of that another thread wakes one of them, aborts its
 * wait or terminates it.  A timer which is left over from a wait ends a later
 * one before its time or runs for a thread which is gone, and one which gets
 * lost leaves its thread waiting for ever.
 */

#include <syscalls.h>
#include <testlib.h>

#include <mach/message.h>
#include <mach/mach_types.h>

#include <mach.user.h>
#include <mach_host.user.h>
#include <mach_port.user.h>
#include <gnumach.user.h>

#ifndef GSYNC_TIMED
# define GSYNC_TIMED	0x04
#endif

#define WAITERS		12
#define ROUNDS		20000
#define SECONDS		20	/* no more rounds after this time */
#define CHECK_ROUNDS	1000	/* in which every thread must end a wait */

enum way { RECEIVE, SEND, GSYNC, WAYS };

static struct waiter {
  thread_t thread;
  mach_port_t set;		/* none if there is only one */
  mach_port_t port;		/* empty for RECEIVE, full for SEND */
  uint32_t word;
  volatile unsigned int waits;
  volatile unsigned int timed_out;
  unsigned int checked;		/* waits, at the last check */
} waiters[WAITERS];

static volatile unsigned int early;
static uint64_t cycles_per_us;

static enum way way_of(struct waiter *w)
{
  return (w - waiters) % WAYS;
}

/* In microseconds.  An abort may end the call, too.  */
static uint64_t uptime(void)
{
  time_value64_t t;

  while (host_get_uptime64(mach_host_self(), &t) != KERN_SUCCESS)
    ;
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

static int send(struct waiter *w, uint32_t msec)
{
  mach_msg_header_t msg = {
    .msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MAKE_SEND, 0),
    .msgh_size = sizeof msg,
    .msgh_remote_port = w->port,
  };

  return mach_msg(&msg, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof msg, 0,
                  MACH_PORT_NULL, msec, MACH_PORT_NULL);
}

static int receive(struct waiter *w, uint32_t msec)
{
  mach_msg_header_t msg;

  return mach_msg(&msg, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof msg,
                  w->port, msec, MACH_PORT_NULL);
}

/* Whether the time ended the wait.  */
static boolean_t timed_wait(struct waiter *w, uint32_t msec)
{
  switch (way_of(w)) {
  case RECEIVE:
    return receive(w, msec) == MACH_RCV_TIMED_OUT;
  case SEND:
    return send(w, msec) == MACH_SEND_TIMED_OUT;
  default:
    return gsync_wait(mach_task_self(), (vm_offset_t)&w->word, 0, 0, msec,
                      GSYNC_TIMED) == KERN_TIMEDOUT;
  }
}

static void wake(struct waiter *w)
{
  switch (way_of(w)) {
  case RECEIVE:
    send(w, 0);
    break;
  case SEND:
    receive(w, 0);
    break;
  default:
    gsync_wake(mach_task_self(), (vm_offset_t)&w->word, 0, 0);
  }
}

static void wait_for_ever(void *arg)
{
  struct waiter *w = arg;

  while (1) {
    uint32_t msec = 1 + w->waits % 3;
    uint64_t start = uptime();

    if (timed_wait(w, msec)) {
      if (uptime() - start < msec * 1000)
        __atomic_add_fetch(&early, 1, __ATOMIC_SEQ_CST);
      w->timed_out++;
    }
    w->waits++;
  }
}

static void start(struct waiter *w)
{
  int err;

  w->thread = test_thread_start(mach_task_self(), wait_for_ever, w);
  if (w->set == MACH_PORT_NULL)
    return;
  err = thread_assign(w->thread, w->set);
  ASSERT_RET(err, "thread_assign");
}

static void terminate(struct waiter *w)
{
  int err = thread_terminate(w->thread);

  ASSERT_RET(err, "thread_terminate");
  err = mach_port_deallocate(mach_task_self(), w->thread);
  ASSERT_RET(err, "mach_port_deallocate");
}

/* Leave the receiver on the processor which runs its timeout.  On another
   processor end the thread just as its receive should time out.  To hold
   the race open, stop in thread_timeout for "retire" before clear_wait_for.
   The thread may be taken off its task's list while stopped there, but it
   must not be freed until thread_timeout returns.  */
static volatile unsigned int ready;

static void last_receive(void *arg)
{
  struct waiter *w = arg;
  kernel_debug_name_t name = "retire";
  int err = thread_set_name(mach_thread_self(), name);

  ASSERT_RET(err, "thread_set_name");
  ready = 1;
  while (1)
    ASSERT(receive(w, 1) == MACH_RCV_TIMED_OUT, "last receive");
}

static void end_receiver(processor_set_name_array_t sets, unsigned int nsets)
{
  mach_port_t own, other;
  int err = task_get_assignment(mach_task_self(), &own);

  ASSERT_RET(err, "task_get_assignment");
  for (unsigned int i = 0; i < nsets; i++) {
    if (sets[i] == own)
      continue;
    err = host_processor_set_priv(host_priv(), sets[i], &other);
    ASSERT_RET(err, "host_processor_set_priv");
    struct waiter w = { .port = mach_reply_port() };

    w.thread = test_thread_start(mach_task_self(), last_receive, &w);
    err = thread_assign(mach_thread_self(), other);
    ASSERT_RET(err, "thread_assign");
    while (!ready)
      __builtin_ia32_pause();
    spin(1000);
    terminate(&w);
    printf("timeout-race: ended the receiver from another processor\n");
    return;
  }
}

int main(int argc, char *argv[], int envc, char *envp[])
{
  processor_set_name_array_t sets = 0;
  mach_msg_type_number_t nsets = 0;
  unsigned int random = 12345, waits = 0, timed_out = 0;
  uint64_t end;
  int err;

  find_cycles_per_us();
  err = host_processor_sets(mach_host_self(), &sets, &nsets);
  ASSERT_RET(err, "host_processor_sets");
  for (unsigned int i = 0; i < WAITERS; i++) {
    struct waiter *w = &waiters[i];

    if (nsets > 1) {
      err = host_processor_set_priv(host_priv(), sets[i / WAYS % nsets],
                                    &w->set);
      ASSERT_RET(err, "host_processor_set_priv");
    }
    w->port = mach_reply_port();
    if (way_of(w) == SEND) {
      err = mach_port_set_qlimit(mach_task_self(), w->port, 1);
      ASSERT_RET(err, "mach_port_set_qlimit");
    }
    start(w);
  }

  end = uptime() + SECONDS * 1000000;
  for (unsigned int round = 1; round <= ROUNDS; round++) {
    struct waiter *w;

    random = random * 1103515245 + 12345;
    w = &waiters[(random >> 16) % WAITERS];
    spin((random >> 20) % 400);

    switch ((random >> 8) % 32) {
    case 0:
      terminate(w);
      start(w);
      break;
    case 1 ... 8:
      thread_abort(w->thread);
      break;
    default:
      wake(w);
    }

    if (round % CHECK_ROUNDS != 0)
      continue;
    for (unsigned int i = 0; i < WAITERS; i++) {
      w = &waiters[i];
      if (w->waits == w->checked)
        printf("timeout-race: thread %u stands after %u waits\n", i, w->waits);
      ASSERT(w->waits != w->checked, "a wait does not end");
      w->checked = w->waits;
    }
    if (uptime() > end)
      break;
  }

  for (unsigned int i = 0; i < WAITERS; i++) {
    terminate(&waiters[i]);
    waits += waiters[i].waits;
    timed_out += waiters[i].timed_out;
  }
  /* For the timers which these leave behind, if they do.  */
  msleep(50);

  printf("timeout-race: %u waits, %u ended by their time, %u of these early\n",
         waits, timed_out, early);
  ASSERT(early == 0, "a wait ended before its time");
  ASSERT(timed_out > 0 && timed_out < waits, "the waits did not race");
  if (nsets > 1)
    end_receiver(sets, nsets);
  return 0;
}
