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

/* Deallocating a part of an anonymous region gives its pages back, and
   never takes pages away from anybody who can still see them.  */

#include <syscalls.h>
#include <testlib.h>

#include <mach/machine/vm_param.h>
#include <mach/memory_object.h>
#include <mach/message.h>
#include <mach/processor_info.h>
#include <mach/std_types.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <mach/vm_statistics.h>

#include <gnumach.user.h>
#include <mach4.user.h>
#include <mach.user.h>
#include <mach_host.user.h>
#include <mach_port.user.h>

#define MB (1024UL * 1024UL)
#define RW (VM_PROT_READ | VM_PROT_WRITE)

#ifndef GSYNC_MUTATE
# define GSYNC_TIMED 0x04
# define GSYNC_MUTATE 0x10
#endif

#define KERNEL_CALL(call) do {                  \
    kern_return_t kr_ = (call);                 \
    ASSERT_RET (kr_, #call);                    \
  } while (0)

static natural_t
free_pages (void)
{
  vm_statistics_data_t stats;

  KERNEL_CALL (vm_statistics (mach_task_self (), &stats));
  return stats.free_count;
}

static unsigned long long
now_usec (void)
{
  time_value_t t;

  KERNEL_CALL (host_get_time (mach_host_self (), &t));
  return (unsigned long long) t.seconds * 1000000ULL + t.microseconds;
}

/* A region with a hole on either side, so that it has an object of its
   own.  */
static vm_address_t
allocate (vm_size_t size)
{
  vm_address_t addr = 0;

  KERNEL_CALL (vm_allocate (mach_task_self (), &addr,
                            size + 2 * vm_page_size, TRUE));
  KERNEL_CALL (vm_deallocate (mach_task_self (), addr,
                              size + 2 * vm_page_size));
  addr += vm_page_size;
  KERNEL_CALL (vm_allocate (mach_task_self (), &addr, size, FALSE));
  return addr;
}

static void
deallocate (vm_address_t addr, vm_size_t size)
{
  KERNEL_CALL (vm_deallocate (mach_task_self (), addr, size));
}

/* The first word of every page depends on the page's place in the
   region, so that a page lost (zero filled again) or taken from another
   place shows.  */
static unsigned int
pattern (unsigned int seed, vm_size_t offset)
{
  return seed + (unsigned int) (offset / vm_page_size) * 2 + 1;
}

static void
fill (vm_address_t base, vm_size_t offset, vm_size_t size, unsigned int seed)
{
  vm_size_t o;

  for (o = offset; o < offset + size; o += vm_page_size)
    *(volatile unsigned int *) (base + o) = pattern (seed, o);
}

/* Compare memory at `addr' with the contents that fill() put at `offset'
   in its region.  */
static void
check (vm_address_t addr, vm_size_t offset, vm_size_t size, unsigned int seed,
       const char *what)
{
  vm_size_t o;

  for (o = 0; o < size; o += vm_page_size)
    if (*(volatile unsigned int *) (addr + o) != pattern (seed, offset + o))
      {
        printf ("%s: page %u holds 0x%x, expected 0x%x\n", what,
                (unsigned int) ((offset + o) / vm_page_size),
                *(volatile unsigned int *) (addr + o),
                pattern (seed, offset + o));
        FAILURE (what);
      }
}

/* The same for memory of another task.  */
static void
check_task (task_t task, vm_address_t addr, vm_size_t offset, vm_size_t size,
            unsigned int seed, const char *what)
{
  vm_offset_t data;
  mach_msg_type_number_t count;

  KERNEL_CALL (vm_read (task, addr, size, &data, &count));
  ASSERT (count == size, "short vm_read");
  check (data, offset, size, seed, what);
  deallocate (data, count);
}

/* `before' pages were free, then `size' bytes were deallocated.  A
   quarter of slack covers what else the kernel does meanwhile.  */
static void
expect_freed (natural_t before, vm_size_t size, const char *what)
{
  natural_t after = free_pages ();
  natural_t pages = size / vm_page_size;

  printf ("%s: free pages %u -> %u, deallocated %u\n",
          what, before, after, pages);
  ASSERT (after >= before + pages - pages / 4, what);
}

/* Cost of partial deallocations, printed for comparison and not
   asserted.  */
static void
test_cost (void)
{
  const vm_size_t size = 64 * MB;
  const vm_size_t block = 16 * vm_page_size;
  unsigned long long start, partial, all;
  unsigned int run, n;
  vm_address_t base;
  vm_size_t o;

  for (run = 0; run < 3; run++)
    {
      base = allocate (size);
      fill (base, 0, size, 1);

      start = now_usec ();
      for (o = block, n = 0; o < size; o += 2 * block, n++)
        deallocate (base + o, block);
      partial = now_usec () - start;
      deallocate (base, size);
      all = now_usec () - start;

      printf ("cost: %u unmaps of %u pages took %llu us, "
              "with the rest of the region %llu us\n",
              n, (unsigned int) (block / vm_page_size), partial, all);
    }
}

