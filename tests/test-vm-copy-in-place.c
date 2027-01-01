/*
 *  Copyright (C) 2027 Free Software Foundation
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
 * along with this program ; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.
 */

/* A copy of memory shares its pages with the original until one of the two is
   written.  A program which sends a buffer in a message, and then fills it
   again, writes to such pages.  They must be copied while somebody still has
   the copy.  Once it is gone, as after each write to a file, they can be
   written in place, and no new pages are needed.  */

#include <syscalls.h>
#include <testlib.h>

#include <mach/mach_types.h>
#include <mach/memory_object.h>
#include <mach/message.h>
#include <mach/vm_statistics.h>

#include <gnumach.user.h>
#include <mach.user.h>
#include <mach_host.user.h>
#include <mach_port.user.h>

#define MB		(1024UL * 1024UL)
#define RW		(VM_PROT_READ | VM_PROT_WRITE)

#define RACE_SECONDS	4

#define OBJECT_INIT		2200
#define OBJECT_DATA_REQUEST	2203

#define KERNEL_CALL(call) do {                  \
    kern_return_t kr_ = (call);                 \
    ASSERT_RET (kr_, #call);                    \
  } while (0)

static int bad;

static natural_t
free_pages (void)
{
  vm_statistics_data_t stats;

  KERNEL_CALL (vm_statistics (mach_task_self (), &stats));
  return stats.free_count;
}

static unsigned int
seconds (void)
{
  time_value64_t now;

  KERNEL_CALL (host_get_uptime64 (mach_host_self (), &now));
  return now.seconds;
}

static vm_address_t
allocate (vm_size_t size)
{
  vm_address_t address;

  KERNEL_CALL (vm_allocate (mach_task_self (), &address, size, TRUE));
  return address;
}

static void
deallocate (vm_address_t address, vm_size_t size)
{
  KERNEL_CALL (vm_deallocate (mach_task_self (), address, size));
}

/* Write a value of its own to each page of a region.  */
static void
fill (vm_address_t region, vm_size_t size, unsigned int seed)
{
  vm_size_t o;

  for (o = 0; o < size; o += vm_page_size)
    *(volatile unsigned int *) (region + o) = seed + o / vm_page_size;
}

static void
check (vm_address_t region, vm_size_t size, unsigned int seed, const char *what)
{
  vm_size_t o;

  for (o = 0; o < size; o += vm_page_size)
    if (*(volatile unsigned int *) (region + o) != seed + o / vm_page_size)
      {
        printf ("%s: page %u holds %x and not %x\n", what,
                (unsigned int) (o / vm_page_size),
                *(volatile unsigned int *) (region + o),
                (unsigned int) (seed + o / vm_page_size));
        FAILURE (what);
      }
}

/* Fill a region again whose copy is gone, and see whether that takes new
   pages.  */
static void
fill_in_place (vm_address_t region, vm_size_t size, unsigned int seed,
               const char *what)
{
  unsigned int pages = size / vm_page_size;
  natural_t before, after;

  before = free_pages ();
  fill (region, size, seed);
  after = free_pages ();
  check (region, size, seed, what);

  printf ("%s: %u pages written, %d new ones\n", what, pages,
          (int) (before - after));
  if (after + pages / 4 < before)
    bad++;
}

struct ool_message
{
  mach_msg_header_t header;
  mach_msg_type_long_t type;
  vm_address_t data;
};

/* Send a region in a message, and return the copy which arrives.  */
static vm_address_t
send (vm_address_t region, vm_size_t size)
{
  static mach_port_t port;
  union
  {
    struct ool_message ool;
    char space[256];
  } message;

  if (port == MACH_PORT_NULL)
    KERNEL_CALL (mach_port_allocate (mach_task_self (),
                                     MACH_PORT_RIGHT_RECEIVE, &port));

  memset (&message, 0, sizeof message);
  message.ool.header.msgh_bits
    = MACH_MSGH_BITS (MACH_MSG_TYPE_MAKE_SEND, 0) | MACH_MSGH_BITS_COMPLEX;
  message.ool.header.msgh_size = sizeof message.ool;
  message.ool.header.msgh_remote_port = port;
  message.ool.type.msgtl_header.msgt_longform = TRUE;
  message.ool.type.msgtl_name = MACH_MSG_TYPE_CHAR;
  message.ool.type.msgtl_size = 8;
  message.ool.type.msgtl_number = size;
  message.ool.data = region;

  KERNEL_CALL (mach_msg (&message.ool.header, MACH_SEND_MSG, sizeof message.ool,
                         0, MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE,
                         MACH_PORT_NULL));
  KERNEL_CALL (mach_msg (&message.ool.header, MACH_RCV_MSG, 0, sizeof message,
                         port, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL));
  return message.ool.data;
}

