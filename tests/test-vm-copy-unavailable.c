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
 * You should have received a copy of the GNU General Public License
 * along with the program ; if not, write to the Free Software
 * Foundation, Inc., 59 Temple Place - Suite 330, Boston, MA 02111-1307, USA.
 */

/* When a copy of shared memory has a pager, the kernel asks that one for a
   page first.  If the pager has none, the page of the memory itself is used,
   as nobody has written to it since the copy was made.  But the thread which
   asked for the page has to run before it can see the answer.  What another
   thread writes to the memory until then must not get into the copy.

   Here memory gets short first, so that a page of the copy is stored and the
   copy has a pager.  Later each reader is suspended while it waits for the
   answer.  */

#include <syscalls.h>
#include <testlib.h>

#include <mach/machine/vm_param.h>
#include <mach/mach_types.h>
#include <mach/memory_object.h>
#include <mach/message.h>
#include <mach/thread_info.h>
#include <mach/vm_statistics.h>
#include <mach/vm_wire.h>

#include <gnumach.user.h>
#include <mach.user.h>
#include <mach_host.user.h>
#include <mach_port.user.h>

#define OBJECT_DATA_REQUEST	2203
#define OBJECT_DATA_RETURN	2208
#define OBJECT_CREATE		2250
#define OBJECT_DATA_INITIALIZE	2251

/* The kernel remembers of so many pages of an object whether the pager has
   got them, and asks it only for the pages behind.  */
#define KNOWN_PAGES	8192
#define PAGES		8
#define SIZE		((KNOWN_PAGES + PAGES) * vm_page_size)

#define KERNEL_CALL(call) do {                  \
    kern_return_t kr_ = (call);                 \
    ASSERT_RET (kr_, #call);                    \
  } while (0)

static mach_port_t objects;
static vm_address_t copy;

/* The object of the copy, once the memory manager has it.  */
static volatile mach_port_t copy_object;

/* The page for which the kernel has asked last and which was not there: its
   place, and the port for the answer.  */
static volatile vm_offset_t wanted;
static volatile mach_port_t control;

struct reader
{
  vm_size_t page;
  volatile unsigned int value;
  volatile int done;
};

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

/* Be the default memory manager.  Keep the pages of the copy which are read
   later, and forget all others.  When the kernel asks for a page of the copy
   which is not there, leave the answer to the main thread.  */
static void
be_manager (void *arg)
{
  static vm_offset_t stored[PAGES];
  union
  {
    mach_msg_header_t header;
    char space[256];
  } message;
  mach_port_t port;
  vm_offset_t offset, data;
  vm_size_t n;
  char *cursor;

  /* Whoever takes the pages must not wait for memory.  */
  KERNEL_CALL (thread_wire (host_priv (), mach_thread_self (), TRUE));

  for (;;)
    {
      KERNEL_CALL (mach_msg (&message.header, MACH_RCV_MSG, 0, sizeof message,
                             objects, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL));
      cursor = message.space + sizeof message.header;
      /* The port of a new object, or the control port of one.  */
      port = *(mach_port_t *) next_item (&cursor);
      if (message.header.msgh_id == OBJECT_CREATE)
        {
          KERNEL_CALL (mach_port_move_member (mach_task_self (), port,
                                              objects));
          if (*(vm_size_t *) next_item (&cursor) == SIZE)
            copy_object = port;
          continue;
        }

      offset = *(vm_offset_t *) next_item (&cursor);
      n = offset / vm_page_size - KNOWN_PAGES;
      if (message.header.msgh_local_port != copy_object)
        n = PAGES;
      switch (message.header.msgh_id)
        {
        case OBJECT_DATA_INITIALIZE:
        case OBJECT_DATA_RETURN:
          data = *(vm_offset_t *) next_item (&cursor);
          if (n < PAGES)
            stored[n] = data;
          else
            /* This is a trap: it needs no port for a reply.  */
            KERNEL_CALL (syscall_vm_deallocate (mach_task_self (), data,
                                                vm_page_size));
          break;
        case OBJECT_DATA_REQUEST:
          if (message.header.msgh_local_port != copy_object)
            KERNEL_CALL (memory_object_data_unavailable (port, offset,
                                                         vm_page_size));
          else if (n < PAGES && stored[n] != 0)
            KERNEL_CALL (memory_object_data_supply (port, offset, stored[n],
                                                    vm_page_size, FALSE,
                                                    VM_PROT_NONE, FALSE,
                                                    MACH_PORT_NULL));
          else
            {
              wanted = offset;
              control = port;
            }
          break;
        }
    }
}