static void
test_middle_front_back (void)
{
  const vm_size_t part = 16 * MB;
  vm_address_t base = allocate (3 * part);
  natural_t before;

  fill (base, 0, 3 * part, 2);

  before = free_pages ();
  deallocate (base + part, part);
  expect_freed (before, part, "middle");
  check (base, 0, part, 2, "front after the middle");
  check (base + 2 * part, 2 * part, part, 2, "back after the middle");

  before = free_pages ();
  deallocate (base, part);
  expect_freed (before, part, "front");
  check (base + 2 * part, 2 * part, part, 2, "back after the front");

  before = free_pages ();
  deallocate (base + 2 * part, part);
  expect_freed (before, part, "back");
}

/* What a memory allocator does with a block it reuses.  */
static void
test_replace (void)
{
  const vm_size_t chunk = MB / 2;
  const unsigned int chunks = 64;
  vm_address_t base = allocate (chunks * chunk);
  natural_t before, after;
  unsigned int round, i;

  fill (base, 0, chunks * chunk, 3);
  before = free_pages ();

  for (round = 0; round < 3; round++)
    for (i = 1; i < chunks - 1; i += 2)
      {
        vm_address_t addr = base + i * chunk;

        deallocate (addr, chunk);
        KERNEL_CALL (vm_allocate (mach_task_self (), &addr, chunk, FALSE));
        ASSERT (addr == base + i * chunk, "allocated elsewhere");
        fill (base, i * chunk, chunk, 3 + round);
      }

  after = free_pages ();
  printf ("replace: free pages %u -> %u\n", before, after);
  ASSERT (after + 4 * MB / vm_page_size >= before,
          "replaced blocks keep their old pages");
  for (i = 0; i < chunks; i += 2)
    check (base + i * chunk, i * chunk, chunk, 3, "block never replaced");
  for (i = 1; i < chunks - 1; i += 2)
    check (base + i * chunk, i * chunk, chunk, 5, "replaced block");

  deallocate (base, chunks * chunk);
}

/* The child shares the pages through a copy until either side writes.  */
static void
test_copied_to_child (void)
{
  const vm_size_t part = 4 * MB;
  vm_address_t base = allocate (3 * part);
  task_t child;

  fill (base, 0, 3 * part, 4);
  KERNEL_CALL (task_create (mach_task_self (), TRUE, &child));

  deallocate (base + part, part);
  check_task (child, base, 0, 3 * part, 4, "child of a copied region");
  check (base, 0, part, 4, "parent front");
  check (base + 2 * part, 2 * part, part, 4, "parent back");

  KERNEL_CALL (task_terminate (child));
  deallocate (base, 3 * part);
}

/* The parent wrote after the copy, so its pages are in an object of its
   own, above the one that both see.  */
static void
test_written_after_copy (void)
{
  const vm_size_t part = 8 * MB;
  vm_address_t base = allocate (3 * part);
  natural_t before;
  task_t child;

  fill (base, 0, 3 * part, 5);
  KERNEL_CALL (task_create (mach_task_self (), TRUE, &child));
  fill (base, 0, 3 * part, 6);

  before = free_pages ();
  deallocate (base + part, part);
  expect_freed (before, part, "middle of a written copy");
  check_task (child, base, 0, 3 * part, 5, "child of a written region");
  check (base, 0, part, 6, "parent front");
  check (base + 2 * part, 2 * part, part, 6, "parent back");

  KERNEL_CALL (task_terminate (child));
  deallocate (base, 3 * part);
}

static void
test_shared_with_child (void)
{
  const vm_size_t part = 4 * MB;
  vm_address_t base = allocate (3 * part);
  task_t child;

  fill (base, 0, 3 * part, 7);
  KERNEL_CALL (vm_inherit (mach_task_self (), base, 3 * part,
                           VM_INHERIT_SHARE));
  KERNEL_CALL (task_create (mach_task_self (), TRUE, &child));

  deallocate (base + part, part);
  check_task (child, base, 0, 3 * part, 7, "child sharing the region");

  KERNEL_CALL (vm_deallocate (child, base + 2 * part, part));
  check (base, 0, part, 7, "parent front");
  check (base + 2 * part, 2 * part, part, 7, "parent back");
  check_task (child, base, 0, 2 * part, 7, "child front and middle");

  KERNEL_CALL (task_terminate (child));
  deallocate (base, 3 * part);
}

static void
check_zero (vm_address_t addr, vm_size_t size, const char *what)
{
  vm_size_t o;

  for (o = 0; o < size; o += vm_page_size)
    if (*(volatile unsigned int *) (addr + o) != 0)
      {
        printf ("%s: page %u holds 0x%x\n", what,
                (unsigned int) (o / vm_page_size),
                *(volatile unsigned int *) (addr + o));
        FAILURE (what);
      }
}

static void
allocate_again (vm_address_t addr, vm_size_t size)
{
  vm_address_t where = addr;

  KERNEL_CALL (vm_allocate (mach_task_self (), &where, size, FALSE));
  ASSERT (where == addr, "allocated elsewhere");
}

