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

/* Locking memory must not leave a mapping which counts as wired without
   having its pages.  A page which its memory object cannot give, one behind
   the end of a file for instance, makes the fault fail; the wiring of such an
   entry has to be taken back, the error has to reach the caller, and the
   entry has to be wired when the page is there.

   An entry which counts as wired without its pages stops the kernel when it
   is unwired: unwiring wants every page of it, and a page which was never
   brought in stops the fault.  That is why each case both checks the state
   and gives the memory back.

   The kernel stops at the first case which is not mended, so one case can be
   asked for on its own through the kernel command line, the way
   tests/test-processor-sets.c reads the number of processors from it:
   "wire_fails_case=a" .. "h".  Without it every case runs, in this order.
   Case d has two parts which reach the fault on their own (vm_wire_all with
   VM_WIRE_CURRENT, and vm_protect which makes a mapping accessible again),
   and case h is the third (VM_WIRE_FUTURE with a later vm_map), which is why
   it is a case of its own.  */

#include <syscalls.h>
#include <testlib.h>

#include <mach/vm_param.h>
#include <mach/mach_types.h>
#include <mach/memory_object.h>
#include <mach/message.h>
#include <mach/vm_statistics.h>
#include <mach/vm_wire.h>
#include <mach_debug/vm_info.h>

#include <gnumach.user.h>
#include <mach.user.h>
#include <mach_host.user.h>
#include <mach_port.user.h>
#include <mach_debug.user.h>

/* Messages of a memory object, as in tests/test-vm-pager-memory.c.  */
#define OBJECT_INIT		2200
#define OBJECT_TERMINATE	2201
#define OBJECT_DATA_REQUEST	2203
#define OBJECT_DATA_RETURN	2208
#define OBJECT_DATA_INITIALIZE	2251

/* Pages of the small regions, of the 4 MB region, and of the region which
   the race of case g uses.  */
#define SMALL		4
#define BIG		1024
#define RACE		64

#define MAX_OBJECTS	16
#define RACE_SECONDS	2

#define KERNEL_CALL(call) do {                  \
    kern_return_t kr_ = (call);                 \
    ASSERT_RET (kr_, #call);                    \
  } while (0)

/* One memory object, with the page which it answers with an error, and the
   control port the kernel gives the memory manager for it (the manager needs
   it to ask the kernel to give a page back).  */
struct memory_object
{
  mach_port_t port;
  volatile mach_port_t control;
  volatile unsigned int fail_page;
  volatile int failing;
};

static struct memory_object objects[MAX_OBJECTS];
static unsigned int nobjects;

/* The port set the memory objects are members of.  */
static mach_port_t object_set;

/* Cases which did not hold; the test fails at the end if there are any.  */
static int bad;

/* How many messages the manager has taken and how many it has answered.  A
   case which gives its memory back leaves the kernel pages which it has to
   write back to the manager (memory_object_data_return, the pages were faulted
   for writing), and taking such a page needs the map's write lock.  The
   manager must be through with it before the next case wires: a wiring holds
   the map with a read lock while it waits for a page, so the two would wait
   for each other.  */
static volatile unsigned int manager_taken, manager_answered;

/* Let the manager take and answer whatever the kernel has sent it.  */
static void
settle_manager (void)
{
  int i;

  msleep (20);
  for (i = 0; i < 1000 && manager_answered != manager_taken; i++)
    msleep (1);
}

/* Return the data of the next item of a message, or the address of the data
   if it is not in the message, and step past it.  */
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

/* The memory manager.  It must not touch the map of this task: while a wiring
   waits for a page, vm_map_pageable_scan holds that map with a read lock, and
   vm_allocate, memory_object_data_supply and the deallocation of a page which
   the kernel gives back all need the map's write lock, so the manager would
   wait for the thread which waits for it.  A page which can be read is
   answered with memory_object_data_unavailable, which lets the kernel fill it
   with zeros and asks nothing of the map, and the page which its object names
   as the failing one with memory_object_data_error.  Do not put an allocation
   back here.  */
