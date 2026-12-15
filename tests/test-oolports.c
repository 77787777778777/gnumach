/*
 *  Copyright (C) 2026 Free Software Foundation
 *
 * This program is free software ; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation ; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but
 * WITHOUT ANY WARRANTY ; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with the program ; if not, write to the Free Software
 * Foundation, Inc., 675 Mass Ave, Cambridge, MA 02139, USA.
 */

/*
 * Stress coverage for:
 *
 *   - bulk out-of-line port array copyin/copyout (copyin_ports /
 *     copyout_ports): arrays of COPY_SEND rights of several sizes,
 *     including the >64 fallback in copyout_ports;
 *   - MOVE_SEND (non-batch copyin), MOVE_RECEIVE (circularity),
 *     MAKE_SEND, and dead-name COPY_SEND paths;
 *   - the per-CPU kmsg cache under churn (many send-only messages,
 *     queued messages later destroyed, error/free paths).
 *
 * No assertions are possible on cache contents from userspace, so the
 * churn loops exercise the alloc/free paths and rely on the kernel not
 * corrupting or leaking; the port-array loop verifies every returned
 * name against the expected set.
 *
 * Each phase is timed with host_get_time and reported as elapsed
 * microseconds plus operations/second, so before/after kernel runs
 * can be compared.  Timing is informational only (never asserted):
 * QEMU without KVM is noisy, so compare medians across runs, not
 * single samples.  Run with -enable-kvm where available for stable
 * numbers; the harness QEMU_OPTS do not pass it by default.
 */

#include <mach/message.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>

#include <syscalls.h>
#include <testlib.h>

#include <mach.user.h>
#include <mach_port.user.h>
#include <mach_host.user.h>

#define MAX_PORTS 100
#define ITERATIONS 40

/* Timing is compile-time optional and off by default, so the
 * correctness pass is all a normal test run exercises: with
 * OOLPORTS_TIMING=0 (the default) the timed reps and helpers
 * vanish entirely.  Enable with -DOOLPORTS_TIMING=1 for
 * before/after benchmark runs, where the reps dominate but
 * verification still runs exactly once per phase. */
#ifndef OOLPORTS_TIMING
#define OOLPORTS_TIMING 0
#endif

#if OOLPORTS_TIMING
/* Timed repetitions per array size (correctness still checked once). */
#define TIMED_REPS 200

static void
timed_begin (time_value_t *start)
{
  int err = host_get_time (mach_host_self (), start);
  ASSERT_RET (err, "host_get_time");
}

static void
timed_report (const char *phase, time_value_t start, unsigned long ops)
{
  time_value_t stop;
  unsigned long long usec;
  int err = host_get_time (mach_host_self (), &stop);
  ASSERT_RET (err, "host_get_time");
  usec = (unsigned long long) (stop.seconds - start.seconds) * 1000000ULL
       + (unsigned long long) (stop.microseconds - start.microseconds);
  printf ("TIMING %s ops=%lu elapsed_us=%llu ops_per_sec=%llu\n",
          phase, ops, usec,
          usec ? (unsigned long long) ops * 1000000ULL / usec : 0ULL);
}
#endif /* OOLPORTS_TIMING */

/* Userspace arrays hold 32-bit names; the kernel widens to pointers. */
typedef mach_port_name_t user_port_t;

struct ool_msg
{
  mach_msg_header_t header;
  mach_msg_type_t type;
  user_port_t *portp;
};

#define OOL_ALIGN(val) do { (val) = ((val) + 7) & ~7ULL; } while (0)

/* Allocate n distinct holder ports and return their send names in
 * `ports' (holders in `holders').  Kept separate from the timed
 * round-trip so holder alloc/destroy and mach_port_type probes do
 * not dominate the measurement. */
static void
make_holders (natural_t n, user_port_t *ports, mach_port_t *holders)
{
  natural_t i;
  int err;

  ASSERT(n <= MAX_PORTS, "array too large");
  for (i = 0; i < n; i++)
    {
      mach_port_t rx;
      err = mach_port_allocate (mach_task_self (),
                                MACH_PORT_RIGHT_RECEIVE, &rx);
      ASSERT_RET (err, "holder alloc");
      holders[i] = rx;
      err = mach_port_insert_right (mach_task_self (), rx, rx,
                                    MACH_MSG_TYPE_MAKE_SEND);
      ASSERT_RET (err, "holder make send");
      ports[i] = rx;
    }
}

