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

/* When nobody maps a memory object any more, the kernel keeps it in a cache if
   the memory manager allows that, as long as it has pages.  When memory is
   short, the pageout daemon takes the pages, and with the last one it frees the
   object.  Somebody may use the object at that moment, as the memory manager
   does with each of its calls: that takes a reference and gives it back, and
   an object without pages is freed then as well.

   Here the main thread makes such objects of one page, until memory is short,
   and goes on.  The pageout daemon frees some thousands of them at a time, in
   the order in which they were made.  Meanwhile three threads use those objects
   again and again which it gets to next.  Another thread is the memory manager.
   No page is ever changed, so there is no need for a default memory manager.  */

#include <syscalls.h>
#include <testlib.h>

#include <mach/mach_types.h>
#include <mach/memory_object.h>
#include <mach/message.h>
#include <mach/mig_errors.h>
#include <mach/vm_statistics.h>
#include <mach/vm_wire.h>

#include <gnumach.user.h>
#include <mach.user.h>
#include <mach_host.user.h>
#include <mach_port.user.h>

#define OBJECT_READY		2094
#define OBJECT_INIT		2200
#define OBJECT_TERMINATE	2201
#define OBJECT_DATA_REQUEST	2203
#define OBJECT_DATA_RETURN	2208
#define PORT_DESTROY		3205

#define SECONDS	5

/* So many pages of memory are used, as an emulated machine would need minutes
   for all it has.  It has to be more than a tenth of all, as the kernel wants
   so many to be free after a shortage.  */
#define PAGES	16384

/* How many objects there can be at a time.  There is not memory for as many.  */
#define OBJECTS	PAGES

/* How many objects a thread uses, one after the other, before it looks again
   which one is the first that has not been freed.  */
#define WINDOW	64

#define KERNEL_CALL(call) do {                  \
    kern_return_t kr_ = (call);                 \
    ASSERT_RET (kr_, #call);                    \
  } while (0)

/* Let other threads run.  */
MACH_SYSCALL0 (60, boolean_t, swtch)

/* The stub of vm_map in this library uses a new port for each reply and never
   frees it.  That is too much memory for so many calls.  */
kern_return_t syscall_vm_map (mach_port_t task, vm_offset_t *address,
                              vm_size_t size, vm_offset_t mask,
                              boolean_t anywhere, mach_port_t object,
                              vm_offset_t offset, boolean_t copy,
                              vm_prot_t protection, vm_prot_t max_protection,
                              vm_inherit_t inheritance);

static mach_port_t all;
static struct
{
  mach_port_t pager;
  /* The control port while there is an object.  */
  volatile mach_port_t control;
} objects[OBJECTS];

/* How many objects have been made, and which one is the first that has not been
   freed, as far as anybody knows.  Object N is in slot N % OBJECTS.  */
static volatile unsigned int made, front;

/* How many were freed, and how many pages came back changed.  */
static volatile unsigned int freed, returned;

/* Return the data of the next item of a message, or the address of the data if
   it is not in the message, and step past it.  */
static void *
next_item (char **cursor)
{
  mach_msg_type_long_t *type = (mach_msg_type_long_t *) *cursor;
  boolean_t long_form = type->msgtl_header.msgt_longform;
  char *data = *cursor + (long_form ? sizeof *type : sizeof type->msgtl_header);
  vm_size_t bytes = long_form ? type->msgtl_size * type->msgtl_number
    : type->msgtl_header.msgt_size * type->msgtl_header.msgt_number;

  bytes = type->msgtl_header.msgt_inline ? (bytes + 7) / 8 : sizeof (void *);
  *cursor = data + ((bytes + sizeof (uintptr_t) - 1)
                    & ~(sizeof (uintptr_t) - 1));
  return data;
}