static void
pager (void *arg)
{
  union
  {
    mach_msg_header_t header;
    char space[256];
  } message;
  mach_port_t control;
  vm_offset_t offset, data;
  unsigned int i;
  char *cursor;

  for (;;)
    {
      KERNEL_CALL (mach_msg (&message.header, MACH_RCV_MSG, 0, sizeof message,
                             object_set, MACH_MSG_TIMEOUT_NONE,
                             MACH_PORT_NULL));
      manager_taken++;
      cursor = message.space + sizeof message.header;
      control = *(mach_port_t *) next_item (&cursor);
      switch (message.header.msgh_id)
        {
        case OBJECT_INIT:
          for (i = 0; i < nobjects; i++)
            if (objects[i].port == message.header.msgh_local_port)
              break;
          ASSERT (i < nobjects, "a request for an object which was not made");
          objects[i].control = control;
          KERNEL_CALL (memory_object_ready (control, FALSE,
                                            MEMORY_OBJECT_COPY_DELAY));
          break;

        case OBJECT_DATA_REQUEST:
          offset = *(vm_offset_t *) next_item (&cursor);
          for (i = 0; i < nobjects; i++)
            if (objects[i].port == message.header.msgh_local_port)
              break;
          ASSERT (i < nobjects, "a request for an object which was not made");
          if (objects[i].failing
              && offset / vm_page_size == objects[i].fail_page)
            KERNEL_CALL (memory_object_data_error (control, offset,
                                                   vm_page_size,
                                                   KERN_FAILURE));
          else
            KERNEL_CALL (memory_object_data_unavailable (control, offset,
                                                         vm_page_size));
          break;

        case OBJECT_DATA_RETURN:
        case OBJECT_DATA_INITIALIZE:
          /* The control port, then the offset, then the pages, which the
             kernel maps into this task.  */
          next_item (&cursor);          /* the control port */
          next_item (&cursor);          /* the offset */
          data = *(vm_offset_t *) next_item (&cursor);
          KERNEL_CALL (syscall_vm_deallocate (mach_task_self (), data,
                                              vm_page_size));
          break;

        case OBJECT_TERMINATE:
          /* It comes while the main thread goes on, whose output must not
             mix with other output.  */
          break;

        default:
          printf ("the memory manager got message %d\n", message.header.msgh_id);
          break;
        }
      manager_answered++;
    }
}

/* Make a memory object which is not mapped yet: its port, in the set, with no
   page refused.  A case which needs the object to refuse a page while the
   kernel wires the mapping it is about to make (case h, where the mapping
   itself is wired because the task asked for VM_WIRE_FUTURE) sets the failure
   between this call and map_object.  */
static unsigned int
new_object_port (void)
{
  mach_port_t port;
  unsigned int i = nobjects;

  /* Whatever the last case left the manager to take must be taken before this
     mapping is wired (see settle_manager).  */
  settle_manager ();

  ASSERT (i < MAX_OBJECTS, "too many memory objects");
  KERNEL_CALL (mach_port_allocate (mach_task_self (), MACH_PORT_RIGHT_RECEIVE,
                                   &port));
  KERNEL_CALL (mach_port_insert_right (mach_task_self (), port, port,
                                       MACH_MSG_TYPE_MAKE_SEND));
  KERNEL_CALL (mach_port_move_member (mach_task_self (), port, object_set));

  objects[i].port = port;
  objects[i].control = MACH_PORT_NULL;
  objects[i].failing = 0;
  objects[i].fail_page = 0;
  nobjects = i + 1;

  return i;
}

