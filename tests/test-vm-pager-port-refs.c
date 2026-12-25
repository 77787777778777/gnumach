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

/* When the kernel gives a memory object up, it holds the port of the object
   while its pager, on another processor, receives messages from the same port
   and destroys it.  With a reference too few the kernel stops in an assertion
   when the port is destroyed.  With one too many the port stays behind, which
   is counted here.  */

#include <syscalls.h>
#include <testlib.h>

#include <mach/machine/vm_param.h>
#include <mach/mach_types.h>
#include <mach/memory_object.h>
#include <mach/message.h>
#include <mach/notify.h>

#include <mach.user.h>
#include <mach_port.user.h>

#define OBJECT_INIT		2200
#define OBJECT_TERMINATE	2201
#define OBJECT_DATA_REQUEST	2203
#define OBJECT_DATA_RETURN	2208

/* The kernel writes this many pages back right before it gives the object
   up, so that the pager is still busy with them then.  */
#define PAGES	4
#define OBJECTS	2000
/* As many can be on their way out at a time.  */
#define AHEAD	8

#define KERNEL_CALL(call) do {                  \
    kern_return_t kr_ = (call);                 \
    ASSERT_RET (kr_, #call);                    \
  } while (0)

static mach_port_t objects;
static volatile unsigned int destroyed;

/* Return the data of the next item of a message and step past it.  */
static void *
next_item (char **cursor)
{
  mach_msg_type_long_t *type = (mach_msg_type_long_t *) *cursor;
  mach_msg_type_t *header = &type->msgtl_header;
  vm_size_t bytes;
  char *data;

  if (header->msgt_longform)
    {
      data = *cursor + sizeof *type;
      bytes = (type->msgtl_size * type->msgtl_number + 7) / 8;
    }
  else
    {
      data = *cursor + sizeof *header;
      bytes = (header->msgt_size * header->msgt_number + 7) / 8;
    }

  if (!header->msgt_inline)
    bytes = sizeof (vm_address_t);
  *cursor = data + ((bytes + sizeof (uintptr_t) - 1)
                    & ~(sizeof (uintptr_t) - 1));
  return data;
}

static void
serve (mach_msg_header_t *message)
{
  mach_port_t task = mach_task_self ();
  mach_port_t object = message->msgh_local_port, control, name;
  char *cursor = (char *) (message + 1);
  vm_offset_t offset;

  if (message->msgh_id == MACH_NOTIFY_NO_SENDERS)
    {
      KERNEL_CALL (mach_port_mod_refs (task, object,
                                       MACH_PORT_RIGHT_RECEIVE, -1));
      destroyed++;
      return;
    }

  control = *(mach_port_t *) next_item (&cursor);
  switch (message->msgh_id)
    {
    case OBJECT_INIT:
      name = *(mach_port_t *) next_item (&cursor);
      KERNEL_CALL (memory_object_ready (control, FALSE,
                                        MEMORY_OBJECT_COPY_DELAY));
      KERNEL_CALL (mach_port_deallocate (task, control));
      KERNEL_CALL (mach_port_deallocate (task, name));
      break;

    case OBJECT_DATA_REQUEST:
      offset = *(vm_offset_t *) next_item (&cursor);
      KERNEL_CALL (memory_object_data_unavailable (control, offset,
                                                   vm_page_size));
      KERNEL_CALL (mach_port_deallocate (task, control));
      break;

    case OBJECT_DATA_RETURN:
      next_item (&cursor);
      KERNEL_CALL (vm_deallocate (task, *(vm_address_t *) next_item (&cursor),
                                  vm_page_size));
      KERNEL_CALL (mach_port_deallocate (task, control));
      break;

    case OBJECT_TERMINATE:
      name = *(mach_port_t *) next_item (&cursor);
      KERNEL_CALL (mach_port_mod_refs (task, control,
                                       MACH_PORT_RIGHT_RECEIVE, -1));
      KERNEL_CALL (mach_port_mod_refs (task, name,
                                       MACH_PORT_RIGHT_RECEIVE, -1));
      break;

    default:
      printf ("message %d\n", message->msgh_id);
      FAILURE ("an unexpected message for the pager");
    }
}

static void
pager (void *arg)
{
  union
  {
    mach_msg_header_t header;
    char space[512];
  } message;

  for (;;)
    {
      ASSERT_RET (mach_msg (&message.header, MACH_RCV_MSG, 0, sizeof message,
                            objects, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL),
                  "receive for the pager");
      serve (&message.header);
    }
}

/* Map a new object, write to it, and unmap it again.  */
static void
use_object (void)
{
  mach_port_t task = mach_task_self (), object, previous;
  vm_address_t address = 0;
  int i;

  KERNEL_CALL (mach_port_allocate (task, MACH_PORT_RIGHT_RECEIVE, &object));
  KERNEL_CALL (mach_port_move_member (task, object, objects));
  KERNEL_CALL (mach_port_request_notification (task, object,
                                               MACH_NOTIFY_NO_SENDERS, 1,
                                               object,
                                               MACH_MSG_TYPE_MAKE_SEND_ONCE,
                                               &previous));
  KERNEL_CALL (mach_port_insert_right (task, object, object,
                                       MACH_MSG_TYPE_MAKE_SEND));
  KERNEL_CALL (vm_map (task, &address, PAGES * vm_page_size, 0, TRUE, object,
                       0, FALSE, VM_PROT_READ | VM_PROT_WRITE,
                       VM_PROT_READ | VM_PROT_WRITE, VM_INHERIT_NONE));
  KERNEL_CALL (mach_port_deallocate (task, object));
  for (i = 0; i < PAGES; i++)
    *(volatile int *) (address + i * vm_page_size) = i;
  KERNEL_CALL (vm_deallocate (task, address, PAGES * vm_page_size));
}

static void
use_objects (unsigned int count)
{
  static unsigned int used;
  int i;

  while (count-- > 0)
    {
      use_object ();
      used++;
      while (used - destroyed >= AHEAD)
        msleep (1);
    }
  for (i = 0; i < 200 && destroyed != used; i++)
    msleep (50);
  ASSERT (destroyed == used, "the kernel did not give an object up");
  /* It still has its own reference for a moment.  */
  msleep (100);
}

int
main (int argc, char *argv[], int envc, char *envp[])
{
  long before, after;

  KERNEL_CALL (mach_port_allocate (mach_task_self (),
                                   MACH_PORT_RIGHT_PORT_SET, &objects));
  test_thread_start (mach_task_self (), pager, 0);

  use_objects (AHEAD);
  before = unnamed_ports ();
  use_objects (OBJECTS);
  after = unnamed_ports ();
  printf ("%d memory objects, %ld ports left behind\n", OBJECTS,
          after - before);
  ASSERT (after == before, "the port of a memory object was not freed");
  return 0;
}