/* A deallocated part allocated again reads as zero, in the middle of a
   region and at its end.  */
static void
test_hole_reused (void)
{
  const vm_size_t part = 4 * MB;
  vm_address_t base = allocate (3 * part);

  fill (base, 0, 3 * part, 14);
  deallocate (base + part, part);
  allocate_again (base + part, part);
  check_zero (base + part, part, "hole in the middle");
  check (base, 0, part, 14, "before the hole");
  check (base + 2 * part, 2 * part, part, 14, "after the hole");

  deallocate (base + 2 * part, part);
  allocate_again (base + 2 * part, part);
  check_zero (base + 2 * part, part, "hole at the end");
  check (base, 0, part, 14, "before the end");

  deallocate (base, 3 * part);
}

/* The same after a fork and the exit of the child, when the pages of the
   parent are spread over an object and the object below it, and one more
   write merges the two.  With a grandchild, the object below stays.  */
static void
test_hole_after_fork (boolean_t grandchild)
{
  const vm_size_t part = 4 * MB;
  vm_address_t base = allocate (3 * part);
  task_t child, grand = MACH_PORT_NULL;
  vm_size_t o;

  fill (base, 0, 3 * part, 15);
  KERNEL_CALL (task_create (mach_task_self (), TRUE, &child));
  if (grandchild)
    KERNEL_CALL (task_create (child, TRUE, &grand));

  /* Write every fourth page, then lose the child.  */
  for (o = 0; o < 3 * part; o += 4 * vm_page_size)
    fill (base, o, vm_page_size, 16);
  KERNEL_CALL (task_terminate (child));

  deallocate (base + part, part);
  /* A first write to another page merges what can be merged.  */
  fill (base, vm_page_size, vm_page_size, 16);
  allocate_again (base + part, part);
  check_zero (base + part, part, "hole after a fork");

  for (o = 0; o < 3 * part; o += vm_page_size)
    if (o < part || o >= 2 * part)
      check (base + o, o, vm_page_size,
             o % (4 * vm_page_size) == 0 || o == vm_page_size ? 16 : 15,
             "neighbour of the hole after a fork");
  if (grandchild)
    {
      check_task (grand, base, 0, 3 * part, 15, "grandchild");
      KERNEL_CALL (task_terminate (grand));
    }

  deallocate (base, 3 * part);
}

/* One region whose middle is shared with a child, the rest copied.  */
static void
test_mixed_inheritance (void)
{
  const vm_size_t part = 4 * MB;
  vm_address_t base = allocate (3 * part);
  task_t child;
  unsigned int i;

  fill (base, 0, 3 * part, 17);
  KERNEL_CALL (vm_inherit (mach_task_self (), base + part, part,
                           VM_INHERIT_SHARE));
  KERNEL_CALL (task_create (mach_task_self (), TRUE, &child));

  for (i = 0; i < 3; i++)
    deallocate (base + i * part + part / 4, part / 4);
  check_task (child, base, 0, 3 * part, 17, "child of mixed inheritance");
  for (i = 0; i < 3; i++)
    {
      check (base + i * part, i * part, part / 4, 17, "kept start");
      check (base + i * part + part / 2, i * part + part / 2, part / 2, 17,
             "kept end");
    }

  KERNEL_CALL (task_terminate (child));
  for (i = 0; i < 3; i++)
    {
      deallocate (base + i * part, part / 4);
      deallocate (base + i * part + part / 2, part / 2);
    }
}

/* Pages which a deallocation has to keep must not show up when the range
   is allocated again and the old entry grows over it.  */
static void
test_kept_pages_unseen (void)
{
  const vm_size_t part = 4 * MB;
  vm_address_t base = allocate (3 * part);
  vm_offset_t data;
  mach_msg_type_number_t count;

  fill (base, 0, 3 * part, 18);
  /* The copy clears the mark for good, so both ends keep their pages.  */
  KERNEL_CALL (vm_read (mach_task_self (), base, 3 * part, &data, &count));
  deallocate (data, count);
  deallocate (base + 2 * part, part);
  deallocate (base, part);

  allocate_again (base + 2 * part, part);       /* grows the entry upwards */
  allocate_again (base, part);                  /* and downwards */
  check_zero (base + 2 * part, part, "kept pages at the end");
  check_zero (base, part, "kept pages at the start");
  check (base + part, part, part, 18, "middle");
  deallocate (base, 3 * part);
}

/* The same when a collapse puts pages of the object below into the hole.  */
static void
test_collapse_fills_hole (void)
{
  const vm_size_t part = 4 * MB;
  vm_address_t base = allocate (3 * part);
  task_t child;

  fill (base, 0, 3 * part, 19);
  KERNEL_CALL (task_create (mach_task_self (), TRUE, &child));
  fill (base, 0, vm_page_size, 20);     /* a new object with one page */
  deallocate (base + 2 * part, part);
  KERNEL_CALL (task_terminate (child));

  allocate_again (base + 2 * part, part);
  check_zero (base + 2 * part, part, "hole filled by a collapse");
  check (base, 0, vm_page_size, 20, "page written after the fork");
  check (base + vm_page_size, vm_page_size, 2 * part - vm_page_size, 19,
         "pages from before the fork");
  deallocate (base, 3 * part);
}

