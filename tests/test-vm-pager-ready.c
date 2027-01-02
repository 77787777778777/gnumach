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
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License along
 * with this program ; if not, write to the Free Software Foundation, Inc.,
 * 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301, USA.
 */

/* A fault on a fresh page of an anonymous object while its pager is being
   created.

   vm_region_create_proxy creates the pager of an anonymous object at once
   (vm_object_pager_create), with the map only read-locked, so another
   thread of the same task can fault in the object at that moment.  When
   pager_ready is set before memory_object_create has given the port of the
   pager to the default memory manager, such a fault sends
   memory_object_data_request to a port whose receiver is still the kernel;
   the message number then leads ipc_kobject_server to the device pager's
   routine, which does not know the port and panics.

   The manager is this test: it answers the create message (takes the
   receive right), data requests (memory_object_data_unavailable) and
   terminate.  Every round has a region of its own of 8192 + 2048 pages;
   nearly all of it is never touched.  Thread A touches fresh pages from
   page 8192 upward, one after the other, without a pause; the main thread
   calls vm_region_create_proxy on the region after a few of them.  When
   both are done the proxy and the region are deallocated (the object ends)
   and the next round starts.  */

#include <syscalls.h>
#include <testlib.h>
#include <mach/machine/vm_param.h>
#include <mach/mach_types.h>
#include <mach/message.h>
#include <gnumach.user.h>
#include <mach.user.h>
#include <mach4.user.h>
#include <mach_port.user.h>

#define PAGER_TERMINATE		2201
#define PAGER_DATA_REQUEST	2203
#define PAGER_CREATE		2250

/* The kernel remembers for the first 8192 pages of an object which of them
   its pager has; a fault on a page beyond them always asks the pager.  */
#define BASE_PAGES	8192
#define EXTRA_PAGES	2048
#define PAGES		(BASE_PAGES + EXTRA_PAGES)

/* Fresh pages thread A touches in a round, and the number of rounds.  */
#define TOUCH		64
#define ROUNDS		100

/* A wait takes at most this many turns of msleep (1).  */
#define WAIT		20000

#define KERNEL_CALL(call) do {                  \
    kern_return_t kr_ = (call);                 \
    ASSERT_RET (kr_, #call);                    \
  } while (0)

static vm_address_t region;
static volatile int begun, touched, a_done;
static volatile int creates, requests, terminations;
static mach_port_t manager_port;
static volatile mach_port_t pager_port;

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

/* Receive one message for the memory manager, if one comes soon, and answer
   it.  */
static void
serve (void)
{
  union
  {
    mach_msg_header_t header;
    char space[256];
  } message;
  char *cursor = message.space + sizeof message.header;
  mach_msg_return_t mr;
  mach_port_t control, name;
  vm_offset_t offset;
  mach_port_t port = pager_port;

  if (port == MACH_PORT_NULL)
    port = manager_port;

  mr = mach_msg (&message.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
                 sizeof message, port, 10, MACH_PORT_NULL);
  if (mr == MACH_RCV_TIMED_OUT)
    return;
  ASSERT_RET (mr, "receive for the memory manager");

  if (message.header.msgh_id == PAGER_CREATE)
    {
      vm_size_t size;

      pager_port = *(mach_port_t *) next_item (&cursor);
      size = *(vm_size_t *) next_item (&cursor);
      ASSERT (size == PAGES * vm_page_size,
              "the object of the region has another size");
      control = *(mach_port_t *) next_item (&cursor);
      name = *(mach_port_t *) next_item (&cursor);
      (void) mach_port_deallocate (mach_task_self (), control);
      (void) mach_port_deallocate (mach_task_self (), name);
      creates++;
      return;
    }
  if (message.header.msgh_id == PAGER_DATA_REQUEST)
    {
      control = *(mach_port_t *) next_item (&cursor);
      offset = *(vm_offset_t *) next_item (&cursor);
      requests++;
      {
        vm_size_t length = *(vm_size_t *) next_item (&cursor);
        KERNEL_CALL (memory_object_data_unavailable (control, offset,
                                                     length));
      }
      return;
    }
  if (message.header.msgh_id == PAGER_TERMINATE)
    {
      control = *(mach_port_t *) next_item (&cursor);
      name = *(mach_port_t *) next_item (&cursor);
      (void) mach_port_destroy (mach_task_self (), control);
      (void) mach_port_destroy (mach_task_self (), name);
      {
        mach_port_t dead = pager_port;
        pager_port = MACH_PORT_NULL;
        (void) mach_port_destroy (mach_task_self (), dead);
      }
      terminations++;
      return;
    }
  return;
}

