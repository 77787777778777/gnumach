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

/* The kernel holds the port of an interrupt handler, and takes the handler
   for dead when it holds the last reference.  Ports are registered here while
   messages come and go on them on another processor.  If a reference gets lost,
   the kernel stops in an assertion, or forgets a living handler, or lets a
   dead one go earlier than the others.  */

#include <syscalls.h>
#include <testlib.h>

#include <device/device_types.h>
#include <mach/message.h>

#include <device.user.h>
#include <mach.user.h>
#include <mach_port.user.h>

#define LINE		5	/* nothing uses it here */
#define HANDLERS	100
#define MESSAGES	4
/* The kernel looks for dead handlers once a second.  */
#define LOOKED_MS	2500

#define KERNEL_CALL(call) do {                  \
    kern_return_t kr_ = (call);                 \
    ASSERT_RET (kr_, #call);                    \
  } while (0)

/* The port that messages are to be sent to, and the one they are sent to.  */
static volatile mach_port_t wanted, busy;

static void
messages (void *arg)
{
  mach_msg_header_t message;
  mach_port_t port;
  int i;

  for (;;)
    {
      busy = port = wanted;
      if (port == MACH_PORT_NULL)
        continue;
      for (i = 0; i < MESSAGES; i++)
        {
          message.msgh_bits = MACH_MSGH_BITS (MACH_MSG_TYPE_MAKE_SEND, 0);
          message.msgh_size = sizeof message;
          message.msgh_remote_port = port;
          message.msgh_local_port = MACH_PORT_NULL;
          message.msgh_id = i;
          ASSERT_RET (mach_msg (&message, MACH_SEND_MSG, sizeof message, 0,
                                MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE,
                                MACH_PORT_NULL), "send");
        }
      for (i = 0; i < MESSAGES; i++)
        ASSERT_RET (mach_msg (&message, MACH_RCV_MSG, 0, sizeof message, port,
                              MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL),
                    "receive");
    }
}

int
main (int argc, char *argv[], int envc, char *envp[])
{
  mach_port_t handler[HANDLERS];
  device_t irq;
  long before, left;
  int i, forgotten = 0;

  KERNEL_CALL (device_open (device_priv (), D_READ | D_WRITE, "irq", &irq));
  test_thread_start (mach_task_self (), messages, 0);
  msleep (100);
  before = unnamed_ports ();

  for (i = 0; i < HANDLERS; i++)
    {
      KERNEL_CALL (mach_port_allocate (mach_task_self (),
                                       MACH_PORT_RIGHT_RECEIVE, &handler[i]));
      wanted = handler[i];
      while (busy != handler[i])
        msleep (1);
      KERNEL_CALL (device_intr_register (irq, LINE, 0, handler[i],
                                         MACH_MSG_TYPE_MAKE_SEND));
      wanted = MACH_PORT_NULL;
      while (busy != MACH_PORT_NULL)
        msleep (1);
    }

  /* A handler which the kernel knows cannot be registered again.  */
  msleep (LOOKED_MS);
  for (i = 0; i < HANDLERS; i++)
    if (device_intr_register (irq, LINE, 0, handler[i],
                              MACH_MSG_TYPE_MAKE_SEND) == D_SUCCESS)
      forgotten++;
  for (i = 0; i < HANDLERS; i++)
    KERNEL_CALL (mach_port_destroy (mach_task_self (), handler[i]));
  /* The kernel takes the dead handlers of a line for dead after the next
     interrupt, which does not come on this one.  So it has all of the ports
     still.  If it learns to see the end of a handler by itself, it has none.
     Some of them are missing if references were lost.  */
  msleep (LOOKED_MS);
  left = unnamed_ports () - before;

  printf ("%d handlers, %d forgotten, %ld ports left behind\n", HANDLERS,
          forgotten, left);
  ASSERT (forgotten == 0, "the kernel forgot a living interrupt handler");
  ASSERT (left == HANDLERS || left == 0,
          "the kernel does not treat the dead handlers alike");
  return 0;
}