/* Map NPAGES pages of object I into this task; the address is in *ADDRESS.  */
static void
map_object (unsigned int i, unsigned int npages, vm_address_t *address)
{
  *address = 0;
  KERNEL_CALL (vm_map (mach_task_self (), address, npages * vm_page_size,
                       0, TRUE, objects[i].port, 0, FALSE,
                       VM_PROT_READ | VM_PROT_WRITE, VM_PROT_ALL,
                       VM_INHERIT_NONE));
}

/* A memory object of NPAGES pages, mapped into this task; the address is in
   *ADDRESS.  */
static unsigned int
new_object (unsigned int npages, vm_address_t *address)
{
  unsigned int i = new_object_port ();

  map_object (i, npages, address);
  return i;
}

/* How often the entry at ADDRESS counts as wired.  */
static unsigned int
wired_count (vm_address_t address)
{
  vm_region_info_t info;
  mach_port_t object = MACH_PORT_NULL;

  KERNEL_CALL (mach_vm_region_info (mach_task_self (), address, &info,
                                    &object));
  if (object != MACH_PORT_NULL)
    KERNEL_CALL (mach_port_deallocate (mach_task_self (), object));
  return info.vri_wired_count;
}

/* How many pages this machine has wired.  It is a whole-machine count, so it
   is only a coarse check: a page which stays wired can only raise it.  */
static unsigned int
wired_pages (void)
{
  vm_statistics_data_t stats;

  KERNEL_CALL (vm_statistics (mach_task_self (), &stats));
  return stats.wire_count;
}

/* The control port of object I.  The kernel gives it in the object's first
   message, which the memory manager answers in a thread of its own, so wait
   for it here (a bounded wait: if it never comes, say so).  */
static mach_port_t
object_control (unsigned int i)
{
  int n;

  for (n = 0; n < 1000 && objects[i].control == MACH_PORT_NULL; n++)
    msleep (1);
  ASSERT (objects[i].control != MACH_PORT_NULL,
          "the memory manager never got the control port of an object");
  return objects[i].control;
}

/* Report that a case did not hold, and say which one.  */
static void
failed (char which, const char *what)
{
  bad++;
  printf ("%c: %s\n", which, what);
}

/* a: four pages, the third cannot be read: the wiring fails, no page of the
   region stays wired, and the memory is given back.  */
static void
case_a (void)
{
  vm_address_t region;
  unsigned int o = new_object (SMALL, &region);
  /* Taken after the object is made, so that the memory manager has run once:
     its own thread faults its stack in, and that would raise this
     whole-machine count while the wiring is measured.  */
  unsigned int before = wired_pages ();
  kern_return_t kr;

  objects[o].fail_page = 2;
  objects[o].failing = 1;

  kr = vm_wire (host_priv (), mach_task_self (), region,
                SMALL * vm_page_size, VM_PROT_READ | VM_PROT_WRITE);
  printf ("a: wiring four pages of which the third cannot be read: %s\n",
          kr == KERN_SUCCESS ? "success" : "an error");
  if (kr == KERN_SUCCESS)
    failed ('a', "the wiring of a page which is not there succeeded");
  if (wired_count (region) != 0)
    failed ('a', "the entry stayed wired without its pages");
  /* vm_statistics' wire_count is the count of the *whole machine*
     (vm_page_wire_count, vm/vm_user.c:196), and the kernel's own thread stacks
     are wired as they grow, so a rise here is not evidence that a page of the
     region stayed wired.  What shows that is the entry's count above and the
     vm_deallocate below: giving a wired entry back whose page is not there
     stops the kernel.  The numbers are printed for the record.  */
  printf ("a: wired pages in the machine: %u before, %u after\n",
          before, wired_pages ());

  KERNEL_CALL (vm_deallocate (mach_task_self (), region,
                              SMALL * vm_page_size));
}

/* b: a region of 4 MB whose first page cannot be read, nothing of it touched
   before, so that there is no page table for it yet.  */
