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

/* A copy of shared memory that nobody has touched yet is full of zeros.  Once
   it has been read, the copy has pages of zeros, which nobody has written, so
   the kernel can throw them away and make them again.  That must not be done
   any more when the memory has been written since: the copy would show what
   was written there.

   Here the test makes memory short to have these pages thrown away.  */

#include <syscalls.h>
#include <testlib.h>

#include <mach/machine/vm_param.h>
#include <mach/mach_types.h>
#include <mach/memory_object.h>
#include <mach/message.h>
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

#define KERNEL_CALL(call) do {                  \
    kern_return_t kr_ = (call);                 \
    ASSERT_RET (kr_, #call);                    \
  } while (0)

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

static mach_port_t manager, objects;
static vm_address_t zeros;
static volatile unsigned int stored, fetched, missing;

/* The pages which were stored: the port of their object and their number.  */
#define PAGES_BITS	19
static unsigned long long pages_stored[1 << PAGES_BITS];

/* Look for page NUMBER of OBJECT among them.  */
static unsigned long long *
find_page (mach_port_t object, vm_offset_t number)
{
  unsigned long long key = ((unsigned long long) object << 32) + number + 1;
  unsigned int i = (key * 0x9e3779b97f4a7c15ULL) >> (64 - PAGES_BITS);

  while (pages_stored[i] != 0 && pages_stored[i] != key)
    i = (i + 1) % (1 << PAGES_BITS);
  return &pages_stored[i];
}

/* Be the default memory manager.  Nobody asks for a page again but for those
   of the copy, which are full of zeros.  So remember only which pages were
   stored, and give back zeros for them.  */
static void
be_manager (void *arg)
{
  union
  {
    mach_msg_header_t header;
    char space[256];
  } message;
  mach_port_t port;
  vm_offset_t offset;
  unsigned long long *place;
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
      switch (message.header.msgh_id)
        {
        case OBJECT_CREATE:
          KERNEL_CALL (mach_port_move_member (mach_task_self (), port,
                                              objects));
          continue;
        case OBJECT_DATA_INITIALIZE:
        case OBJECT_DATA_RETURN:
          offset = *(vm_offset_t *) next_item (&cursor);
          place = find_page (message.header.msgh_local_port,
                             offset / vm_page_size);
          *place = (((unsigned long long) message.header.msgh_local_port << 32)
                    + offset / vm_page_size + 1);
          /* This is a trap, as the one below: it needs no port for a reply.  */
          KERNEL_CALL (syscall_vm_deallocate (mach_task_self (),
                                              *(vm_offset_t *)
                                              next_item (&cursor),
                                              vm_page_size));
          stored++;
          break;
        case OBJECT_DATA_REQUEST:
          offset = *(vm_offset_t *) next_item (&cursor);
          if (*find_page (message.header.msgh_local_port,
                          offset / vm_page_size) == 0)
            {
              KERNEL_CALL (memory_object_data_unavailable (port, offset,
                                                           vm_page_size));
              missing++;
              break;
            }
          KERNEL_CALL (memory_object_data_supply (port, offset, zeros,
                                                  vm_page_size, FALSE,
                                                  VM_PROT_NONE, FALSE,
                                                  MACH_PORT_NULL));
          fetched++;
          break;
        }
      KERNEL_CALL (syscall_mach_port_deallocate (mach_task_self (), port));
    }
}

static volatile unsigned int *
page (vm_address_t region, vm_size_t n)
{
  return (volatile unsigned int *) (region + n * vm_page_size);
}

static vm_size_t
count_changed (vm_address_t copy, vm_size_t pages)
{
  vm_size_t i, changed = 0;

  for (i = 0; i < pages; i++)
    changed += *page (copy, i) != 0;
  return changed;
}

int
main (int argc, char *argv[], int envc, char *envp[])
{
  mach_port_t self = mach_task_self (), registered;
  mach_msg_type_number_t count;
  vm_statistics_data_t stats;
  vm_address_t memory, copy, taken;
  vm_size_t pages, more, i, changed;
  task_t other;

  KERNEL_CALL (vm_allocate (self, &zeros, vm_page_size, TRUE));
  KERNEL_CALL (mach_port_allocate (self, MACH_PORT_RIGHT_PORT_SET, &objects));
  KERNEL_CALL (mach_port_allocate (self, MACH_PORT_RIGHT_RECEIVE, &manager));
  KERNEL_CALL (mach_port_move_member (self, manager, objects));
  test_thread_start (self, be_manager, 0);
  KERNEL_CALL (vm_wire_all (host_priv (), self, VM_WIRE_CURRENT));
  registered = manager;
  KERNEL_CALL (vm_set_default_memory_manager (host_priv (), &registered));

  /* Two tasks share a quarter of the memory, and one page more.  */
  KERNEL_CALL (vm_statistics (self, &stats));
  pages = stats.free_count / 4;
  KERNEL_CALL (vm_allocate (self, &memory, (pages + 1) * vm_page_size, TRUE));
  KERNEL_CALL (vm_inherit (self, memory, (pages + 1) * vm_page_size,
                           VM_INHERIT_SHARE));
  KERNEL_CALL (task_create (self, TRUE, &other));

  /* Only the last page has been touched when the copy is made.  Without that
     page the copy would not depend on the memory at all.  */
  *page (memory, pages) = 1;
  KERNEL_CALL (vm_read (other, memory, (pages + 1) * vm_page_size, &copy,
                        &count));
  ASSERT (count_changed (copy, pages) == 0, "new memory is not full of zeros");

  /* What is written now stays in memory.  */
  KERNEL_CALL (vm_wire (host_priv (), self, memory, pages * vm_page_size,
                        VM_PROT_READ | VM_PROT_WRITE));
  for (i = 0; i < pages; i++)
    *page (memory, i) = i + 1;

  /* Use what is free, and as much again as the copy has.  The pages of the
     copy have not been used for the longest time, so they go first.  */
  KERNEL_CALL (vm_statistics (self, &stats));
  more = stats.free_count + pages;
  KERNEL_CALL (vm_allocate (self, &taken, more * vm_page_size, TRUE));
  for (i = 0; i < more; i++)
    *page (taken, i) = 1;
  KERNEL_CALL (vm_deallocate (self, taken, more * vm_page_size));

  changed = count_changed (copy, pages);
  printf ("copy-zero: %u of %u pages of the copy have changed; "
          "%u were stored, %u fetched again, %u never stored\n",
          (unsigned int) changed, (unsigned int) pages, stored, fetched,
          missing);
  ASSERT (changed == 0, "what was written later is in the copy");
  ASSERT (fetched > 0, "no page of the copy was stored");
  return 0;
}