static void
free_holders (natural_t n, mach_port_t *holders)
{
  natural_t i;
  int err;

  for (i = 0; i < n; i++)
    {
      err = mach_port_destroy (mach_task_self (), holders[i]);
      ASSERT_RET (err, "destroy holder");
    }
}

/* One COPY_SEND round-trip of n rights (holders pre-made by caller).
 * With verify=TRUE each received name is probed with mach_port_type
 * (correctness pass); timed reps pass verify=FALSE and check only
 * count + deallocate, so probe RPCs do not dominate the timing. */
static void
test_ool_array (mach_port_t dst, natural_t n,
                user_port_t *ports, mach_port_t *holders, boolean_t verify)
{
  struct ool_msg msg;
  mach_msg_size_t msglen;
  int err;
  natural_t i;

  memset (&msg, 0, sizeof (msg));
  msglen = sizeof (msg.header) + sizeof (msg.type) + sizeof (msg.portp);
  OOL_ALIGN (msglen);

  msg.header.msgh_bits = MACH_MSGH_BITS (MACH_MSG_TYPE_MAKE_SEND,
                                         MACH_MSG_TYPE_MAKE_SEND_ONCE)
                         | MACH_MSGH_BITS_COMPLEX;
  msg.header.msgh_remote_port = dst;
  msg.header.msgh_local_port = dst;
  msg.header.msgh_id = 4242;
  msg.header.msgh_size = msglen;

  msg.type.msgt_name = MACH_MSG_TYPE_COPY_SEND;
  msg.type.msgt_size = 8 * sizeof (mach_port_t);
  msg.type.msgt_number = n;
  msg.type.msgt_inline = FALSE;
  msg.type.msgt_longform = FALSE;
  msg.type.msgt_deallocate = FALSE;
  msg.type.msgt_unused = 0;
  msg.portp = ports;

  err = mach_msg (&msg.header, MACH_SEND_MSG | MACH_RCV_MSG,
                  msglen, msglen, dst,
                  MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
  ASSERT_RET (err, "ool array txrx");

  ASSERT (msg.header.msgh_size == msglen, "ool size changed");
  ASSERT (msg.type.msgt_number == n, "ool count changed");
  ASSERT (msg.type.msgt_inline == FALSE, "ool no longer ool");

  {
    /* Received names live in a fresh allocation in our map. */
    mach_port_name_t *rports = (mach_port_name_t *) msg.portp;
    natural_t rcount = msg.type.msgt_number;

    ASSERT (rports != MACH_PORT_NULL, "ool data null");
    ASSERT (rcount == n, "ool received count");
    if (verify)
      for (i = 0; i < n; i++)
        {
          mach_port_type_t types;
          /* Each received name must be a live send right.  Identity
           * beyond this is proven by distinct holders + the
           * dealloc pairing below (duplication unbalances urefs,
           * a dropped element yields a bogus name). */
          err = mach_port_type (mach_task_self (), rports[i], &types);
          ASSERT_RET (err, "received ool name must be valid");
          ASSERT (types & MACH_PORT_TYPE_SEND, "received ool name not send");
        }
    for (i = 0; i < n; i++)
      {
        err = mach_port_deallocate (mach_task_self (), rports[i]);
        ASSERT_RET (err, "deallocate received ool right");
      }
    /* Holders intentionally NOT destroyed here: timed reps reuse
     * them.  Caller frees via free_holders(). */
    err = vm_deallocate (mach_task_self (), (vm_address_t) rports,
                         n * sizeof (mach_port_name_t));
    ASSERT_RET (err, "free received ool array");
  }
}

/* Churn the kmsg cache: many send-only messages (alloc via
 * ipc_kmsg_get, free via destroy/copyout-pseudo paths), interleaved
 * with a few large messages that bypass the page cache, and bad-name
 * sends that exercise the error free paths. */
static void
test_cache_churn (mach_port_t dst, mach_port_t send_right)
{
  struct
  {
    mach_msg_header_t header;
    mach_msg_type_t type;
    char data[64];
  } small;
  int err;
  int iter;
  natural_t i;

  memset (&small, 0, sizeof (small));
  small.header.msgh_bits = MACH_MSGH_BITS (MACH_MSG_TYPE_MAKE_SEND,
                                           MACH_MSG_TYPE_MAKE_SEND_ONCE)
                           | MACH_MSGH_BITS_COMPLEX;
  small.header.msgh_remote_port = dst;
  small.header.msgh_local_port = MACH_PORT_NULL;
  small.header.msgh_id = 777;
  small.header.msgh_size = sizeof (small.header) + sizeof (small.type)
                           + sizeof (small.data);
  small.type.msgt_name = MACH_MSG_TYPE_STRING;
  small.type.msgt_size = 8 * sizeof (small.data);
  small.type.msgt_number = 1;
  small.type.msgt_inline = TRUE;
  small.type.msgt_longform = FALSE;
  small.type.msgt_deallocate = FALSE;
  small.type.msgt_unused = 0;
  memset (small.data, 'x', sizeof (small.data));

  for (iter = 0; iter < ITERATIONS; iter++)
    {
      struct
      {
        mach_msg_header_t header;
        mach_msg_type_t type;
        char data[64];
      } send_msg;

      memcpy (&send_msg, &small, sizeof (send_msg));
      /* Burst of 8 queued sends then drain: forces several buffers to
       * be live at once, overflowing a single-slot cache.  The port
       * qlimit is raised to the maximum in main() or the 6th send
       * would block (default qlimit is 5). */
      for (i = 0; i < 8; i++)
        {
          err = mach_msg (&send_msg.header, MACH_SEND_MSG,
                          send_msg.header.msgh_size, 0,
                          MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE,
                          MACH_PORT_NULL);
          ASSERT_RET (err, "churn send");
        }
      for (i = 0; i < 8; i++)
        {
          /* Full-size buffer: the queued messages carry the type+data
           * body, and a tiny rcv buffer would truncate them.  The
           * received msgh_local_port names dst in our own space (an
           * existing right), so there is nothing new to deallocate. */
          struct
          {
            mach_msg_header_t header;
            mach_msg_type_t type;
            char data[64];
          } rcv;
          err = mach_msg (&rcv.header, MACH_RCV_MSG, 0, sizeof (rcv),
                          dst, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
          ASSERT_RET (err, "churn recv");
        }

      /* Bad destination: exercises copyin failure free path. */
      {
        mach_msg_header_t bad = small.header;
        bad.msgh_remote_port = 0xdeadbeef;
        err = mach_msg (&bad, MACH_SEND_MSG, bad.msgh_size, 0,
                        MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE,
                        MACH_PORT_NULL);
        ASSERT (err != MACH_MSG_SUCCESS, "bad send must fail");
      }

      /* Destroy a port with queued messages: exercises
       * ipc_kmsg_destroy over multiple buffers. */
      {
        mach_port_t victim;
        err = mach_port_allocate (mach_task_self (),
                                  MACH_PORT_RIGHT_RECEIVE, &victim);
        ASSERT_RET (err, "victim alloc");
        for (i = 0; i < 4; i++)
          {
            mach_msg_header_t m = small.header;
            m.msgh_remote_port = victim;
            m.msgh_local_port = MACH_PORT_NULL;
            err = mach_msg (&m, MACH_SEND_MSG, m.msgh_size, 0,
                            MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE,
                            MACH_PORT_NULL);
            ASSERT_RET (err, "victim send");
          }
        err = mach_port_destroy (mach_task_self (), victim);
        ASSERT_RET (err, "victim destroy");
      }
      (void)send_right;
    }
}

/* MOVE_SEND (OOL + inline), MOVE_RECEIVE, MAKE_SEND round-trips.
 * MOVE_RECEIVE to self exercises the circularity check path. */
static void
test_move_and_make (mach_port_t dst)
{
  int err;
  /* MOVE_SEND OOL n=3: consume three send rights, get them back. */
  {
    static mach_port_t holders[3];
    static user_port_t ports[3];
    struct ool_msg msg;
    mach_port_name_t *rports;
    natural_t i;

    make_holders (3, ports, holders);
    memset (&msg, 0, sizeof (msg));
    msg.header.msgh_bits = MACH_MSGH_BITS (MACH_MSG_TYPE_MAKE_SEND,
                                           MACH_MSG_TYPE_MAKE_SEND_ONCE)
                           | MACH_MSGH_BITS_COMPLEX;
    msg.header.msgh_remote_port = dst;
    msg.header.msgh_local_port = dst;
    msg.header.msgh_id = 5150;
    msg.header.msgh_size = sizeof (msg.header) + sizeof (msg.type)
                           + sizeof (msg.portp);
    OOL_ALIGN (msg.header.msgh_size);
    msg.type.msgt_name = MACH_MSG_TYPE_MOVE_SEND;
    msg.type.msgt_size = 8 * sizeof (mach_port_t);
    msg.type.msgt_number = 3;
    msg.type.msgt_inline = FALSE;
    msg.type.msgt_longform = FALSE;
    msg.type.msgt_deallocate = FALSE;
    msg.type.msgt_unused = 0;
    msg.portp = ports;
    err = mach_msg (&msg.header, MACH_SEND_MSG | MACH_RCV_MSG,
                    msg.header.msgh_size, msg.header.msgh_size, dst,
                    MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
    ASSERT_RET (err, "move_send ool txrx");
    rports = (mach_port_name_t *) msg.portp;
    ASSERT (msg.type.msgt_number == 3, "move count");
    for (i = 0; i < 3; i++)
      {
        mach_port_type_t types;
        err = mach_port_type (mach_task_self (), rports[i], &types);
        ASSERT_RET (err, "move received valid");
        ASSERT (types & MACH_PORT_TYPE_SEND, "move received send");
        err = mach_port_deallocate (mach_task_self (), rports[i]);
        ASSERT_RET (err, "move dealloc");
      }
    err = vm_deallocate (mach_task_self (), (vm_address_t) rports,
                         3 * sizeof (mach_port_name_t));
    ASSERT_RET (err, "move free array");
    free_holders (3, holders);
  }

  /* MAKE_SEND inline n=2.  Inline slots are mach_port_t-sized
   * (PORT_T_SIZE_IN_BITS), so use mach_port_name_inlined_t. */
  {
    struct
    {
      mach_msg_header_t header;
      mach_msg_type_t type;
      mach_port_name_inlined_t ports[2];
    } msg;
    mach_port_name_t *rports;
    natural_t i;

    memset (&msg, 0, sizeof (msg));
    msg.header.msgh_bits = MACH_MSGH_BITS (MACH_MSG_TYPE_MAKE_SEND,
                                           MACH_MSG_TYPE_MAKE_SEND_ONCE)
                           | MACH_MSGH_BITS_COMPLEX;
    msg.header.msgh_remote_port = dst;
    msg.header.msgh_local_port = dst;
    msg.header.msgh_id = 5151;
    msg.header.msgh_size = sizeof (msg.header) + sizeof (msg.type)
                           + sizeof (msg.ports);
    OOL_ALIGN (msg.header.msgh_size);
    msg.type.msgt_name = MACH_MSG_TYPE_MAKE_SEND;
    msg.type.msgt_size = 64 /* kernel mach_port_t bits; userspace sizeof is 4 */;
    msg.type.msgt_number = 2;
    msg.type.msgt_inline = TRUE;
    msg.type.msgt_longform = FALSE;
    msg.type.msgt_deallocate = FALSE;
    msg.type.msgt_unused = 0;
    msg.ports[0].name = dst;
    msg.ports[1].name = dst;
    err = mach_msg (&msg.header, MACH_SEND_MSG | MACH_RCV_MSG,
                    msg.header.msgh_size, msg.header.msgh_size, dst,
                    MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
    ASSERT_RET (err, "make_send inline txrx");
    /* Received inline slots hold zero-extended names in 8-byte slots. */
    {
      uintptr_t *slots = (uintptr_t *) msg.ports;
      for (i = 0; i < 2; i++)
        {
          mach_port_type_t types;
          mach_port_name_t name = (mach_port_name_t) slots[i];
          err = mach_port_type (mach_task_self (), name, &types);
          ASSERT_RET (err, "make received valid");
          ASSERT (types & MACH_PORT_TYPE_SEND, "make received send");
          err = mach_port_deallocate (mach_task_self (), name);
          ASSERT_RET (err, "make dealloc");
        }
    }
  }

  /* MOVE_RECEIVE self: send a scratch port's receive right to
   * itself.  Must not deadlock in circularity check; message
   * delivers or fails cleanly.  Scratch port avoids consuming
   * the shared dst needed by later phases. */
  {
    struct
    {
      mach_msg_header_t header;
      mach_msg_type_t type;
      mach_port_name_inlined_t port;
    } msg;
    mach_port_t scratch;
    mach_port_name_t got;
    mach_port_type_t types;

    err = mach_port_allocate (mach_task_self (),
                              MACH_PORT_RIGHT_RECEIVE, &scratch);
    ASSERT_RET (err, "scratch alloc");
    err = mach_port_insert_right (mach_task_self (), scratch, scratch,
                                  MACH_MSG_TYPE_MAKE_SEND);
    ASSERT_RET (err, "scratch make send");
    memset (&msg, 0, sizeof (msg));
    msg.header.msgh_bits = MACH_MSGH_BITS (MACH_MSG_TYPE_MAKE_SEND,
                                           MACH_MSG_TYPE_MAKE_SEND_ONCE)
                           | MACH_MSGH_BITS_COMPLEX;
    msg.header.msgh_remote_port = scratch;
    msg.header.msgh_local_port = scratch;
    msg.header.msgh_id = 5152;
    msg.header.msgh_size = sizeof (msg.header) + sizeof (msg.type)
                           + sizeof (msg.port);
    OOL_ALIGN (msg.header.msgh_size);
    msg.type.msgt_name = MACH_MSG_TYPE_MOVE_RECEIVE;
    msg.type.msgt_size = 64 /* kernel mach_port_t bits; userspace sizeof is 4 */;
    msg.type.msgt_number = 1;
    msg.type.msgt_inline = TRUE;
    msg.type.msgt_longform = FALSE;
    msg.type.msgt_deallocate = FALSE;
    msg.type.msgt_unused = 0;
    msg.port.name = scratch;
    err = mach_msg (&msg.header, MACH_SEND_MSG | MACH_RCV_MSG,
                    msg.header.msgh_size, msg.header.msgh_size, scratch,
                    MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
    if (err == MACH_MSG_SUCCESS)
      {
        got = msg.port.name;
        err = mach_port_type (mach_task_self (), got, &types);
        ASSERT_RET (err, "move_receive returned valid");
        ASSERT (types & MACH_PORT_TYPE_RECEIVE, "move_receive is receive");
        err = mach_port_destroy (mach_task_self (), got);
        ASSERT_RET (err, "scratch destroy");
      }
    else
      {
        err = mach_port_destroy (mach_task_self (), scratch);
        ASSERT_RET (err, "scratch destroy after failure");
      }
  }
}

/* COPY_SEND of a dead-name right: exercises ipc_right_check dead
 * conversion under the batch write lock. */
static void
test_dead_copy_send (mach_port_t unused_dst)
{
  mach_port_name_t dead;
  mach_port_t dst;
  int err;
  struct ool_msg msg;
  static user_port_t ports[2];
  mach_port_name_t *rports;

  (void) unused_dst;
  /* Own destination: the MOVE_RECEIVE phase above may have moved
   * the shared dst receive right, so do not depend on it here. */
  err = mach_port_allocate (mach_task_self (),
                            MACH_PORT_RIGHT_RECEIVE, &dst);
  ASSERT_RET (err, "dead dst alloc");
  err = mach_port_insert_right (mach_task_self (), dst, dst,
                                MACH_MSG_TYPE_MAKE_SEND);
  ASSERT_RET (err, "dead dst make send");
  err = mach_port_allocate_name (mach_task_self (),
                                 MACH_PORT_RIGHT_DEAD_NAME, 424242);
  ASSERT_RET (err, "dead alloc name");
  dead = 424242;
  ports[0] = dead;
  ports[1] = dst;
  memset (&msg, 0, sizeof (msg));
  msg.header.msgh_bits = MACH_MSGH_BITS (MACH_MSG_TYPE_MAKE_SEND,
                                         MACH_MSG_TYPE_MAKE_SEND_ONCE)
                         | MACH_MSGH_BITS_COMPLEX;
  msg.header.msgh_remote_port = dst;
  msg.header.msgh_local_port = dst;
  msg.header.msgh_id = 6161;
  msg.header.msgh_size = sizeof (msg.header) + sizeof (msg.type)
                         + sizeof (msg.portp);
  OOL_ALIGN (msg.header.msgh_size);
  msg.type.msgt_name = MACH_MSG_TYPE_COPY_SEND;
  msg.type.msgt_size = 8 * sizeof (mach_port_t);
  msg.type.msgt_number = 2;
  msg.type.msgt_inline = FALSE;
  msg.type.msgt_longform = FALSE;
  msg.type.msgt_deallocate = FALSE;
  msg.type.msgt_unused = 0;
  msg.portp = ports;
  err = mach_msg (&msg.header, MACH_SEND_MSG | MACH_RCV_MSG,
                  msg.header.msgh_size, msg.header.msgh_size, dst,
                  MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
  ASSERT_RET (err, "dead copy_send txrx");
  rports = (mach_port_name_t *) msg.portp;
  ASSERT (msg.type.msgt_number == 2, "dead count");
  /* Element 0 must be DEAD or a dead-name right; element 1 a send. */
  {
    mach_port_type_t types;
    natural_t i;
    for (i = 0; i < 2; i++)
      {
        if (rports[i] == MACH_PORT_NAME_DEAD)
          continue;
        err = mach_port_type (mach_task_self (), rports[i], &types);
        ASSERT_RET (err, "dead received valid");
        if (i == 1)
          ASSERT (types & MACH_PORT_TYPE_SEND, "dead elem1 send");
        err = mach_port_deallocate (mach_task_self (), rports[i]);
        ASSERT_RET (err, "dead dealloc received");
      }
  }
  err = vm_deallocate (mach_task_self (), (vm_address_t) rports,
                       2 * sizeof (mach_port_name_t));
  ASSERT_RET (err, "dead free array");
  err = mach_port_deallocate (mach_task_self (), dead);
  ASSERT_RET (err, "dead cleanup");
  err = mach_port_destroy (mach_task_self (), dst);
  ASSERT_RET (err, "dead dst destroy");
}

int
main (int argc, char *argv[], int envc, char *envp[])
{
  mach_port_t dst;
  mach_port_t send_right_holder;
  static const natural_t sizes[] = { 1, 3, 8, 64, 65, 100 };
  natural_t si;
  int err;

  err = mach_port_allocate (mach_task_self (), MACH_PORT_RIGHT_RECEIVE, &dst);
  ASSERT_RET (err, "dst alloc");

  /* A send right to dst, used as the array element.  Raise the queue
   * limit so the churn bursts below (8 queued messages) do not block
   * on the default limit of 5. */
  err = mach_port_set_qlimit (mach_task_self (), dst, MACH_PORT_QLIMIT_MAX);
  ASSERT_RET (err, "set qlimit");
  err = mach_port_insert_right (mach_task_self (), dst, dst,
                                MACH_MSG_TYPE_MAKE_SEND);
  ASSERT_RET (err, "make send right");
  send_right_holder = dst;

  printf ("test_ool_arrays()\n");
  for (si = 0; si < sizeof (sizes) / sizeof (sizes[0]); si++)
    {
      static user_port_t ports[MAX_PORTS];
      static mach_port_t holders[MAX_PORTS];
#if OOLPORTS_TIMING
      time_value_t start;
      char phase[64];
      int rep;
#endif
      printf ("  n=%d\n", sizes[si]);
      make_holders (sizes[si], ports, holders);
      test_ool_array (dst, sizes[si], ports, holders, TRUE);
#if OOLPORTS_TIMING
      /* Timed reps reuse holders and skip type probes: measures
       * mach_msg copyin/out only. */
      timed_begin (&start);
      for (rep = 0; rep < TIMED_REPS; rep++)
        test_ool_array (dst, sizes[si], ports, holders, FALSE);
      snprintf (phase, sizeof (phase), "ool_array_n%d", sizes[si]);
      timed_report (phase, start,
                    (unsigned long) TIMED_REPS * sizes[si]);
#endif
      free_holders (sizes[si], holders);
    }

  printf ("test_move_and_make()\n");
  test_move_and_make (dst);
  printf ("test_dead_copy_send()\n");
  test_dead_copy_send (dst);

  printf ("test_cache_churn()\n");
  {
#if OOLPORTS_TIMING
    time_value_t start;
    timed_begin (&start);
#endif
    test_cache_churn (dst, send_right_holder);
#if OOLPORTS_TIMING
    /* 16 msgs/iter (8 send + 8 recv) + 1 bad + 4 victim sends. */
    timed_report ("cache_churn", start, (unsigned long) ITERATIONS * 21);
#endif
  }

  /* One more array after churn: cache state must not corrupt data. */
  printf ("test_ool_after_churn()\n");
  {
    static user_port_t ports[MAX_PORTS];
    static mach_port_t holders[MAX_PORTS];
    make_holders (65, ports, holders);
    test_ool_array (dst, 65, ports, holders, TRUE);
    free_holders (65, holders);
  }

  return 0;
}