static void
case_b (void)
{
  vm_address_t region;
  unsigned int o = new_object (BIG, &region);
  kern_return_t kr;

  objects[o].fail_page = 0;
  objects[o].failing = 1;

  kr = vm_wire (host_priv (), mach_task_self (), region, BIG * vm_page_size,
                VM_PROT_READ | VM_PROT_WRITE);
  printf ("b: wiring 4 MB whose first page cannot be read: %s\n",
          kr == KERN_SUCCESS ? "success" : "an error");
  if (kr == KERN_SUCCESS)
    failed ('b', "the wiring of a page which is not there succeeded");
  if (wired_count (region) != 0)
    failed ('b', "the entry stayed wired without its pages");

  KERNEL_CALL (vm_deallocate (mach_task_self (), region, BIG * vm_page_size));
}

/* c: two mappings side by side of which the first was wired before: the
   second call fails, the first stays wired, and unwiring gives everything
   back.  */
static void
case_c (void)
{
  vm_address_t region;
  unsigned int o = new_object (2 * SMALL, &region);
  vm_address_t second = region + SMALL * vm_page_size;
  kern_return_t kr;

  KERNEL_CALL (vm_wire (host_priv (), mach_task_self (), region,
                        SMALL * vm_page_size, VM_PROT_READ | VM_PROT_WRITE));
  if (wired_count (region) != 1)
    failed ('c', "the first mapping is not wired");

  objects[o].fail_page = SMALL + 2;
  objects[o].failing = 1;
  kr = vm_wire (host_priv (), mach_task_self (), region,
                2 * SMALL * vm_page_size, VM_PROT_READ | VM_PROT_WRITE);
  printf ("c: wiring both mappings of which the second fails: %s\n",
          kr == KERN_SUCCESS ? "success" : "an error");
  if (kr == KERN_SUCCESS)
    failed ('c', "the wiring of a page which is not there succeeded");
  /* The first mapping keeps the wiring it had, and the call which failed
     added its own count on top of it before the page failed (two, not one).
     vm_region_info says only whether an entry is wired at all, so what is
     asked here is that it still is; that the count itself is not taken back
     is what makes "one means wired by this very call" hold in the code.  */
  if (wired_count (region) == 0)
    failed ('c', "the mapping which was wired before is not wired any more");
  if (wired_count (second) != 0)
    failed ('c', "the mapping which failed stayed wired");

  KERNEL_CALL (vm_wire (host_priv (), mach_task_self (), region,
                        2 * SMALL * vm_page_size, VM_PROT_NONE));
  if (wired_count (region) != 0)
    failed ('c', "the first mapping is still wired after unwiring");
  if (wired_count (second) != 0)
    failed ('c', "the second mapping is still wired after unwiring");

  KERNEL_CALL (vm_deallocate (mach_task_self (), region,
                              2 * SMALL * vm_page_size));
}

/* d: vm_wire_all with VM_WIRE_CURRENT, and vm_protect which makes a mapping
   accessible again: what cannot be wired is left out and the call succeeds.
   (VM_WIRE_FUTURE, the third way into the fault, is case h.)  */