static task_t
new_child (void)
{
  task_t child;

  KERNEL_CALL (task_create (mach_task_self (), TRUE, &child));
  return child;
}

static void
end_child (task_t child)
{
  KERNEL_CALL (task_terminate (child));
  KERNEL_CALL (mach_port_deallocate (mach_task_self (), child));
  msleep (100);
}

/* A buffer in the middle of a region is sent again and again, and filled in
   between.  */
static void
test_buffer (void)
{
  const vm_size_t part = 8 * MB;
  vm_address_t region = allocate (3 * part);
  vm_address_t buffer = region + part, copy;

  fill (region, 3 * part, 0x1000000);
  copy = send (buffer, part);
  check (copy, part, 0x1000000 + part / vm_page_size, "sent");
  deallocate (copy, part);
  fill_in_place (buffer, part, 0x2000000, "buffer");

  /* Only a part of it.  */
  copy = send (buffer + part / 4, part / 4);
  check (copy, part / 4, 0x2000000 + part / 4 / vm_page_size, "sent part");
  deallocate (copy, part / 4);
  fill_in_place (buffer + part / 4, part / 4, 0x3000000, "part of the buffer");
  check (buffer, part / 4, 0x2000000, "before that part");

  check (region, part, 0x1000000, "before the buffer");
  check (region + 2 * part, part, 0x1000000 + 2 * part / vm_page_size,
         "after the buffer");
  deallocate (region, 3 * part);
}

/* The same, but the pages are wired and not written after the copy is gone.  */
static void
test_wired (void)
{
  const vm_size_t size = 8 * MB;
  vm_address_t region = allocate (size), copy;
  natural_t before, after;

  fill (region, size, 0x1000000);
  copy = send (region, size);
  deallocate (copy, size);

  before = free_pages ();
  KERNEL_CALL (vm_wire (host_priv (), mach_task_self (), region, size, RW));
  after = free_pages ();
  printf ("wired: %u pages, %d new ones\n",
          (unsigned int) (size / vm_page_size), (int) (before - after));
  if (after + size / vm_page_size / 4 < before)
    bad++;

  fill (region, size, 0x2000000);
  check (region, size, 0x2000000, "wired");
  KERNEL_CALL (vm_wire (host_priv (), mach_task_self (), region, size,
                        VM_PROT_NONE));
  deallocate (region, size);
}

/* A child has a copy of all memory until it ends.  */
static void
test_child (void)
{
  const vm_size_t size = 8 * MB;
  vm_address_t region = allocate (size);

  fill (region, size, 0x1000000);
  end_child (new_child ());
  fill_in_place (region, size, 0x2000000, "child");
  deallocate (region, size);
}

