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

/* When the last mapping of a memory object goes, the kernel takes the control
   port and the name port from the object.  Another processor may handle a
   call on one of these ports at that moment.  It finds the object or does
   not, but the two processors must not wait for each other: then the whole
   system stops.  */

#include <syscalls.h>
#include <testlib.h>

#include <mach/machine/vm_param.h>
#include <mach/mach_types.h>
#include <mach/memory_object.h>
#include <mach/message.h>

#include <gnumach.user.h>
#include <mach.user.h>
#include <mach_port.user.h>

#define OBJECT_INIT		2200
#define OBJECT_TERMINATE	2201

#define OBJECTS	1000		/* for each of the two ports */
#define CALLS	100		/* at most, for each object */
#define DELAYS	50		/* before an object ends */
#define DELAY	100		/* turns of a loop */

#define KERNEL_CALL(call) do {                  \
    kern_return_t kr_ = (call);                 \
    ASSERT_RET (kr_, #call);                    \
  } while (0)

static mach_port_t object;
static volatile mach_port_t port;
static volatile int is_name;
static volatile int number;	/* of the object which has PORT, or 0 */
static volatile unsigned int calls;

/* Call the port of the object which is mapped now until the object has ended.
   The last calls may fail.  */
static void
call_port (void *arg)
{
  int last = 0;

  for (;;)
    {
      int now = number;
      kern_return_t kr;
      int i;

      if (now == 0 || now == last)
        continue;
      last = now;
      for (i = 0; i < CALLS && number == now; i++)
        {
          if (is_name)
            kr = vm_object_sync (port, 0, vm_page_size, FALSE, FALSE, FALSE);
          else
            kr = memory_object_lock_request (port, 0, vm_page_size,
                                             MEMORY_OBJECT_RETURN_NONE, FALSE,
                                             VM_PROT_NO_CHANGE,
                                             MACH_PORT_NULL);
          if (kr == KERN_SUCCESS)
            calls++;
        }
    }
}

/* Wait for the message ID about the object.  It has rights to the control
   port and the name port.  */
static void
receive (mach_msg_id_t id, mach_port_t *control, mach_port_t *name)
{
  struct
  {
    mach_msg_header_t header;
    struct
    {
      mach_msg_type_t type;
      union
      {
        mach_port_t port;
        uintptr_t space;
      };
    } item[2];
    char rest[256];
  } message;
  mach_msg_return_t mr;

  mr = mach_msg (&message.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
                 sizeof message, object, 5000, MACH_PORT_NULL);
  ASSERT_RET (mr, "receive a message about the object");
  ASSERT (message.header.msgh_id == id, "an unexpected message");
  *control = message.item[0].port;
  *name = message.item[1].port;
}

static void
use_objects (int by_name)
{
  mach_port_t task = mach_task_self (), control, name;
  volatile int turns;
  int i;

  is_name = by_name;
  calls = 0;
  for (i = 0; i < OBJECTS; i++)
    {
      vm_address_t address = 0;

      KERNEL_CALL (vm_map (task, &address, vm_page_size, 0, TRUE, object, 0,
                           FALSE, VM_PROT_READ | VM_PROT_WRITE,
                           VM_PROT_READ | VM_PROT_WRITE, VM_INHERIT_NONE));
      receive (OBJECT_INIT, &control, &name);
      KERNEL_CALL (memory_object_ready (control, FALSE,
                                        MEMORY_OBJECT_COPY_DELAY));

      /* The object ends a little earlier or later during the calls.  */
      port = by_name ? name : control;
      number = i + 1;
      for (turns = 0; turns < i % DELAYS * DELAY; turns++)
        ;
      KERNEL_CALL (vm_deallocate (task, address, vm_page_size));
      number = 0;

      receive (OBJECT_TERMINATE, &control, &name);
      KERNEL_CALL (mach_port_destroy (task, control));
      KERNEL_CALL (mach_port_destroy (task, name));
    }
  printf ("%s port: %d objects ended, %u calls\n",
          by_name ? "name" : "control", OBJECTS, calls);
}

int
main (int argc, char *argv[], int envc, char *envp[])
{
  KERNEL_CALL (mach_port_allocate (mach_task_self (), MACH_PORT_RIGHT_RECEIVE,
                                   &object));
  KERNEL_CALL (mach_port_insert_right (mach_task_self (), object, object,
                                       MACH_MSG_TYPE_MAKE_SEND));
  test_thread_start (mach_task_self (), call_port, 0);
  use_objects (0);
  use_objects (1);
  return 0;
}