static void
manager (void *arg)
{
  for (;;)
    serve ();
}

/* Thread A: touch fresh pages beyond the existence map, one after the
   other, without a pause.  */
static void
touch_fresh (void *arg)
{
  int n;

  begun = 1;
  for (n = 0; n < TOUCH; n++)
    {
      *(volatile int *) (region
                         + (vm_offset_t) (BASE_PAGES + n) * vm_page_size) = 1;
      touched = n + 1;
    }
  a_done = 1;
  thread_terminate (mach_thread_self ());
}

static void
wait_spin (volatile int *value, int at_least, const char *what)
{
  unsigned long i;

  for (i = 0; i < 1000000000UL; i++)
    {
      if (*value >= at_least)
        return;
    }
  FAILURE (what);
}

static void
wait_for (volatile int *value, int at_least, const char *what)
{
  int i;

  for (i = 0; i < WAIT; i++)
    {
      if (*value >= at_least)
        return;
      msleep (1);
    }
  FAILURE (what);
}

int
main (int argc, char *argv[], int envc, char *envp[])
{
  mach_port_t registered, proxy;
  int r;

  KERNEL_CALL (mach_port_allocate (mach_task_self (), MACH_PORT_RIGHT_RECEIVE,
                                   &manager_port));
  registered = manager_port;
  KERNEL_CALL (vm_set_default_memory_manager (host_priv (), &registered));

  test_thread_start (mach_task_self (), manager, 0);

  for (r = 0; r < ROUNDS; r++)
    {
      begun = 0;
      touched = 0;
      a_done = 0;
      /* A region of its own: with an inheritance of its own no neighbour is
         joined, so the object is the region's and ends with it.  */
      KERNEL_CALL (vm_map (mach_task_self (), &region,
                           PAGES * vm_page_size, 0, TRUE,
                           MEMORY_OBJECT_NULL, 0, FALSE,
                           VM_PROT_READ | VM_PROT_WRITE,
                           VM_PROT_READ | VM_PROT_WRITE,
                           VM_INHERIT_NONE));
      test_thread_start (mach_task_self (), touch_fresh, 0);
      wait_spin (&begun, 1, "A did not begin");
      wait_spin (&touched, 4, "A did not touch four pages");
      KERNEL_CALL (vm_region_create_proxy (mach_task_self (), region,
                                           VM_PROT_ALL,
                                           PAGES * vm_page_size, &proxy));
      wait_for (&a_done, 1, "A did not finish");
      KERNEL_CALL (mach_port_deallocate (mach_task_self (), proxy));
      KERNEL_CALL (vm_deallocate (mach_task_self (), region,
                                  PAGES * vm_page_size));
      wait_for (&terminations, r + 1, "the manager did not get terminate");
      if (r % 10 == 0)
        printf ("round %d of %d: %d creates, %d requests, %d terminations\n",
                r + 1, ROUNDS, creates, requests, terminations);
    }

  printf ("rounds: %d, creates: %d, requests: %d, terminations: %d\n",
          ROUNDS, creates, requests, terminations);
  ASSERT (creates >= ROUNDS, "not every round made a pager");
  return 0;
}