/* Copies of a region made with vm_read and vm_copy.  */
static void
test_read_and_copy (void)
{
  const vm_size_t part = 4 * MB;
  vm_address_t base = allocate (3 * part);
  vm_address_t other = allocate (3 * part);
  vm_offset_t data;
  mach_msg_type_number_t count;

  fill (base, 0, 3 * part, 8);
  KERNEL_CALL (vm_read (mach_task_self (), base, 3 * part, &data, &count));
  KERNEL_CALL (vm_copy (mach_task_self (), base, 3 * part, other));

  deallocate (base + part, part);
  check (data, 0, 3 * part, 8, "vm_read copy");
  check (other, 0, 3 * part, 8, "vm_copy copy");
  check (base, 0, part, 8, "source front");
  check (base + 2 * part, 2 * part, part, 8, "source back");

  deallocate (data + part, part);
  deallocate (other + part, part);
  check (data + 2 * part, 2 * part, part, 8, "rest of the vm_read copy");
  check (other, 0, part, 8, "rest of the vm_copy copy");

  deallocate (data, count);
  deallocate (other, 3 * part);
  deallocate (base, 3 * part);
}

struct ool_message
{
  mach_msg_header_t header;
  mach_msg_type_long_t type;
  vm_address_t data;
};

/* Send [addr, addr + size) to ourselves out of line and return where it
   arrived.  */
static vm_address_t
through_message (mach_port_t port, vm_address_t addr, vm_size_t size,
                 boolean_t move)
{
  struct ool_message message;
  union
  {
    struct ool_message message;
    char space[256];
  } received;

  memset (&message, 0, sizeof message);
  message.header.msgh_bits
    = MACH_MSGH_BITS (MACH_MSG_TYPE_MAKE_SEND, 0) | MACH_MSGH_BITS_COMPLEX;
  message.header.msgh_size = sizeof message;
  message.header.msgh_remote_port = port;
  message.type.msgtl_header.msgt_longform = TRUE;
  message.type.msgtl_header.msgt_inline = FALSE;
  message.type.msgtl_header.msgt_deallocate = move;
  message.type.msgtl_name = MACH_MSG_TYPE_CHAR;
  message.type.msgtl_size = 8;
  message.type.msgtl_number = size;
  message.data = addr;

  KERNEL_CALL (mach_msg (&message.header, MACH_SEND_MSG, sizeof message, 0,
                         MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE,
                         MACH_PORT_NULL));
  KERNEL_CALL (mach_msg (&received.message.header, MACH_RCV_MSG, 0,
                         sizeof received, port, MACH_MSG_TIMEOUT_NONE,
                         MACH_PORT_NULL));
  return received.message.data;
}

static void
test_out_of_line (void)
{
  const vm_size_t part = 4 * MB;
  vm_address_t base = allocate (3 * part);
  vm_address_t other = allocate (3 * part);
  vm_address_t copied, moved;
  mach_port_t port;

  KERNEL_CALL (mach_port_allocate (mach_task_self (),
                                   MACH_PORT_RIGHT_RECEIVE, &port));
  fill (base, 0, 3 * part, 9);
  copied = through_message (port, base, 3 * part, FALSE);
  deallocate (base + part, part);
  check (copied, 0, 3 * part, 9, "out of line copy");

  /* The kernel moves the object to the message and deletes the
     source.  */
  fill (other, 0, 3 * part, 13);
  moved = through_message (port, other + part, part, TRUE);
  check (moved, part, part, 13, "moved out of line");
  check (other, 0, part, 13, "front after the move");
  check (other + 2 * part, 2 * part, part, 13, "back after the move");

  /* Deallocate a part on each side of the move.  */
  deallocate (moved + part / 4, part / 2);
  deallocate (other + part / 4, part / 2);
  check (moved, part, part / 4, 13, "start of the moved piece");
  check (moved + 3 * part / 4, part + 3 * part / 4, part / 4, 13,
         "end of the moved piece");
  check (other, 0, part / 4, 13, "start of the source");
  check (other + 3 * part / 4, 3 * part / 4, part / 4, 13,
         "rest of the source");

  deallocate (moved, part);
  deallocate (copied, 3 * part);
  deallocate (other, 3 * part);
  deallocate (base, 3 * part);
  KERNEL_CALL (mach_port_mod_refs (mach_task_self (), port,
                                   MACH_PORT_RIGHT_RECEIVE, -1));
}

/* A large message with a part of the region makes a copy of it, as each
   large write of a program does.  When the receiver has dropped it, the
   region gives its pages back as before.  With WRITTEN, the part is written
   after it was sent.  */