static void
case_d (void)
{
  vm_address_t good, region, again;
  unsigned int o = new_object (SMALL, &good);
  unsigned int p, r;
  kern_return_t kr;

  objects[o].failing = 0;
  p = new_object (SMALL, &region);
  objects[p].fail_page = 1;
  objects[p].failing = 1;

  kr = vm_wire_all (host_priv (), mach_task_self (), VM_WIRE_CURRENT);
  printf ("d: wiring every mapping of the task: %s\n",
          kr == KERN_SUCCESS ? "success" : "an error");
  if (kr != KERN_SUCCESS)
    failed ('d', "the wiring of a whole map failed for one page");
  if (wired_count (good) != 1)
    failed ('d', "a mapping which can be wired is not wired");
  if (wired_count (region) != 0)
    failed ('d', "the entry which cannot be wired stayed wired");
  KERNEL_CALL (vm_wire_all (host_priv (), mach_task_self (), VM_WIRE_NONE));
  if (wired_count (good) != 0)
    failed ('d', "unwiring the whole map left a mapping wired");

  /* A mapping which becomes accessible again.  Its pages are all there and
     wired; the protection is taken away, which unwires it but keeps the
     wiring access (vm_map_protect sets it again, and vm_map_pageable_scan
     wires an entry which has one); the memory object takes the first page
     back and refuses it from now on; the protection comes back, so the page
     cannot be brought in.  The call must still succeed, the entry must not
     count as wired, the other pages must be readable, and giving the memory
     back must not stop the kernel.  Without the change the entry counts as
     wired without its page, and vm_deallocate stops the kernel.  */
  r = new_object (SMALL, &again);
  KERNEL_CALL (vm_wire (host_priv (), mach_task_self (), again,
                        SMALL * vm_page_size, VM_PROT_READ | VM_PROT_WRITE));
  if (wired_count (again) == 0)
    failed ('d', "a mapping whose pages are all there is not wired");

  KERNEL_CALL (vm_protect (mach_task_self (), again, SMALL * vm_page_size,
                           FALSE, VM_PROT_NONE));
  if (wired_count (again) != 0)
    failed ('d', "a mapping whose protection was taken away stayed wired");

  objects[r].failing = 1;
  objects[r].fail_page = 0;
  memory_object_lock_request (object_control (r), 0, vm_page_size,
                              MEMORY_OBJECT_RETURN_NONE, TRUE,
                              VM_PROT_NO_CHANGE, MACH_PORT_NULL);

  kr = vm_protect (mach_task_self (), again, SMALL * vm_page_size, FALSE,
                   VM_PROT_READ | VM_PROT_WRITE);
  printf ("d: making a mapping accessible again whose page is refused: %s\n",
          kr == KERN_SUCCESS ? "success" : "an error");
  if (kr != KERN_SUCCESS)
    failed ('d', "a mapping which became accessible could not be made so");
  if (wired_count (again) != 0)
    failed ('d', "a mapping whose page cannot be brought in stayed wired");
  /* A page which the manager can read is answered with
     memory_object_data_unavailable, so the kernel fills it with zeros; what
     this asks is that the page can be read at all.  */
  if (*(volatile unsigned int *) (again + vm_page_size) != 0)
    failed ('d', "a page which can be read does not read as zero");

  KERNEL_CALL (vm_deallocate (mach_task_self (), again, SMALL * vm_page_size));
  KERNEL_CALL (vm_deallocate (mach_task_self (), good, SMALL * vm_page_size));
  KERNEL_CALL (vm_deallocate (mach_task_self (), region,
                              SMALL * vm_page_size));
}

/* h: a mapping made while the task asks for future memory to be wired: what
   cannot be wired is left out and the mapping is there.  vm_map asks for the
   pages of the new mapping, so this reaches the fault on its own.  */
static void
case_h (void)
{
  vm_address_t later = 0;
  unsigned int q;

  KERNEL_CALL (vm_wire_all (host_priv (), mach_task_self (), VM_WIRE_FUTURE));
  /* The failure must be there before the mapping is made: while
     VM_WIRE_FUTURE is set, the kernel wires a new mapping itself.  */
  q = new_object_port ();
  objects[q].fail_page = 3;
  objects[q].failing = 1;
  map_object (q, SMALL, &later);
  if (wired_count (later) != 0)
    failed ('h', "a mapping which cannot be wired stayed wired");
  if (*(volatile unsigned int *) later != 0)
    failed ('h', "a page which can be read does not read as zero");
  KERNEL_CALL (vm_wire_all (host_priv (), mach_task_self (), VM_WIRE_NONE));
  if (wired_count (later) != 0)
    failed ('h', "the mapping stayed wired after unwiring everything");

  KERNEL_CALL (vm_deallocate (mach_task_self (), later, SMALL * vm_page_size));
}