/* As long as one copy is there, it must keep what it has.  */
static void
test_kept (void)
{
  const vm_size_t size = 4 * MB;
  vm_address_t region = allocate (size), first, second, third;
  vm_offset_t seen;
  mach_msg_type_number_t count;
  task_t child;

  fill (region, size, 0x1000000);
  first = send (region, size);
  second = send (region, size);
  deallocate (first, size);
  fill (region, size, 0x2000000);
  check (second, size, 0x1000000, "second copy");

  /* A copy of the copy, whose own pages are written.  */
  third = send (second, size);
  fill (second, size, 0x3000000);
  check (third, size, 0x1000000, "copy of the copy");
  deallocate (second, size);
  fill (third, size, 0x4000000);
  check (third, size, 0x4000000, "written copy of the copy");
  check (region, size, 0x2000000, "original");
  deallocate (third, size);
  fill_in_place (region, size, 0x5000000, "original after its copies");

  /* A child, which gets no thread, has the copy.  */
  child = new_child ();
  fill (region, size, 0x6000000);
  KERNEL_CALL (vm_read (child, region, size, &seen, &count));
  check (seen, size, 0x5000000, "memory of the child");
  deallocate (seen, size);
  fill (region, size, 0x7000000);
  KERNEL_CALL (vm_read (child, region, size, &seen, &count));
  check (seen, size, 0x5000000, "memory of the child, read again");
  deallocate (seen, size);
  end_child (child);

  /* A page of the region is in the message.  */
  first = send (region + size / 2, vm_page_size);
  fill (region, size, 0x8000000);
  check (first, vm_page_size, 0x7000000 + size / 2 / vm_page_size, "one page");
  deallocate (first, vm_page_size);
  check (region, size, 0x8000000, "region");
  deallocate (region, size);
}

/* One thread writes to a region all the time.  Another one makes copies of it,
   keeps two of them, and looks at each twice: nothing may change in between.
   Each time one is dropped, the writer may go on in place.  */

#define RACE_PAGES	64

static volatile boolean_t racing;
static volatile unsigned int writes;
static vm_address_t raced;

static void
writer (void *arg)
{
  unsigned int value;

  for (value = 1; racing; value++)
    {
      fill (raced, RACE_PAGES * vm_page_size, value << 8);
      writes++;
    }
  writes = 0;
  thread_terminate (mach_thread_self ());
  FAILURE ("thread_terminate");
}

static void
look (vm_address_t copy, unsigned int *values)
{
  unsigned int i;

  for (i = 0; i < RACE_PAGES; i++)
    values[i] = *(volatile unsigned int *) (copy + i * vm_page_size);
}

static void
test_race (void)
{
  const vm_size_t size = RACE_PAGES * vm_page_size;
  static unsigned int values[2][RACE_PAGES], again[RACE_PAGES];
  vm_address_t copies[2] = { 0, 0 };
  unsigned int rounds = 0, wrong = 0, i, end;

  raced = allocate (size);
  fill (raced, size, 0);
  racing = TRUE;
  test_thread_start (mach_task_self (), writer, 0);
  while (writes == 0)
    msleep (1);

  end = seconds () + RACE_SECONDS;
  while (seconds () < end)
    {
      unsigned int which = rounds++ % 2;

      if (copies[which] != 0)
        {
          look (copies[which], again);
          for (i = 0; i < RACE_PAGES; i++)
            if (again[i] != values[which][i] && wrong++ < 3)
              printf ("race: round %u: page %u of a copy held %x, now %x\n",
                      rounds, i, values[which][i], again[i]);
          deallocate (copies[which], size);
        }

      if (rounds % 5 == 0)
        copies[which] = send (raced, size);
      else
        {
          mach_msg_type_number_t count;
          vm_offset_t data;

          KERNEL_CALL (vm_read (mach_task_self (), raced, size, &data, &count));
          copies[which] = data;
        }
      look (copies[which], values[which]);

      /* What was written last is on the pages in this order: a copy which
         is made at one moment has at most one step.  */
      for (i = 1; i < RACE_PAGES; i++)
        if ((values[which][i] >> 8) > (values[which][i - 1] >> 8)
            || (values[which][i] >> 8) + 1 < (values[which][0] >> 8))
          {
            if (wrong++ < 3)
              printf ("race: round %u: pages %u and %u hold %x and %x\n", rounds,
                      i - 1, i, values[which][i - 1], values[which][i]);
            break;
          }
    }

  printf ("race: %u copies while all pages were written %u times\n", rounds,
          writes);
  racing = FALSE;
  while (writes != 0)
    msleep (1);
  ASSERT (wrong == 0, "a copy changed after it was made");
  for (i = 0; i < 2; i++)
    deallocate (copies[i], size);
  deallocate (raced, size);
}

/* Two threads map a memory object as a private copy, as programs do with
   files.  One writes to its own, the other one must always see what the memory
   object has.  Copies without pages of their own can share one object in the
   kernel.  */