static void
test_copy_gone (boolean_t written)
{
  const vm_size_t part = 8 * MB;
  vm_address_t base = allocate (4 * part);
  vm_address_t copied;
  natural_t before;
  mach_port_t port;

  KERNEL_CALL (mach_port_allocate (mach_task_self (),
                                   MACH_PORT_RIGHT_RECEIVE, &port));
  fill (base, 0, 4 * part, 21);
  copied = through_message (port, base + part, part / 2, FALSE);
  check (copied, part, part / 2, 21, "part of a region in a message");
  if (written)
    fill (base, part, part / 2, 22);

  /* While the copy is there, it keeps what it needs.  */
  deallocate (base + part + part / 4, part / 8);
  check (copied, part, part / 2, 21, "message after a part was unmapped");
  deallocate (copied, part / 2);

  before = free_pages ();
  deallocate (base + 2 * part, part);
  expect_freed (before, part, written ? "after a message, written since"
				      : "after a message");
  check (base, 0, part, 21, "before the sent part");
  check (base + part, part, part / 4, written ? 22 : 21, "sent part");
  check (base + 3 * part, 3 * part, part, 21, "after the sent part");

  deallocate (base, 4 * part);
  KERNEL_CALL (mach_port_mod_refs (mach_task_self (), port,
                                   MACH_PORT_RIGHT_RECEIVE, -1));
}

/* A buffer is sent, and every second page of it is written again while the
   copy is there.  The old pages stay behind the new ones then.  When the buffer
   is deallocated, both have to go.  */
static void
test_old_pages (void)
{
  const vm_size_t part = 8 * MB;
  vm_address_t base = allocate (3 * part);
  vm_address_t copied;
  vm_size_t o;
  natural_t before;
  mach_port_t port;

  KERNEL_CALL (mach_port_allocate (mach_task_self (),
                                   MACH_PORT_RIGHT_RECEIVE, &port));
  fill (base, 0, 3 * part, 26);
  copied = through_message (port, base + part, part, FALSE);
  for (o = part; o < 2 * part; o += 2 * vm_page_size)
    fill (base, o, vm_page_size, 27);
  check (copied, part, part, 26, "sent buffer");
  deallocate (copied, part);

  before = free_pages ();
  deallocate (base + part, part);
  expect_freed (before, part + part / 2, "buffer with old pages");
  check (base, 0, part, 26, "before the buffer");
  check (base + 2 * part, 2 * part, part, 26, "after the buffer");

  deallocate (base, 3 * part);
  KERNEL_CALL (mach_port_mod_refs (mach_task_self (), port,
                                   MACH_PORT_RIGHT_RECEIVE, -1));
}

/* A child gets a copy of all memory, and most children are gone soon.  With
   WRITTEN, the parent writes every second page while the child is there, so
   its pages are in two objects.  */
static void
test_child_gone (boolean_t written)
{
  const vm_size_t part = 8 * MB;
  vm_address_t base = allocate (3 * part);
  natural_t before;
  task_t child;
  vm_size_t o;

  fill (base, 0, 3 * part, 23);
  KERNEL_CALL (task_create (mach_task_self (), TRUE, &child));
  if (written)
    for (o = 0; o < 3 * part; o += 2 * vm_page_size)
      fill (base, o, vm_page_size, 24);
  KERNEL_CALL (task_terminate (child));
  KERNEL_CALL (mach_port_deallocate (mach_task_self (), child));
  msleep (100);

  before = free_pages ();
  deallocate (base + part, part);
  expect_freed (before, part, written ? "after a child, written since"
				      : "after a child");
  for (o = 0; o < 3 * part; o += vm_page_size)
    if (o < part || o >= 2 * part)
      check (base + o, o, vm_page_size,
             written && o % (2 * vm_page_size) == 0 ? 24 : 23,
             "rest after a child");

  deallocate (base, 3 * part);
}

/* A region in many pieces, most of them deallocated one by one after a copy
   of the region was there.  */
static void
test_many_pieces (void)
{
  const vm_size_t size = 16 * MB, piece = 16 * vm_page_size;
  vm_address_t base = allocate (size);
  natural_t before;
  task_t child;
  vm_size_t o;

  fill (base, 0, size, 25);
  for (o = 0; o < size; o += 2 * piece)
    KERNEL_CALL (vm_protect (mach_task_self (), base + o, piece, FALSE,
                             VM_PROT_READ));
  KERNEL_CALL (task_create (mach_task_self (), TRUE, &child));
  KERNEL_CALL (task_terminate (child));
  KERNEL_CALL (mach_port_deallocate (mach_task_self (), child));
  msleep (100);

  before = free_pages ();
  for (o = piece; o < size; o += piece)
    deallocate (base + o, piece);
  expect_freed (before, size - piece, "many pieces after a child");
  check (base, 0, piece, 25, "first of many pieces");
  deallocate (base, piece);
}

/* A memory manager that provides zero filled pages, so that one memory
   object can be mapped twice.  */

#define PAGER_INIT              2200
#define PAGER_DATA_REQUEST      2203

static mach_port_t pager_port;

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