/* Call mach_port_destroy, with the same port for each reply.  */
static void
destroy_port (mach_port_t name)
{
  static mach_port_t reply = MACH_PORT_NULL;
  struct
  {
    mach_msg_header_t header;
    mach_msg_type_t type;
    mach_port_name_t name;
  } request = { { 0 } };
  union
  {
    mig_reply_header_t reply;
    char space[256];
  } answer;

  if (reply == MACH_PORT_NULL)
    reply = mach_reply_port ();

  request.header.msgh_bits = MACH_MSGH_BITS (MACH_MSG_TYPE_COPY_SEND,
                                             MACH_MSG_TYPE_MAKE_SEND_ONCE);
  request.header.msgh_size = sizeof request;
  request.header.msgh_remote_port = mach_task_self ();
  request.header.msgh_local_port = reply;
  request.header.msgh_id = PORT_DESTROY;
  request.type.msgt_name = MACH_MSG_TYPE_PORT_NAME;
  request.type.msgt_size = 32;
  request.type.msgt_number = 1;
  request.type.msgt_inline = TRUE;
  request.name = name;

  KERNEL_CALL (mach_msg (&request.header, MACH_SEND_MSG, sizeof request, 0,
                         MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE,
                         MACH_PORT_NULL));
  KERNEL_CALL (mach_msg (&answer.reply.Head, MACH_RCV_MSG, 0, sizeof answer,
                         reply, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL));
  KERNEL_CALL (answer.reply.RetCode);
}

/* The memory manager of all objects.  */
static void
be_manager (void *arg)
{
  static mach_port_t old[64][2];
  union
  {
    mach_msg_header_t header;
    char space[256];
  } message;
  unsigned int i, last = 0, next = 0;
  mach_port_t pager, control;
  vm_offset_t data;
  char *cursor;

  KERNEL_CALL (thread_wire (host_priv (), mach_thread_self (), TRUE));

  for (;;)
    {
      KERNEL_CALL (mach_msg (&message.header, MACH_RCV_MSG, 0, sizeof message,
                             all, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL));
      pager = message.header.msgh_local_port;
      cursor = message.space + sizeof message.header;
      control = *(mach_port_t *) next_item (&cursor);
      switch (message.header.msgh_id)
        {
        case OBJECT_INIT:
          KERNEL_CALL (memory_object_ready (control, TRUE,
                                            MEMORY_OBJECT_COPY_NONE));
          objects[made % OBJECTS].control = control;
          break;

        case OBJECT_DATA_REQUEST:
          data = *(vm_offset_t *) next_item (&cursor);
          KERNEL_CALL (memory_object_data_unavailable (control, data,
                                                       vm_page_size));
          break;

        case OBJECT_DATA_RETURN:
          next_item (&cursor);
          data = *(vm_offset_t *) next_item (&cursor);
          KERNEL_CALL (syscall_vm_deallocate (mach_task_self (), data,
                                              vm_page_size));
          returned++;
          break;

        case OBJECT_TERMINATE:
          while (objects[last].pager != pager)
            last = (last + 1) % OBJECTS;
          objects[last].control = MACH_PORT_NULL;
          freed++;
          /* The other threads can still be using the control port.  Destroy
             the ports of an earlier object.  */
          for (i = 0; i < 2; i++)
            if (old[next][i] != MACH_PORT_NULL)
              destroy_port (old[next][i]);
          old[next][0] = control;
          old[next][1] = *(mach_port_t *) next_item (&cursor);
          next = (next + 1) % (sizeof old / sizeof *old);
          break;
        }
    }
}

/* Use the objects which are freed next, all the time.  memory_object_ready says
   nothing new about them.  Its stub would wait if an object is gone and nobody
   receives from its port any more.  */