/* e: afterwards the memory object has the page: reading it works, the wiring
   works, and the count is right again at the end.  */
static void
case_e (void)
{
  vm_address_t region;
  unsigned int o = new_object (SMALL, &region);
  unsigned int value;
  kern_return_t kr;

  objects[o].fail_page = 2;
  objects[o].failing = 1;
  kr = vm_wire (host_priv (), mach_task_self (), region,
                SMALL * vm_page_size, VM_PROT_READ | VM_PROT_WRITE);
  if (kr == KERN_SUCCESS)
    failed ('e', "the wiring of a page which is not there succeeded");
  if (wired_count (region) != 0)
    failed ('e', "the entry stayed wired without its pages");

  /* The page comes, and is read with an ordinary fault.  */
  objects[o].failing = 0;
  value = *(volatile unsigned int *) (region + 2 * vm_page_size);
  if (value != 0)
    failed ('e', "the page which came later does not read as zero");

  kr = vm_wire (host_priv (), mach_task_self (), region,
                SMALL * vm_page_size, VM_PROT_READ | VM_PROT_WRITE);
  if (kr != KERN_SUCCESS)
    failed ('e', "the wiring of a region whose pages are there failed");
  if (wired_count (region) != 1)
    failed ('e', "the region is not wired although its pages are there");

  KERNEL_CALL (vm_wire (host_priv (), mach_task_self (), region,
                        SMALL * vm_page_size, VM_PROT_NONE));
  if (wired_count (region) != 0)
    failed ('e', "the region is still wired after unwiring");

  KERNEL_CALL (vm_deallocate (mach_task_self (), region,
                              SMALL * vm_page_size));
}

/* f: a task which ends with such a mapping.  */
static void
case_f (void)
{
  mach_port_t port;
  task_t child;
  vm_address_t region = 0;
  unsigned int i = nobjects;
  kern_return_t kr;

  ASSERT (i < MAX_OBJECTS, "too many memory objects");
  KERNEL_CALL (mach_port_allocate (mach_task_self (), MACH_PORT_RIGHT_RECEIVE,
                                   &port));
  KERNEL_CALL (mach_port_insert_right (mach_task_self (), port, port,
                                       MACH_MSG_TYPE_MAKE_SEND));
  KERNEL_CALL (mach_port_move_member (mach_task_self (), port, object_set));
  objects[i].port = port;
  objects[i].fail_page = 1;
  objects[i].failing = 1;
  nobjects = i + 1;

  KERNEL_CALL (task_create (mach_task_self (), FALSE, &child));
  KERNEL_CALL (vm_map (child, &region, SMALL * vm_page_size, 0, TRUE, port,
                       0, FALSE, VM_PROT_READ | VM_PROT_WRITE, VM_PROT_ALL,
                       VM_INHERIT_NONE));
  kr = vm_wire (host_priv (), child, region, SMALL * vm_page_size,
                VM_PROT_READ | VM_PROT_WRITE);
  printf ("f: wiring a page which is not there in another task: %s\n",
          kr == KERN_SUCCESS ? "success" : "an error");
  if (kr == KERN_SUCCESS)
    failed ('f', "the wiring of a page which is not there succeeded");

  KERNEL_CALL (task_terminate (child));
  KERNEL_CALL (mach_port_deallocate (mach_task_self (), child));

  /* The task and its map are gone; the kernel must be alive and able to wire
     memory of its own.  */
  {
    vm_address_t own;
    unsigned int o = new_object (SMALL, &own);

    objects[o].failing = 0;
    KERNEL_CALL (vm_wire (host_priv (), mach_task_self (), own,
                          SMALL * vm_page_size, VM_PROT_READ | VM_PROT_WRITE));
    if (wired_count (own) != 1)
      failed ('f', "memory of this task cannot be wired any more");
    KERNEL_CALL (vm_wire (host_priv (), mach_task_self (), own,
                          SMALL * vm_page_size, VM_PROT_NONE));
    KERNEL_CALL (vm_deallocate (mach_task_self (), own,
                                SMALL * vm_page_size));
  }
}