static void
pager (void *arg)
{
  union
  {
    mach_msg_header_t header;
    char space[256];
  } message;

  for (;;)
    {
      char *cursor = message.space + sizeof message.header;
      mach_port_t control;

      KERNEL_CALL (mach_msg (&message.header, MACH_RCV_MSG, 0, sizeof message,
                             pager_port, MACH_MSG_TIMEOUT_NONE,
                             MACH_PORT_NULL));
      if (message.header.msgh_id == PAGER_INIT)
        {
          control = *(mach_port_t *) next_item (&cursor);
          KERNEL_CALL (memory_object_ready (control, FALSE,
                                            MEMORY_OBJECT_COPY_DELAY));
        }
      else if (message.header.msgh_id == PAGER_DATA_REQUEST)
        {
          vm_offset_t offset;
          vm_size_t length;
          vm_address_t data = 0;

          control = *(mach_port_t *) next_item (&cursor);
          offset = *(vm_offset_t *) next_item (&cursor);
          length = *(vm_size_t *) next_item (&cursor);
          KERNEL_CALL (vm_allocate (mach_task_self (), &data, length, TRUE));
          KERNEL_CALL (memory_object_data_supply (control, offset, data,
                                                  length, TRUE, VM_PROT_NONE,
                                                  FALSE, MACH_PORT_NULL));
        }
    }
}

static void
test_object_mapped_twice (void)
{
  const vm_size_t part = 256 * 1024;
  vm_address_t first = 0, second = 0;

  KERNEL_CALL (mach_port_allocate (mach_task_self (),
                                   MACH_PORT_RIGHT_RECEIVE, &pager_port));
  KERNEL_CALL (mach_port_insert_right (mach_task_self (), pager_port,
                                       pager_port, MACH_MSG_TYPE_MAKE_SEND));
  test_thread_start (mach_task_self (), pager, NULL);

  KERNEL_CALL (vm_map (mach_task_self (), &first, 3 * part, 0, TRUE,
                       pager_port, 0, FALSE, RW, RW, VM_INHERIT_NONE));
  KERNEL_CALL (vm_map (mach_task_self (), &second, 3 * part, 0, TRUE,
                       pager_port, 0, FALSE, RW, RW, VM_INHERIT_NONE));

  /* The pages are dirty, and the memory manager never sees them: were
     they dropped, it would supply zeros.  */
  fill (first, 0, 3 * part, 10);
  check (second, 0, 3 * part, 10, "second mapping");

  deallocate (first + part, part);
  check (second, 0, 3 * part, 10, "second mapping after the middle");
  deallocate (second, part);
  check (first, 0, part, 10, "first mapping after the second");
  check (second + part, part, 2 * part, 10, "rest of the second mapping");
}

static void
test_wired (void)
{
  const vm_size_t part = 8 * MB;
  vm_address_t base = allocate (3 * part);
  natural_t before;

  KERNEL_CALL (vm_wire (host_priv (), mach_task_self (), base, 3 * part, RW));
  fill (base, 0, 3 * part, 11);

  before = free_pages ();
  deallocate (base + part, part);
  expect_freed (before, part, "middle of a wired region");
  check (base, 0, part, 11, "wired front");
  check (base + 2 * part, 2 * part, part, 11, "wired back");

  deallocate (base, 3 * part);
}

/* Waking and waiting on a word of another task maps its page into the
   kernel for a moment.  */
static void
test_remote_gsync (void)
{
  const vm_size_t size = 4 * vm_page_size;
  vm_address_t addr = 0;
  vm_offset_t data;
  mach_msg_type_number_t count;
  task_t child;
  kern_return_t kr;
  vm_size_t o;

  KERNEL_CALL (task_create (mach_task_self (), FALSE, &child));
  KERNEL_CALL (vm_allocate (child, &addr, size, TRUE));

  for (o = 0; o < size; o += vm_page_size)
    {
      /* Nobody waits, so the only effect is the store.  gsync_wake has
         no reply: what comes back is the result of sending it.  */
      kr = gsync_wake (child, addr + o, 0x5a5a, GSYNC_MUTATE);
      ASSERT_RET (kr, "gsync_wake");
    }
  for (o = 0; o < size; o += vm_page_size)
    {
      /* The word holds another value, so this returns at once.  */
      kr = gsync_wait (child, addr + o, 0, 0, 100, GSYNC_TIMED);
      ASSERT (kr == KERN_INVALID_ARGUMENT, "wait on another value");
    }

  KERNEL_CALL (vm_read (child, addr, size, &data, &count));
  for (o = 0; o < size; o += vm_page_size)
    ASSERT (*(unsigned int *) (data + o) == 0x5a5a,
            "value stored in another task");

  deallocate (data, count);
  KERNEL_CALL (task_terminate (child));
}

/* Check that every word in [addr, addr + size) is zero.  */
static void
check_all_zero_words (vm_address_t addr, vm_size_t size, const char *what)
{
  vm_size_t o;

  for (o = 0; o < size; o += sizeof (unsigned int))
    if (*(volatile unsigned int *) (addr + o) != 0)
      {
        printf ("%s: word at offset %u holds 0x%x, expected 0\n",
                what, (unsigned int) o,
                *(volatile unsigned int *) (addr + o));
        FAILURE (what);
      }
}

