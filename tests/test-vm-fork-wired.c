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

/* A new task gets a copy of its parent's memory.  Most of the memory is shared
   until somebody writes to it, but wired memory, and that of some memory
   objects, is copied at once.  If that failed, the kernel tried it again and
   again, and the call which creates the task never returned.  It always failed
   for wired memory which cannot be read, and for a memory object which cannot
   provide a page.  */

#include <syscalls.h>
#include <testlib.h>

#include <mach/mach_types.h>
#include <mach/memory_object.h>
#include <mach/message.h>

#include <gnumach.user.h>
#include <mach.user.h>
#include <mach_host.user.h>
#include <mach_port.user.h>

#define PAGES		4
#define SIZE		(PAGES * vm_page_size)
#define RW		(VM_PROT_READ | VM_PROT_WRITE)

/* The messages of a memory object, from include/mach/memory_object.defs.  */
#define OBJECT_INIT		2200
#define OBJECT_TERMINATE	2201
#define OBJECT_DATA_REQUEST	2203

/* The kernel asks a few times for a page if it is not provided.  */
#define MANY_REQUESTS		100

#define KERNEL_CALL(call) do {                  \
    kern_return_t kr_ = (call);                 \
    ASSERT_RET (kr_, #call);                    \
  } while (0)

static int bad;

static mach_port_t object;
static volatile unsigned int requests;
static volatile boolean_t terminated;

/* Return the data of the next item of a message, and step past it.  */
static void *
next_item (char **cursor)
{
  mach_msg_type_long_t *type = (mach_msg_type_long_t *) *cursor;
  boolean_t long_form = type->msgtl_header.msgt_longform;
  char *data = *cursor + (long_form ? sizeof *type : sizeof type->msgtl_header);
  vm_size_t bytes = long_form ? type->msgtl_size * type->msgtl_number
    : type->msgtl_header.msgt_size * type->msgtl_header.msgt_number;

  *cursor = data + ((bytes / 8 + sizeof (uintptr_t) - 1)
                    & ~(sizeof (uintptr_t) - 1));
  return data;
}

/* The memory manager.  It cannot provide any page.  */
static void
pager (void *arg)
{
  union
  {
    mach_msg_header_t header;
    char space[256];
  } message;
  mach_port_t control;
  vm_offset_t offset;
  char *cursor;

  for (;;)
    {
      KERNEL_CALL (mach_msg (&message.header, MACH_RCV_MSG, 0, sizeof message,
                             object, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL));
      cursor = message.space + sizeof message.header;
      control = *(mach_port_t *) next_item (&cursor);
      switch (message.header.msgh_id)
        {
        case OBJECT_INIT:
          KERNEL_CALL (memory_object_ready (control, FALSE,
                                            MEMORY_OBJECT_COPY_NONE));
          break;

        case OBJECT_DATA_REQUEST:
          offset = *(vm_offset_t *) next_item (&cursor);
          requests++;
          KERNEL_CALL (memory_object_data_error (control, offset, vm_page_size,
                                                 KERN_FAILURE));
          break;

        case OBJECT_TERMINATE:
          terminated = TRUE;
          break;
        }
    }
}

static vm_address_t failing;
static volatile boolean_t forked;

static void
fork_failing (void *arg)
{
  mach_msg_type_number_t count;
  vm_offset_t copy;
  task_t child;

  KERNEL_CALL (task_create (mach_task_self (), TRUE, &child));
  ASSERT (vm_read (child, failing, vm_page_size, &copy, &count)
          == KERN_INVALID_ADDRESS,
          "the child has memory which cannot be copied");
  KERNEL_CALL (task_terminate (child));
  forked = TRUE;
  thread_terminate (mach_thread_self ());
  FAILURE ("thread_terminate");
}

/* The pages of a memory object which has to be copied at once cannot be
   provided.  */
static void
page_fails (void)
{
  unsigned int i;

  KERNEL_CALL (mach_port_allocate (mach_task_self (), MACH_PORT_RIGHT_RECEIVE,
                                   &object));
  KERNEL_CALL (mach_port_insert_right (mach_task_self (), object, object,
                                       MACH_MSG_TYPE_MAKE_SEND));
  test_thread_start (mach_task_self (), pager, 0);
  KERNEL_CALL (vm_map (mach_task_self (), &failing, SIZE, 0, TRUE, object, 0,
                       FALSE, RW, RW, VM_INHERIT_COPY));

  test_thread_start (mach_task_self (), fork_failing, 0);
  while (!forked && requests < MANY_REQUESTS)
    msleep (10);
  if (!forked)
    {
      printf ("the kernel asked %u times for a page to copy it\n", requests);
      bad++;
      return;
    }

  KERNEL_CALL (vm_deallocate (mach_task_self (), failing, SIZE));
  for (i = 0; i < 1000 && !terminated; i++)
    msleep (10);
  if (!terminated)
    {
      printf ("the memory object which could not be copied is still in use\n");
      bad++;
      return;
    }
  printf ("memory which cannot be copied: done\n");
}

static void
check (task_t child, vm_address_t region)
{
  mach_msg_type_number_t count;
  vm_offset_t copy;
  unsigned int i;

  KERNEL_CALL (vm_protect (child, region, SIZE, FALSE, VM_PROT_READ));
  KERNEL_CALL (vm_read (child, region, SIZE, &copy, &count));
  for (i = 0; i < PAGES; i++)
    ASSERT (*(volatile unsigned int *) (copy + i * vm_page_size) == i + 1,
            "a page is wrong in the child");
  KERNEL_CALL (vm_deallocate (mach_task_self (), copy, SIZE));
}

/* The memory is wired and can only be accessed as PROT says.  */
static void
not_readable (const char *name, vm_prot_t prot)
{
  vm_address_t region;
  unsigned int i;
  task_t child;

  KERNEL_CALL (vm_allocate (mach_task_self (), &region, SIZE, TRUE));
  for (i = 0; i < PAGES; i++)
    *(volatile unsigned int *) (region + i * vm_page_size) = i + 1;
  KERNEL_CALL (vm_wire (host_priv (), mach_task_self (), region, SIZE, RW));
  KERNEL_CALL (vm_protect (mach_task_self (), region, SIZE, FALSE, prot));

  printf ("wired memory which can only be %s\n", name);
  KERNEL_CALL (task_create (mach_task_self (), TRUE, &child));
  check (child, region);
  KERNEL_CALL (task_terminate (child));

  KERNEL_CALL (vm_protect (mach_task_self (), region, SIZE, FALSE, RW));
  for (i = 0; i < PAGES; i++)
    ASSERT (*(volatile unsigned int *) (region + i * vm_page_size) == i + 1,
            "a page is wrong in the parent");
  KERNEL_CALL (vm_deallocate (mach_task_self (), region, SIZE));
}

int
main (int argc, char *argv[], int envc, char *envp[])
{
  page_fails ();
  not_readable ("executed", VM_PROT_EXECUTE);
  not_readable ("written", VM_PROT_WRITE);
  ASSERT (bad == 0, "memory went wrong in a new task");
  return 0;
}