#define OBJECT_PAGES	8
#define OBJECT_SEED	0x5a000000

static mach_port_t object;

static void
pager (void *arg)
{
  union
  {
    struct
    {
      mach_msg_header_t header;
      mach_msg_type_t control_type;
      mach_port_t control;
      mach_msg_type_t offset_type;
      vm_offset_t offset;
      mach_msg_type_t length_type;
      vm_size_t length;
    } request;
    char space[256];
  } message;
  vm_address_t data;

  for (;;)
    {
      KERNEL_CALL (mach_msg (&message.request.header, MACH_RCV_MSG, 0,
                             sizeof message, object, MACH_MSG_TIMEOUT_NONE,
                             MACH_PORT_NULL));
      switch (message.request.header.msgh_id)
        {
        case OBJECT_INIT:
          KERNEL_CALL (memory_object_ready (message.request.control, TRUE,
                                            MEMORY_OBJECT_COPY_DELAY));
          break;

        case OBJECT_DATA_REQUEST:
          data = allocate (message.request.length);
          fill (data, message.request.length,
                OBJECT_SEED + message.request.offset / vm_page_size);
          KERNEL_CALL (memory_object_data_supply (message.request.control,
                                                  message.request.offset, data,
                                                  message.request.length, TRUE,
                                                  VM_PROT_NONE, FALSE,
                                                  MACH_PORT_NULL));
          break;
        }
    }
}

static vm_address_t
map_copy (void)
{
  vm_address_t address = 0;

  KERNEL_CALL (vm_map (mach_task_self (), &address,
                       OBJECT_PAGES * vm_page_size, 0, TRUE, object, 0, TRUE,
                       RW, RW, VM_INHERIT_COPY));
  return address;
}

static volatile unsigned int private_copies;

static void
private_writer (void *arg)
{
  const vm_size_t size = OBJECT_PAGES * vm_page_size;
  vm_address_t copy;

  while (racing)
    {
      copy = map_copy ();
      fill (copy, size, 0x66000000);
      check (copy, size, 0x66000000, "private copy which is written");
      deallocate (copy, size);
      private_copies++;
    }
  private_copies = 0;
  thread_terminate (mach_thread_self ());
  FAILURE ("thread_terminate");
}

static void
test_private (void)
{
  const vm_size_t size = OBJECT_PAGES * vm_page_size;
  vm_address_t copy, other;
  unsigned int rounds = 0, end;

  KERNEL_CALL (mach_port_allocate (mach_task_self (), MACH_PORT_RIGHT_RECEIVE,
                                   &object));
  KERNEL_CALL (mach_port_insert_right (mach_task_self (), object, object,
                                       MACH_MSG_TYPE_MAKE_SEND));
  test_thread_start (mach_task_self (), pager, 0);

  copy = map_copy ();
  check (copy, size, OBJECT_SEED, "private copy");
  other = map_copy ();
  fill (copy, size, 0x66000000);
  check (other, size, OBJECT_SEED, "another private copy");
  deallocate (copy, size);
  fill (other, size / 2, 0x77000000);
  copy = map_copy ();
  check (copy, size, OBJECT_SEED, "third private copy");
  deallocate (copy, size);
  deallocate (other, size);

  racing = TRUE;
  test_thread_start (mach_task_self (), private_writer, 0);
  while (private_copies == 0)
    msleep (1);
  end = seconds () + RACE_SECONDS;
  while (seconds () < end)
    {
      copy = map_copy ();
      check (copy, size, OBJECT_SEED, "private copy beside a writer");
      deallocate (copy, size);
      rounds++;
    }
  printf ("private: %u copies beside %u which were written\n", rounds,
          private_copies);
  racing = FALSE;
  while (private_copies != 0)
    msleep (1);
}

int
main (int argc, char *argv[], int envc, char *envp[])
{
  test_buffer ();
  test_wired ();
  test_child ();
  test_kept ();
  test_race ();
  test_private ();
  ASSERT (bad == 0, "pages were copied although the copy was gone");
  return 0;
}
