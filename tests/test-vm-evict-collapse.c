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

/* When memory is short, the kernel sends pages of anonymous memory to the
   default memory manager.  If the object of such a page has no pager yet, but
   another object behind it which nobody else uses, the kernel first joins the
   two.  It has the object unlocked for a moment while it does so.

   An object has another one behind it when a task was copied, as fork does,
   and has written to its memory since then.  The one behind has no other user
   any more when the copy has ended.

   Here one thread makes memory short, and another deallocates such memory just
   when the kernel has got to it.  The test itself is the default memory
   manager, and it forgets every page.  */

#include <syscalls.h>
#include <testlib.h>

#include <mach/machine/vm_param.h>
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

#define OBJECT_TERMINATE	2201
#define OBJECT_DATA_REQUEST	2203
#define OBJECT_DATA_RETURN	2208
#define OBJECT_CREATE		2250
#define OBJECT_DATA_INITIALIZE	2251

#define PORT_DESTROY		3205
#define PORT_MOVE_MEMBER	3213

#define SECONDS	10

/* So many pages of memory are used.  An emulated machine would need minutes
   for all it has.  */
#define PAGES	32768

/* Regions of two pages, with a hole behind each, so that each has an object of
   its own.  */
#define REGIONS	2048
#define MARK	0x5eed

#define KERNEL_CALL(call) do {                  \
    kern_return_t kr_ = (call);                 \
    ASSERT_RET (kr_, #call);                    \
  } while (0)

/* Let other threads run.  */
MACH_SYSCALL0 (60, boolean_t, swtch)

static mach_port_t manager;
static vm_address_t regions;

/* The manager has this as well.  */
static struct
{
  /* The region whose page the manager got last, and how many pages it got in
     all.  */
  volatile unsigned int front, returned;
} *shared;

/* The round in which the regions may be deallocated, the last one in which
   they are, and whether there is nothing to wait for any more.  */
static volatile unsigned int begun, ended;
static volatile boolean_t hurry;

static vm_address_t
region (unsigned int i)
{
  return regions + (vm_size_t) i * 3 * vm_page_size;
}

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

/* Call mach_port_destroy or mach_port_move_member.  Their stubs in this library
   use a new port for each reply and never free it.  That is too much memory for
   as many calls as the manager makes.  */
static void
port_call (mach_msg_id_t id, mach_port_t name, mach_port_t after)
{
  static mach_port_t reply = MACH_PORT_NULL;
  struct
  {
    mach_msg_header_t header;
    struct
    {
      mach_msg_type_t type;
      mach_port_name_t name;
    } port[2];
  } request = { { 0 } };
  union
  {
    mig_reply_header_t reply;
    char space[256];
  } answer;
  unsigned int i, number = id == PORT_MOVE_MEMBER ? 2 : 1;

  if (reply == MACH_PORT_NULL)
    reply = mach_reply_port ();

  request.header.msgh_bits = MACH_MSGH_BITS (MACH_MSG_TYPE_COPY_SEND,
                                             MACH_MSG_TYPE_MAKE_SEND_ONCE);
  request.header.msgh_size = sizeof request.header
    + number * sizeof request.port[0];
  request.header.msgh_remote_port = mach_task_self ();
  request.header.msgh_local_port = reply;
  request.header.msgh_id = id;
  for (i = 0; i < number; i++)
    {
      request.port[i].type.msgt_name = MACH_MSG_TYPE_PORT_NAME;
      request.port[i].type.msgt_size = 32;
      request.port[i].type.msgt_number = 1;
      request.port[i].type.msgt_inline = TRUE;
      request.port[i].name = i == 0 ? name : after;
    }

  KERNEL_CALL (mach_msg (&request.header, MACH_SEND_MSG,
                         request.header.msgh_size, 0, MACH_PORT_NULL,
                         MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL));
  KERNEL_CALL (mach_msg (&answer.reply.Head, MACH_RCV_MSG, 0, sizeof answer,
                         reply, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL));
  KERNEL_CALL (answer.reply.RetCode);
}