#define RACE_SENTINEL 0x13579bdfu

/* Every word is either zero (from vm_copy) or what the writer stores.  */
static void
check_zero_or_sentinel (vm_address_t addr, vm_size_t size, const char *what)
{
  vm_size_t o;

  for (o = 0; o < size; o += sizeof (unsigned int))
    {
      unsigned int v = *(volatile unsigned int *) (addr + o);

      if (v != 0 && v != RACE_SENTINEL)
        {
          printf ("%s: word at offset %u holds 0x%x\n",
                  what, (unsigned int) o, v);
          FAILURE (what);
        }
    }
}

static void
move_to_other_processor (thread_t thread)
{
  processor_set_name_array_t psets = 0;
  mach_msg_type_number_t npsets = 0, i;
  mach_port_t assigned = MACH_PORT_NULL;

  KERNEL_CALL (task_get_assignment (mach_task_self (), &assigned));
  KERNEL_CALL (host_processor_sets (mach_host_self (), &psets, &npsets));
  for (i = 0; i < npsets; i++)
    {
      mach_port_t control = MACH_PORT_NULL;

      if (psets[i] == assigned)
        continue;
      KERNEL_CALL (host_processor_set_priv (host_priv (), psets[i],
                                            &control));
      KERNEL_CALL (thread_assign (thread, control));
      return;
    }
}

static void
test_copy_release_middle (void)
{
  const vm_size_t part = 16 * MB;
  vm_address_t base = allocate (3 * part);
  vm_address_t src = allocate (part);
  natural_t before;

  fill (base, 0, 3 * part, 21);

  before = free_pages ();
  KERNEL_CALL (vm_copy (mach_task_self (), src, part, base + part));
  expect_freed (before, part, "vm_copy middle");
  check (base, 0, part, 21, "vm_copy front");
  check_all_zero_words (base + part, part, "vm_copy middle");
  check (base + 2 * part, 2 * part, part, 21, "vm_copy back");

  /* Writing the destination must not put anything into the source: the
     copy of untouched memory must not be copy on write.  */
  fill (base + part, 0, part, 22);
  check_all_zero_words (src, part, "untouched source after writing dest");
  check (base + part, 0, part, 22, "dest after writing dest");

  /* Reading the source afterwards still gives zeros only.  */
  check_zero (src, part, "source after reading it");

  deallocate (src, part);
  deallocate (base, 3 * part);
}

/* A thread on another processor writes new memory again and again, and
   vm_copy replaces that memory, in most rounds while the writer is still
   getting its pages.  What vm_copy gives back serves as new memory at once:
   if the writer still reached such a page, its words would appear there.  */
#define COPY_RACE_ROUNDS 40

static volatile unsigned int copy_race_round;	/* begun */
static volatile unsigned int copy_race_over;	/* the writer may stop */
static volatile unsigned int copy_race_left;	/* the writer has stopped */
static vm_address_t copy_race_addr;
static vm_size_t copy_race_size;

static void
copy_race_writer (void *arg)
{
  unsigned int round;
  vm_size_t o;

  (void) arg;
  for (round = 1; round <= COPY_RACE_ROUNDS; round++)
    {
      while (__atomic_load_n (&copy_race_round, __ATOMIC_ACQUIRE) < round)
        ;
      do
        for (o = 0; o < copy_race_size; o += sizeof (unsigned int))
          *(volatile unsigned int *) (copy_race_addr + o) = RACE_SENTINEL;
      while (__atomic_load_n (&copy_race_over, __ATOMIC_ACQUIRE) < round);
      __atomic_store_n (&copy_race_left, round, __ATOMIC_RELEASE);
    }
  thread_terminate (mach_thread_self ());
}

static void
test_copy_release_concurrent (void)
{
  host_basic_info_data_t info;
  mach_msg_type_number_t count = HOST_BASIC_INFO_COUNT;
  const vm_size_t part = 4 * MB;
  vm_address_t base, probe, src = allocate (part);
  unsigned int round;

  KERNEL_CALL (host_info (mach_host_self (), HOST_BASIC_INFO,
                          (host_info_t) &info, &count));
  if (info.avail_cpus < 2)
    {
      printf ("SKIPPED: vm_copy race needs two processors\n");
      deallocate (src, part);
      return;
    }

  copy_race_size = part;
  move_to_other_processor (test_thread_start (mach_task_self (),
                                              copy_race_writer, NULL));

  for (round = 1; round <= COPY_RACE_ROUNDS; round++)
    {
      volatile unsigned int delay;

      base = allocate (3 * part);
      fill (base, 0, part, 23);
      fill (base, 2 * part, part, 23);

      copy_race_addr = base + part;
      __atomic_store_n (&copy_race_round, round, __ATOMIC_RELEASE);
      for (delay = round * 40000; delay > 0; delay--)
        ;
      KERNEL_CALL (vm_copy (mach_task_self (), src, part, base + part));

      probe = allocate (part);
      check_all_zero_words (probe, part, "new memory after vm_copy");
      check_all_zero_words (probe, part, "the same memory a little later");
      deallocate (probe, part);

      __atomic_store_n (&copy_race_over, round, __ATOMIC_RELEASE);
      while (__atomic_load_n (&copy_race_left, __ATOMIC_ACQUIRE) < round)
        ;
      check_zero_or_sentinel (base + part, part, "middle after the race");
      check (base, 0, part, 23, "front after the race");
      check (base + 2 * part, 2 * part, part, 23, "back after the race");
      deallocate (base, 3 * part);
    }

  check_all_zero_words (src, part, "source still untouched after the race");
  printf ("vm_copy race: %u rounds\n", COPY_RACE_ROUNDS);
  deallocate (src, part);
}