static volatile unsigned int *
page (vm_address_t region, vm_size_t n)
{
  return (volatile unsigned int *) (region + n * vm_page_size);
}

static void
read_page (void *arg)
{
  struct reader *reader = arg;

  reader->value = *page (copy, reader->page);
  reader->done = 1;
  thread_terminate (mach_thread_self ());
}

/* Wait until the memory manager has been asked for page N, and THREAD waits
   for the answer.  */
static void
wait_until_faulting (thread_t thread, vm_size_t n)
{
  struct thread_basic_info info;
  mach_msg_type_number_t count;
  int i;

  for (i = 0; i < 1000; i++)
    {
      msleep (10);
      count = THREAD_BASIC_INFO_COUNT;
      KERNEL_CALL (thread_info (thread, THREAD_BASIC_INFO,
                                (thread_info_t) &info, &count));
      if (control != MACH_PORT_NULL && info.run_state == TH_STATE_WAITING)
        {
          ASSERT (wanted == n * vm_page_size, "it was asked for another page");
          return;
        }
    }
  FAILURE ("the memory manager is not asked for the page");
}

/* Use up the memory, so that whatever can be stored is stored.  The kernel
   expects no more use of a page when the next one is written right after it,
   and would evict only such pages.  So go from the last page to the first.  */
static void
use_up_memory (void)
{
  vm_statistics_data_t stats;
  vm_address_t taken;
  vm_size_t pages, i;

  KERNEL_CALL (vm_statistics (mach_task_self (), &stats));
  pages = stats.free_count + stats.free_count / 8;
  KERNEL_CALL (vm_allocate (mach_task_self (), &taken, pages * vm_page_size,
                            TRUE));
  for (i = pages; i > 0; i--)
    *page (taken, i - 1) = 1;
  KERNEL_CALL (vm_deallocate (mach_task_self (), taken, pages * vm_page_size));
}

int
main (int argc, char *argv[], int envc, char *envp[])
{
  static struct reader readers[PAGES];
  mach_port_t self = mach_task_self (), manager, registered;
  mach_msg_type_number_t count;
  vm_address_t memory;
  vm_size_t n;
  unsigned int i, waited, before = 0, after = 0;
  thread_t thread;
  task_t other;

  KERNEL_CALL (mach_port_allocate (self, MACH_PORT_RIGHT_PORT_SET, &objects));
  KERNEL_CALL (mach_port_allocate (self, MACH_PORT_RIGHT_RECEIVE, &manager));
  KERNEL_CALL (mach_port_move_member (self, manager, objects));
  test_thread_start (self, be_manager, 0);
  KERNEL_CALL (vm_wire_all (host_priv (), self, VM_WIRE_CURRENT));
  registered = manager;
  KERNEL_CALL (vm_set_default_memory_manager (host_priv (), &registered));

  /* Two tasks share the memory, which stays there.  There is a copy of it.
     The old first page goes to the copy, and is stored.  */
  KERNEL_CALL (vm_allocate (self, &memory, SIZE, TRUE));
  KERNEL_CALL (vm_inherit (self, memory, SIZE, VM_INHERIT_SHARE));
  KERNEL_CALL (task_create (self, TRUE, &other));
  KERNEL_CALL (vm_wire (host_priv (), self, memory, SIZE,
                        VM_PROT_READ | VM_PROT_WRITE));
  *page (memory, 0) = 1;
  KERNEL_CALL (vm_read (other, memory, SIZE, &copy, &count));
  *page (memory, 0) = 2;
  use_up_memory ();
  ASSERT (copy_object != MACH_PORT_NULL, "no page of the copy was stored");

  for (i = 0; i < PAGES; i++)
    {
      n = KNOWN_PAGES + i;
      readers[i].page = n;
      control = MACH_PORT_NULL;
      thread = test_thread_start (self, read_page, &readers[i]);
      wait_until_faulting (thread, n);
      KERNEL_CALL (thread_suspend (thread));
      KERNEL_CALL (memory_object_data_unavailable (control, wanted,
                                                   vm_page_size));
      *page (memory, n) = 1;
      ASSERT (!readers[i].done, "a suspended thread runs");
      KERNEL_CALL (thread_resume (thread));

      for (waited = 0; waited < 1000 && !readers[i].done; waited++)
        msleep (10);
      ASSERT (readers[i].done, "the reader does not get the page");
      before += readers[i].value != 0;
      after += *page (copy, n) != 0;
    }

  printf ("copy-unavailable: of %u pages of the copy the reader saw %u with "
          "what was written later, and %u have it now\n", PAGES, before, after);
  ASSERT (before == 0 && after == 0, "what was written later is in the copy");
  return 0;
}