/* Be the default memory manager.  It has a task of its own, so that it never
   has to wait for the map of the one which runs out of memory.  */
static void
be_manager (void *arg)
{
  static mach_port_t old[64][3];
  mach_port_t self = mach_task_self (), objects, port;
  union
  {
    mach_msg_header_t header;
    char space[256];
  } message;
  vm_offset_t data;
  unsigned int i, next = 0;
  char *cursor;

  KERNEL_CALL (thread_wire (host_priv (), mach_thread_self (), TRUE));
  KERNEL_CALL (mach_port_allocate (self, MACH_PORT_RIGHT_PORT_SET, &objects));
  KERNEL_CALL (mach_port_move_member (self, manager, objects));

  for (;;)
    {
      KERNEL_CALL (mach_msg (&message.header, MACH_RCV_MSG, 0, sizeof message,
                             objects, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL));
      cursor = message.space + sizeof message.header;
      /* The port of a new object, or the control port of one.  */
      port = *(mach_port_t *) next_item (&cursor);
      switch (message.header.msgh_id)
        {
        case OBJECT_CREATE:
          port_call (PORT_MOVE_MEMBER, port, objects);
          break;
        case OBJECT_DATA_REQUEST:
          data = *(vm_offset_t *) next_item (&cursor);
          KERNEL_CALL (memory_object_data_unavailable (port, data,
                                                       vm_page_size));
          break;
        case OBJECT_DATA_INITIALIZE:
        case OBJECT_DATA_RETURN:
          next_item (&cursor);
          data = *(vm_offset_t *) next_item (&cursor);
          if (((unsigned int *) data)[0] == MARK)
            shared->front = ((unsigned int *) data)[1];
          shared->returned++;
          KERNEL_CALL (syscall_vm_deallocate (self, data, vm_page_size));
          break;
        case OBJECT_TERMINATE:
          /* The kernel can still be using the ports of this object.  Destroy
             those of an earlier one.  */
          for (i = 0; i < 3; i++)
            if (old[next][i] != MACH_PORT_NULL)
              port_call (PORT_DESTROY, old[next][i], MACH_PORT_NULL);
          old[next][0] = message.header.msgh_local_port;
          old[next][1] = port;
          old[next][2] = *(mach_port_t *) next_item (&cursor);
          next = (next + 1) % (sizeof old / sizeof *old);
          break;
        }
    }
}

/* Deallocate the regions in the order in which the kernel takes their pages.
   Do so with 16 at a time when it has got to the first of them: it needs longer
   for each, and is at one of them at the same time.  */
static void
free_regions (void *arg)
{
  unsigned int i;

  for (;;)
    {
      while (begun == ended)
        swtch ();
      for (i = 0; i < REGIONS; i++)
        {
          while (shared->front < i / 16 * 16 && ! hurry)
            swtch ();
          KERNEL_CALL (syscall_vm_deallocate (mach_task_self (), region (i),
                                              2 * vm_page_size));
        }
      ended = begun;
    }
}

/* Make the regions.  The first page of each is in an object which was shared
   with a copy of the task, the second one was written after that.  */
static void
make_regions (void)
{
  mach_port_t self = mach_task_self ();
  vm_address_t address;
  volatile unsigned int *page;
  unsigned int i;
  task_t copy;

  for (i = 0; i < REGIONS; i++)
    {
      address = region (i);
      KERNEL_CALL (syscall_vm_allocate (self, &address, 2 * vm_page_size,
                                        FALSE));
      *(volatile unsigned int *) address = 1;
    }
  KERNEL_CALL (task_create (self, TRUE, &copy));
  for (i = 0; i < REGIONS; i++)
    {
      page = (volatile unsigned int *) (region (i) + vm_page_size);
      page[0] = MARK;
      page[1] = i;
    }
  KERNEL_CALL (task_terminate (copy));
  KERNEL_CALL (syscall_mach_port_deallocate (self, copy));
}