/* A second reference to the old object from another range of this task:
   replacing part of one range must not release pages the other range uses.  */
static void
test_copy_release_second_ref (void)
{
  const vm_size_t part = 16 * MB;
  vm_address_t base = allocate (3 * part);
  vm_address_t other = allocate (part);
  vm_address_t src = allocate (part);
  natural_t before, after;

  fill (base, 0, 3 * part, 31);
  KERNEL_CALL (vm_copy (mach_task_self (), base + part, part, other));
  before = free_pages ();

  KERNEL_CALL (vm_copy (mach_task_self (), src, part, base + part));
  after = free_pages ();

  printf ("vm_copy with second reference: free pages %u -> %u (middle %u pages)\n",
          before, after, (unsigned int) (part / vm_page_size));
  ASSERT (after < before + (part / vm_page_size) / 2,
          "pages still used by the second range were not released");
  check (other, part, part, 31, "other range keeps its pages");
  check_all_zero_words (base + part, part, "replaced middle reads zero");
  check (base, 0, part, 31, "front keeps its pages");
  check (base + 2 * part, 2 * part, part, 31, "back keeps its pages");

  deallocate (src, part);
  deallocate (other, part);
  deallocate (base, 3 * part);
}

static boolean_t
region_has_name (vm_address_t addr)
{
  vm_address_t start = addr;
  vm_size_t size = 0;
  vm_prot_t prot = 0, max_prot = 0;
  vm_inherit_t inh = 0;
  boolean_t shared = FALSE;
  mach_port_t obj = MACH_PORT_NULL;
  vm_offset_t offset = 0;

  KERNEL_CALL (vm_region (mach_task_self (), &start, &size, &prot, &max_prot,
                          &inh, &shared, &obj, &offset));
  ASSERT (start <= addr && addr < start + size, "vm_region covers address");
  if (obj != MACH_PORT_NULL)
    {
      KERNEL_CALL (mach_port_deallocate (mach_task_self (), obj));
      return TRUE;
    }
  return FALSE;
}

/* Anonymous memory has no object name in vm_region, whether or not it
   has been given a default pager.  */
static void
test_anonymous_has_no_name (void)
{
  const vm_size_t size = 2 * MB;
  vm_address_t base = allocate (size);
  mach_port_t proxy = MACH_PORT_NULL, manager;
  vm_offset_t o;

  /* The kernel waits for a default memory manager before it makes a pager.
     Its messages can wait, the test never needs an answer.  */
  KERNEL_CALL (mach_port_allocate (mach_task_self (),
                                   MACH_PORT_RIGHT_RECEIVE, &manager));
  KERNEL_CALL (vm_set_default_memory_manager (host_priv (), &manager));

  fill (base, 0, size, 30);
  ASSERT (!region_has_name (base), "anonymous memory before pager");

  /* Creating a region proxy makes the kernel attach a default pager to
     this anonymous object, without touching its contents.  */
  KERNEL_CALL (vm_region_create_proxy (mach_task_self (), base, RW, size,
                                       &proxy));
  KERNEL_CALL (mach_port_deallocate (mach_task_self (), proxy));

  for (o = 0; o < size; o += vm_page_size)
    ASSERT (*(volatile unsigned int *) (base + o) == pattern (30, o),
            "contents unchanged by proxy");
  ASSERT (!region_has_name (base), "anonymous memory with default pager");

  deallocate (base, size);
}

int
main (int argc, char *argv[], int envc, char *envp[])
{
  test_copy_release_middle ();
  test_copy_release_concurrent ();
  test_copy_release_second_ref ();
  test_anonymous_has_no_name ();
  test_cost ();
  test_copied_to_child ();
  test_shared_with_child ();
  test_hole_reused ();
  test_hole_after_fork (FALSE);
  test_hole_after_fork (TRUE);
  test_mixed_inheritance ();
  test_kept_pages_unseen ();
  test_collapse_fills_hole ();
  test_read_and_copy ();
  test_out_of_line ();
  test_object_mapped_twice ();
  test_remote_gsync ();
  /* The tests below fail when partial deallocation keeps pages.  */
  test_middle_front_back ();
  test_replace ();
  test_written_after_copy ();
  test_wired ();
  test_copy_gone (FALSE);
  test_copy_gone (TRUE);
  test_old_pages ();
  test_child_gone (FALSE);
  test_child_gone (TRUE);
  test_many_pieces ();
  return 0;
}
