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
 * along with this program ; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.
 */

/* A thread which has a page busy must not wait for the lock of the map.

   A thread which locks memory (vm_wire, mlock) keeps the map of its task
   locked for reading, and waits for each page.  Another thread may have such
   a page busy, because it has just brought it in, and then has to look at the
   map again.  When a third thread wants to change the map meanwhile, nobody
   else gets the lock any more.  So the second thread waits for the third, the
   third for the first, and the first for the page of the second, for ever.

   The main thread is the memory manager here, and does the steps in this
   order: one thread asks for a page, another one locks it in memory, a third
   one changes the map, and only then the page comes.  */

#include <syscalls.h>
#include <testlib.h>

#include <mach/vm_param.h>
#include <mach/mach_types.h>
#include <mach/memory_object.h>
#include <mach/message.h>

#include <gnumach.user.h>
#include <mach.user.h>
#include <mach_host.user.h>
#include <mach_port.user.h>

/* Messages of a memory object, from include/mach/memory_object.defs.  */
#define OBJECT_INIT		2200
#define OBJECT_DATA_REQUEST	2203

/* A page for each round.  */
#define ROUNDS		10
#define CASES		2

#define SECONDS		5

#define KERNEL_CALL(call) do {                  \
    kern_return_t kr_ = (call);                 \
    ASSERT_RET (kr_, #call);                    \
  } while (0)

/* A thread which does the same thing for a page each time it is woken.  */
struct worker
{
  mach_port_t port;
  void (*action) (vm_address_t page);
  volatile vm_address_t page;
  volatile unsigned int asked, done;
};

static mach_port_t object;
static vm_address_t region, source;

/* Return the data of the next item of a message, and step past it.  */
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

/* Take the next message to the memory object, which must be the one with this
   number.  Return the control port, and the offset of a request for data.  */
static mach_port_t
take_message (mach_msg_id_t id, vm_offset_t *offset)
{
  union
  {
    mach_msg_header_t header;
    char space[256];
  } message;
  char *cursor = message.space + sizeof message.header;
  mach_port_t control;

  KERNEL_CALL (mach_msg (&message.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
                         sizeof message, object, SECONDS * 1000,
                         MACH_PORT_NULL));
  if (message.header.msgh_id != id)
    {
      printf ("message %d instead of %d\n", message.header.msgh_id, id);
      FAILURE ("the memory manager got a message which it did not expect");
    }
  control = *(mach_port_t *) next_item (&cursor);
  if (offset != NULL)
    *offset = *(vm_offset_t *) next_item (&cursor);
  return control;
}

static void
work (void *arg)
{
  struct worker *w = arg;
  mach_msg_header_t message;

  for (;;)
    {
      KERNEL_CALL (mach_msg (&message, MACH_RCV_MSG, 0, sizeof message,
                             w->port, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL));
      w->action (w->page);
      w->done++;
    }
}

/* Let the thread go on, and give it the time to do so.  */
static void
wake (struct worker *w, vm_address_t page)
{
  mach_msg_header_t message;

  w->page = page;
  w->asked++;
  message.msgh_bits = MACH_MSGH_BITS (MACH_MSG_TYPE_MAKE_SEND, 0);
  message.msgh_remote_port = w->port;
  message.msgh_local_port = MACH_PORT_NULL;
  message.msgh_id = 0;
  KERNEL_CALL (mach_msg (&message, MACH_SEND_MSG, sizeof message, 0,
                         MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE,
                         MACH_PORT_NULL));
  msleep (50);
}

static void
start (struct worker *w, void (*action) (vm_address_t))
{
  w->action = action;
  KERNEL_CALL (mach_port_allocate (mach_task_self (), MACH_PORT_RIGHT_RECEIVE,
                                   &w->port));
  test_thread_start (mach_task_self (), work, w);
}

static void
read_page (vm_address_t page)
{
  (void) *(volatile char *) page;
}

static void
copy_to_page (vm_address_t page)
{
  KERNEL_CALL (vm_copy (mach_task_self (), source, vm_page_size, page));
}

static void
wire_page (vm_address_t page)
{
  KERNEL_CALL (vm_wire (host_priv (), mach_task_self (), page, vm_page_size,
                        VM_PROT_READ | VM_PROT_WRITE));
}

static void
change_map (vm_address_t page)
{
  vm_address_t address;

  KERNEL_CALL (vm_allocate (mach_task_self (), &address, vm_page_size, TRUE));
  KERNEL_CALL (vm_deallocate (mach_task_self (), address, vm_page_size));
}

static struct worker reader, copier, wirer, changer;

/* Have one thread bring in a page while a second one locks it in memory and a
   third one changes the map.  All of them have to come back.  */
static void
one_round (struct worker *user, vm_offset_t where, const char *failure)
{
  vm_offset_t offset;
  mach_port_t control;
  int i;

  wake (user, region + where);
  control = take_message (OBJECT_DATA_REQUEST, &offset);
  ASSERT (offset == where, "a request for another page");
  wake (&wirer, region + where);
  wake (&changer, 0);

  /* Now the page comes: the kernel fills it with zeros.  */
  KERNEL_CALL (memory_object_data_unavailable (control, offset, vm_page_size));

  for (i = 0; i < SECONDS * 100; i++)
    {
      if (user->done == user->asked && wirer.done == wirer.asked
          && changer.done == changer.asked)
        return;
      msleep (10);
    }
  printf ("%s: %s, the wiring %s, the change of the map %s\n",
          user == &reader ? "read" : "copy",
          user->done == user->asked ? "done" : "waits",
          wirer.done == wirer.asked ? "done" : "waits",
          changer.done == changer.asked ? "done" : "waits");
  FAILURE (failure);
}

int
main (int argc, char *argv[], int envc, char *envp[])
{
  unsigned int i;

  KERNEL_CALL (vm_allocate (mach_task_self (), &source, vm_page_size, TRUE));
  *(volatile char *) source = 1;
  KERNEL_CALL (mach_port_allocate (mach_task_self (), MACH_PORT_RIGHT_RECEIVE,
                                   &object));
  KERNEL_CALL (mach_port_insert_right (mach_task_self (), object, object,
                                       MACH_MSG_TYPE_MAKE_SEND));
  start (&reader, read_page);
  start (&copier, copy_to_page);
  start (&wirer, wire_page);
  start (&changer, change_map);

  KERNEL_CALL (vm_map (mach_task_self (), &region,
                       CASES * ROUNDS * vm_page_size, 0, TRUE, object, 0,
                       FALSE, VM_PROT_READ | VM_PROT_WRITE, VM_PROT_ALL,
                       VM_INHERIT_NONE));
  KERNEL_CALL (memory_object_ready (take_message (OBJECT_INIT, NULL), FALSE,
                                    MEMORY_OBJECT_COPY_NONE));

  for (i = 0; i < ROUNDS; i++)
    one_round (&reader, i * vm_page_size,
               "three threads wait for each other when one reads a page");
  printf ("a page which is read: %u rounds\n", ROUNDS);
  for (; i < 2 * ROUNDS; i++)
    one_round (&copier, i * vm_page_size,
               "three threads wait for each other when one copies to a page");
  printf ("a page which is copied to: %u rounds\n", ROUNDS);

  return 0;
}