/* g: several processors: two threads read the pages of a region while a third
   wires it again and again, which fails every time.  */
static volatile char *race_region;
static volatile unsigned int race_stop, race_reads;

static void
reader (void *arg)
{
  unsigned int n = (unsigned int) (uintptr_t) arg;

  while (!race_stop)
    {
      /* Every page but the one which cannot be read.  */
      (void) race_region[((race_reads + n) % (RACE - 1)) * vm_page_size];
      race_reads++;
    }
  thread_terminate (mach_thread_self ());
}

static void
case_g (void)
{
  host_basic_info_data_t hbi;
  mach_msg_type_number_t count = HOST_BASIC_INFO_COUNT;
  time_value64_t start, now;
  vm_address_t region;
  unsigned int o = new_object (RACE, &region);
  unsigned int rounds = 0, wired = 0;
  thread_t first, second;

  KERNEL_CALL (host_info (mach_host_self (), HOST_BASIC_INFO,
                          (host_info_t) &hbi, &count));
  printf ("g: %u processor(s)\n", hbi.avail_cpus);

  objects[o].fail_page = RACE - 1;
  objects[o].failing = 1;
  race_region = (volatile char *) region;
  race_stop = 0;
  race_reads = 0;
  first = test_thread_start (mach_task_self (), reader, (void *) (uintptr_t) 1);
  second = test_thread_start (mach_task_self (), reader,
                              (void *) (uintptr_t) 2);

  KERNEL_CALL (host_get_uptime64 (mach_host_self (), &start));
  do
    {
      if (vm_wire (host_priv (), mach_task_self (), region,
                   RACE * vm_page_size,
                   VM_PROT_READ | VM_PROT_WRITE) == KERN_SUCCESS)
        wired++;
      rounds++;
      KERNEL_CALL (host_get_uptime64 (mach_host_self (), &now));
    }
  while (now.seconds - start.seconds < RACE_SECONDS);

  race_stop = 1;
  wait_thread_terminated (first);
  wait_thread_terminated (second);
  printf ("g: %u wirings in %d s, %u of them succeeded, %u pages read\n",
          rounds, RACE_SECONDS, wired, race_reads);
  if (wired != 0)
    failed ('g', "a wiring of a page which is not there succeeded");
  if (race_reads == 0)
    failed ('g', "the readers did not read a page");
  if (wired_count (region) != 0)
    failed ('g', "the entry stayed wired without its pages");

  KERNEL_CALL (vm_deallocate (mach_task_self (), region,
                              RACE * vm_page_size));
}

/* The case asked for on the kernel command line, 0 if none is.  */
static char
asked_case (const char *command_line)
{
  const char *option = "wire_fails_case=";
  const char *value = strstr (command_line, option);

  return value == NULL ? 0 : value[strlen (option)];
}

int
main (int argc, char *argv[], int envc, char *envp[])
{
  char which;

  ASSERT (argc > 3, "the kernel command line was not passed");

  KERNEL_CALL (mach_port_allocate (mach_task_self (),
                                   MACH_PORT_RIGHT_PORT_SET, &object_set));
  test_thread_start (mach_task_self (), pager, 0);

  which = asked_case (argv[3]);
  if (which == 0 || which == 'a')
    case_a ();
  if (which == 0 || which == 'b')
    case_b ();
  if (which == 0 || which == 'c')
    case_c ();
  if (which == 0 || which == 'd')
    case_d ();
  if (which == 0 || which == 'e')
    case_e ();
  if (which == 0 || which == 'f')
    case_f ();
  if (which == 0 || which == 'g')
    case_g ();
  if (which == 0 || which == 'h')
    case_h ();

  ASSERT (bad == 0, "a wiring which failed left memory wired");
  printf ("every case held\n");
  return 0;
}
