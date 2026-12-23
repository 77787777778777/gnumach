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

/* The first need for a pager of an anonymous object hands the object to the
   default memory manager.  Whoever needs the pager, or a page from it, while
   that is going on has to be woken up when it is done.

   Without a default memory manager the hand-over waits for one, so the test
   holds it open until the others wait too, and then registers itself.  */

#include <syscalls.h>
#include <testlib.h>

#include <mach/machine/vm_param.h>
#include <mach/mach_types.h>
#include <mach/message.h>
#include <mach/thread_info.h>

#include <gnumach.user.h>
#include <mach.user.h>
#include <mach4.user.h>
#include <mach_port.user.h>

#define PAGER_DATA_REQUEST	2203
#define PAGER_CREATE		2250

/* The kernel remembers for the first 8192 pages of an object which of them
   its pager has.  It asks the pager about the others.  */
#define PAGES		10000
#define ASKED_PAGE	9000

#define KERNEL_CALL(call) do {                  \
    kern_return_t kr_ = (call);                 \
    ASSERT_RET (kr_, #call);                    \
  } while (0)

static task_t child;
static vm_address_t region;
static volatile int first_done, second_done, fault_done;

static void
create_proxy (void *arg)
{
  volatile int *done = arg;
  mach_port_t proxy;

  KERNEL_CALL (vm_region_create_proxy (child, region, VM_PROT_READ,
                                       vm_page_size, &proxy));
  *done = 1;
  thread_terminate (mach_thread_self ());
}

static void
touch_page (void *arg)
{
  *(volatile int *) (region + ASKED_PAGE * vm_page_size) = 1;
  fault_done = 1;
  thread_terminate (mach_thread_self ());
}

static void
wait_until_blocked (thread_t thread, int state, const char *what)
{
  struct thread_basic_info info;
  mach_msg_type_number_t count;
  int i;

  for (i = 0; i < 100; i++)
    {
      count = THREAD_BASIC_INFO_COUNT;
      KERNEL_CALL (thread_info (thread, THREAD_BASIC_INFO,
                                (thread_info_t) &info, &count));
      if (info.run_state == state)
        return;
      msleep (50);
    }
  FAILURE (what);
}

/* Return the data of the next item of a message and step past it.  */
static void *
next_item (char **cursor)
{
  mach_msg_type_t *type = (mach_msg_type_t *) *cursor;
  char *data = *cursor + sizeof *type;
  vm_size_t bytes = (type->msgt_size * type->msgt_number + 7) / 8;

  *cursor = data + ((bytes + sizeof (uintptr_t) - 1)
                    & ~(sizeof (uintptr_t) - 1));
  return data;
}

/* Receive a message for the memory manager, if one comes soon, and answer
   that it has no data.  Return the port of a new memory object.  */
static mach_port_t
serve (mach_port_t port)
{
  union
  {
    mach_msg_header_t header;
    char space[256];
  } message;
  char *cursor = message.space + sizeof message.header;
  mach_msg_return_t mr;
  mach_port_t control;
  vm_offset_t offset;
  vm_size_t length;

  mr = mach_msg (&message.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
                 sizeof message, port, 100, MACH_PORT_NULL);
  if (mr == MACH_RCV_TIMED_OUT)
    return MACH_PORT_NULL;
  ASSERT_RET (mr, "receive for the memory manager");

  if (message.header.msgh_id == PAGER_CREATE)
    return *(mach_port_t *) next_item (&cursor);
  if (message.header.msgh_id == PAGER_DATA_REQUEST)
    {
      control = *(mach_port_t *) next_item (&cursor);
      offset = *(vm_offset_t *) next_item (&cursor);
      length = *(vm_size_t *) next_item (&cursor);
      KERNEL_CALL (memory_object_data_unavailable (control, offset, length));
    }
  return MACH_PORT_NULL;
}

int
main (int argc, char *argv[], int envc, char *envp[])
{
  mach_port_t manager, registered, object = MACH_PORT_NULL;
  int i;

  KERNEL_CALL (mach_port_allocate (mach_task_self (),
                                   MACH_PORT_RIGHT_RECEIVE, &manager));

  /* The first caller keeps the map of its target locked, so give it the map
     of another task which shares the region.  */
  KERNEL_CALL (vm_allocate (mach_task_self (), &region,
                            PAGES * vm_page_size, TRUE));
  *(volatile int *) region = 1;
  KERNEL_CALL (vm_inherit (mach_task_self (), region, PAGES * vm_page_size,
                           VM_INHERIT_SHARE));
  KERNEL_CALL (task_create (mach_task_self (), TRUE, &child));

  wait_until_blocked (test_thread_start (mach_task_self (), create_proxy,
                                         (void *) &first_done),
                      TH_STATE_UNINTERRUPTIBLE,
                      "the first caller does not wait for a memory manager");
  wait_until_blocked (test_thread_start (mach_task_self (), create_proxy,
                                         (void *) &second_done),
                      TH_STATE_UNINTERRUPTIBLE,
                      "the second caller does not wait for the first");
  wait_until_blocked (test_thread_start (mach_task_self (), touch_page, 0),
                      TH_STATE_WAITING,
                      "the page fault does not wait for the pager");
  ASSERT (!first_done && !second_done && !fault_done, "nobody waited");

  registered = manager;
  KERNEL_CALL (vm_set_default_memory_manager (host_priv (), &registered));

  for (i = 0; i < 50 && !(first_done && second_done && fault_done); i++)
    if (object == MACH_PORT_NULL)
      object = serve (manager);
    else
      serve (object);

  printf ("first caller: %s\n", first_done ? "done" : "still waiting");
  printf ("second caller: %s\n", second_done ? "done" : "still waiting");
  printf ("page fault: %s\n", fault_done ? "done" : "still waiting");
  ASSERT (first_done, "the first caller was not woken");
  ASSERT (second_done && fault_done, "a waiter was not woken");
  return 0;
}