/* Has it gone on for long enough since the manager got the first page?  */
static bool
done (void)
{
  static uint64_t end;
  time_value64_t now;

  if (shared->returned == 0)
    return false;
  KERNEL_CALL (host_get_uptime64 (host_priv (), &now));
  if (end == 0)
    end = now.seconds + SECONDS;
  return now.seconds >= end;
}

int
main (int argc, char *argv[], int envc, char *envp[])
{
  mach_port_t self = mach_task_self (), registered;
  vm_statistics_data_t stats;
  vm_address_t taken;
  vm_size_t pages, i;
  unsigned int round;
  task_t other;

  KERNEL_CALL (vm_allocate (self, (vm_address_t *) &shared, vm_page_size, TRUE));
  KERNEL_CALL (vm_inherit (self, (vm_address_t) shared, vm_page_size,
                           VM_INHERIT_SHARE));
  shared->front = shared->returned = 0;

  /* The manager is in a copy of this task, where the ports it needs have the
     same names as here.  */
  KERNEL_CALL (mach_port_allocate (self, MACH_PORT_RIGHT_RECEIVE, &manager));
  registered = manager;
  KERNEL_CALL (vm_set_default_memory_manager (host_priv (), &registered));
  KERNEL_CALL (task_create (self, TRUE, &other));
  KERNEL_CALL (mach_port_insert_right (other, host_priv (), host_priv (),
                                       MACH_MSG_TYPE_COPY_SEND));
  KERNEL_CALL (mach_port_insert_right (other, manager, manager,
                                       MACH_MSG_TYPE_MOVE_RECEIVE));
  test_thread_start (other, be_manager, 0);
  KERNEL_CALL (vm_wire_all (host_priv (), other, VM_WIRE_CURRENT));

  test_thread_start (self, free_regions, 0);
  KERNEL_CALL (vm_wire_all (host_priv (), self, VM_WIRE_CURRENT));

  /* Take away what is not needed.  */
  KERNEL_CALL (vm_statistics (self, &stats));
  if (stats.free_count > PAGES)
    {
      pages = stats.free_count - PAGES;
      KERNEL_CALL (vm_allocate (self, &taken, pages * vm_page_size, TRUE));
      KERNEL_CALL (vm_wire (host_priv (), self, taken, pages * vm_page_size,
                            VM_PROT_READ | VM_PROT_WRITE));
    }
  /* The copies of this task need nothing but the regions.  */
  KERNEL_CALL (vm_inherit (self, VM_MIN_ADDRESS,
                           VM_MAX_ADDRESS - VM_MIN_ADDRESS, VM_INHERIT_NONE));

  /* Look for a place for the regions.  */
  pages = REGIONS * 3;
  KERNEL_CALL (vm_allocate (self, &regions, pages * vm_page_size, TRUE));
  KERNEL_CALL (vm_deallocate (self, regions, pages * vm_page_size));

  KERNEL_CALL (vm_statistics (self, &stats));
  pages = stats.free_count + stats.free_count / 4;

  for (round = 1; round <= 200 && !done (); round++)
    {
      shared->front = 0;
      hurry = FALSE;
      make_regions ();
      begun = round;

      /* Use up memory, until the kernel has got to all regions.  */
      KERNEL_CALL (syscall_vm_allocate (self, &taken, pages * vm_page_size,
                                        TRUE));
      for (i = 0; i < pages && ended != round; i++)
        {
          if (i % 256 == 0 && done ())
            break;
          *(volatile unsigned int *) (taken + i * vm_page_size) = 1;
        }
      hurry = TRUE;
      while (ended != round)
        swtch ();
      KERNEL_CALL (syscall_vm_deallocate (self, taken, pages * vm_page_size));
    }

  printf ("%u pages were given to the default memory manager in %u rounds\n",
          shared->returned, round - 1);
  ASSERT (shared->returned > 0, "memory never got short");
  return 0;
}
