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

/* When the last mapping of a memory object goes, the kernel sends the changed
   pages to its pager.  For an object of the default memory manager nobody
   needs them, if nobody else has a right to the object: nobody can map it
   again.  In all other cases they have to come.  */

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
#define NO_MEANING		9999

#define PAGES	32

#define KERNEL_CALL(call) do {                  \
    kern_return_t kr_ = (call);                 \
    ASSERT_RET (kr_, #call);                    \
  } while (0)

static mach_port_t objects;
static mach_port_t control;
static volatile int stop, stopped;
static volatile unsigned int returned, terminated, destroyed;

/* Return the data of the next item of a message, set BYTES to their size and
   step past the item.  */
static void *
next_item (char **cursor, vm_size_t *bytes)
{
  mach_msg_type_long_t *type = (mach_msg_type_long_t *) *cursor;
  mach_msg_type_t *header = &type->msgtl_header;
  vm_size_t size;
  char *data;

  if (header->msgt_longform)
    {
      data = *cursor + sizeof *type;
      *bytes = (type->msgtl_size * type->msgtl_number + 7) / 8;
    }
  else
    {
      data = *cursor + sizeof *header;
      *bytes = (header->msgt_size * header->msgt_number + 7) / 8;
    }

  size = header->msgt_inline ? *bytes : sizeof (vm_address_t);
  *cursor = data + ((size + sizeof (uintptr_t) - 1)
                    & ~(sizeof (uintptr_t) - 1));
  return data;
}