static void
use_objects (void *arg)
{
  struct
  {
    mach_msg_header_t header;
    struct
    {
      mach_msg_type_t type;
      int value;
    } item[2];
  } request = { { 0 } };
  unsigned int i, n;

  for (i = 0; i < 2; i++)
    {
      request.item[i].type.msgt_name = MACH_MSG_TYPE_INTEGER_32;
      request.item[i].type.msgt_size = 32;
      request.item[i].type.msgt_number = 1;
      request.item[i].type.msgt_inline = TRUE;
    }
  request.item[0].type.msgt_name = MACH_MSG_TYPE_BOOLEAN;
  request.item[0].value = TRUE;
  request.item[1].value = MEMORY_OBJECT_COPY_NONE;

  for (;;)
    {
      for (i = 0, n = front; i < WINDOW && n < made; i++, n++)
        {
          request.header.msgh_bits = MACH_MSGH_BITS (MACH_MSG_TYPE_COPY_SEND, 0);
          request.header.msgh_size = sizeof request;
          request.header.msgh_remote_port = objects[n % OBJECTS].control;
          request.header.msgh_local_port = MACH_PORT_NULL;
          request.header.msgh_id = OBJECT_READY;
          /* This fails if the object has been freed.  */
          if (request.header.msgh_remote_port == MACH_PORT_NULL
              || mach_msg (&request.header, MACH_SEND_MSG | MACH_SEND_TIMEOUT,
                           sizeof request, 0, MACH_PORT_NULL, 0,
                           MACH_PORT_NULL) != MACH_MSG_SUCCESS)
            {
              if (n == front)
                front = n + 1;
            }
        }
      swtch ();
    }
}

/* Has it gone on for long enough since the first object was freed?  */
static bool
done (void)
{
  static uint64_t end;
  time_value64_t now;

  if (freed == 0)
    return false;
  KERNEL_CALL (host_get_uptime64 (host_priv (), &now));
  if (end == 0)
    end = now.seconds + SECONDS;
  return now.seconds >= end;
}

static mach_port_t
new_pager (void)
{
  mach_port_t self = mach_task_self (), port;

  KERNEL_CALL (syscall_mach_port_allocate (self, MACH_PORT_RIGHT_RECEIVE,
                                           &port));
  KERNEL_CALL (mach_port_insert_right (self, port, port,
                                       MACH_MSG_TYPE_MAKE_SEND));
  KERNEL_CALL (mach_port_move_member (self, port, all));
  return port;
}

int
main (int argc, char *argv[], int envc, char *envp[])
{
  mach_port_t self = mach_task_self ();
  vm_statistics_data_t stats;
  vm_address_t address;
  vm_size_t pages;
  unsigned int i, kept = 0;

  KERNEL_CALL (mach_port_allocate (self, MACH_PORT_RIGHT_PORT_SET, &all));
  for (i = 0; i < OBJECTS; i++)
    objects[i].pager = new_pager ();

  test_thread_start (self, be_manager, 0);
  for (i = 0; i < 3; i++)
    test_thread_start (self, use_objects, 0);
  KERNEL_CALL (vm_wire_all (host_priv (), self, VM_WIRE_CURRENT));

  /* Take away what is not needed.  */
  KERNEL_CALL (vm_statistics (self, &stats));
  if (stats.free_count > PAGES)
    {
      pages = stats.free_count - PAGES;
      KERNEL_CALL (vm_allocate (self, &address, pages * vm_page_size, TRUE));
      KERNEL_CALL (vm_wire (host_priv (), self, address, pages * vm_page_size,
                            VM_PROT_READ | VM_PROT_WRITE));
    }

  while (made % 64 != 0 || !done ())
    {
      i = made % OBJECTS;
      if (objects[i].control != MACH_PORT_NULL)
        {
          /* The pageout daemon passed this one over, as somebody was using it.
             Do not wait for the daemon: it only goes on while memory gets
             short.  */
          made++;
          kept++;
          continue;
        }
      address = 0;
      KERNEL_CALL (syscall_vm_map (self, &address, vm_page_size, 0, TRUE,
                                   objects[i].pager, 0, FALSE, VM_PROT_READ,
                                   VM_PROT_READ, VM_INHERIT_NONE));
      (void) *(volatile int *) address;
      KERNEL_CALL (syscall_vm_deallocate (self, address, vm_page_size));
      made++;
    }

  printf ("%u objects were made, %u freed, %u pages came back changed\n",
          made - kept, freed, returned);
  ASSERT (freed > 0, "memory never got short");
  return 0;
}