static void
serve (mach_msg_header_t *message)
{
  mach_port_t task = mach_task_self (), sender, name;
  char *cursor = (char *) (message + 1);
  vm_offset_t offset;
  vm_address_t data;
  vm_size_t bytes, i;

  if (message->msgh_id == NO_MEANING)
    return;
  if (message->msgh_id == MACH_NOTIFY_NO_SENDERS)
    {
      KERNEL_CALL (mach_port_mod_refs (task, message->msgh_local_port,
                                       MACH_PORT_RIGHT_RECEIVE, -1));
      destroyed++;
      return;
    }

  sender = *(mach_port_t *) next_item (&cursor, &bytes);
  switch (message->msgh_id)
    {
    case OBJECT_INIT:
      name = *(mach_port_t *) next_item (&cursor, &bytes);
      KERNEL_CALL (memory_object_ready (sender, FALSE,
                                        MEMORY_OBJECT_COPY_DELAY));
      KERNEL_CALL (mach_port_deallocate (task, name));
      control = sender;
      break;

    case OBJECT_DATA_REQUEST:
      offset = *(vm_offset_t *) next_item (&cursor, &bytes);
      KERNEL_CALL (memory_object_data_unavailable (sender, offset,
                                                   vm_page_size));
      KERNEL_CALL (mach_port_deallocate (task, sender));
      break;

    case OBJECT_DATA_RETURN:
      offset = *(vm_offset_t *) next_item (&cursor, &bytes);
      data = *(vm_address_t *) next_item (&cursor, &bytes);
      for (i = 0; i < bytes; i += vm_page_size)
        {
          ASSERT (*(unsigned int *) (data + i)
                  == (offset + i) / vm_page_size + 1, "not what was written");
          returned++;
        }
      KERNEL_CALL (vm_deallocate (task, data, bytes));
      KERNEL_CALL (mach_port_deallocate (task, sender));
      break;

    case OBJECT_TERMINATE:
      name = *(mach_port_t *) next_item (&cursor, &bytes);
      KERNEL_CALL (mach_port_destroy (task, sender));
      KERNEL_CALL (mach_port_destroy (task, name));
      terminated++;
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
  mach_msg_return_t mr;

  for (;;)
    {
      stopped = stop;
      if (stopped)
        {
          msleep (1);
          continue;
        }
      mr = mach_msg (&message.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
                     sizeof message, objects, 10, MACH_PORT_NULL);
      if (mr == MACH_RCV_TIMED_OUT)
        continue;
      ASSERT_RET (mr, "receive for the pager");
      serve (&message.header);
    }
}

/* Let the messages for the pager wait, or not.  */
static void
keep_waiting (int yes)
{
  stop = yes;
  while (stopped != yes)
    msleep (1);
}

static void
wait_until (volatile unsigned int *count, const char *what)
{
  int i;

  for (i = 0; i < 500 && *count == 0; i++)
    msleep (10);
  ASSERT (*count == 1, what);
}

enum situation
{
  HELD,				/* this task has a right to the object */
  UNREACHABLE,			/* nobody has */
  RETURNED,			/* nobody has, half of the pages are waiting
				   to be received */
  SIGNALLED,			/* this task has one, and a message sent
				   with a send-once right is waiting */
};

/* Map a new object, change its pages, unmap it, and tell how many of them the
   pager gets.  */
static unsigned int
use_object (enum situation situation)
{
  mach_port_t task = mach_task_self (), object, previous, once;
  mach_msg_type_name_t type;
  mach_msg_header_t message;
  vm_address_t address = 0;
  int i;

  returned = terminated = destroyed = 0;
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
  for (i = 0; i < PAGES; i++)
    *(volatile unsigned int *) (address + i * vm_page_size) = i + 1;

  if (situation == UNREACHABLE || situation == RETURNED)
    KERNEL_CALL (mach_port_deallocate (task, object));
  if (situation == RETURNED)
    {
      keep_waiting (1);
      KERNEL_CALL (memory_object_lock_request (control, 0,
                                               PAGES / 2 * vm_page_size,
                                               MEMORY_OBJECT_RETURN_DIRTY,
                                               FALSE, VM_PROT_NO_CHANGE,
                                               MACH_PORT_NULL));
    }
  if (situation == SIGNALLED)
    {
      keep_waiting (1);
      KERNEL_CALL (mach_port_extract_right (task, object,
                                            MACH_MSG_TYPE_MAKE_SEND_ONCE,
                                            &once, &type));
      message.msgh_bits = MACH_MSGH_BITS (MACH_MSG_TYPE_MOVE_SEND_ONCE, 0);
      message.msgh_size = sizeof message;
      message.msgh_remote_port = once;
      message.msgh_local_port = MACH_PORT_NULL;
      message.msgh_id = NO_MEANING;
      ASSERT_RET (mach_msg (&message, MACH_SEND_MSG, sizeof message, 0,
                            MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE,
                            MACH_PORT_NULL), "send to the object");
    }

  KERNEL_CALL (vm_deallocate (task, address, PAGES * vm_page_size));
  keep_waiting (0);
  wait_until (&terminated, "the kernel did not give the object up");
  if (situation == HELD || situation == SIGNALLED)
    KERNEL_CALL (mach_port_deallocate (task, object));
  wait_until (&destroyed, "somebody still has a right to the object");
  return returned;
}

int
main (int argc, char *argv[], int envc, char *envp[])
{
  unsigned int other, held, unreachable, waiting, signalled;
  mach_port_t manager;

  KERNEL_CALL (mach_port_allocate (mach_task_self (),
                                   MACH_PORT_RIGHT_PORT_SET, &objects));
  test_thread_start (mach_task_self (), pager, 0);
  other = use_object (UNREACHABLE);

  KERNEL_CALL (mach_port_allocate (mach_task_self (),
                                   MACH_PORT_RIGHT_RECEIVE, &manager));
  KERNEL_CALL (vm_set_default_memory_manager (host_priv (), &manager));
  held = use_object (HELD);
  unreachable = use_object (UNREACHABLE);
  waiting = use_object (RETURNED);
  signalled = use_object (SIGNALLED);

  printf ("of %d changed pages the pager got:\n", PAGES);
  printf ("%u: not the default memory manager\n", other);
  printf ("%u: this task has a right to the object\n", held);
  printf ("%u: nobody has a right to it\n", unreachable);
  printf ("%u: nobody has, and %d pages were on their way\n", waiting,
          PAGES / 2);
  printf ("%u: this task has a right, and a message is waiting\n", signalled);
  ASSERT (other == PAGES && held == PAGES && signalled == PAGES,
          "changed pages were lost");
  ASSERT (unreachable == 0 && waiting == PAGES / 2,
          "the pager got pages which nobody can need");
  return 0;
}
