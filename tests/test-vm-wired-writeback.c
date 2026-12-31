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
 * along with this program ; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.
 */

/* What a task has written to a page which it has wired must still be written
   back when the memory manager asks for it.  A file system asks when somebody
   calls `sync' or `fsync'.

   Such a page has to stay where it is, wired and mapped, so its data is copied
   for the memory manager.  A kernel which waits until the page is unwired
   instead lets the request wait for as long as the task likes.

   A thread of this task is the memory manager.  It lets the kernel fill each
   page with zeros, and keeps the first word of every page which comes back.
   Each case asks from a thread of its own, so that a request which does not
   come back does not stop the test: a kernel without the change reports every
   case.  One case can be chosen on the kernel's command line, with
   wire_writeback_case=a to h.  */

#include <syscalls.h>
#include <testlib.h>

#include <mach/vm_param.h>
#include <mach/mach_types.h>
#include <mach/memory_object.h>
#include <mach/message.h>
#include <mach/vm_wire.h>
#include <mach_debug/vm_info.h>

#include <gnumach.user.h>
#include <mach.user.h>
#include <mach_host.user.h>
#include <mach_port.user.h>
#include <mach_debug.user.h>

/* The messages of a memory object, from include/mach/memory_object.defs.  */
#define OBJECT_INIT		2200
#define OBJECT_TERMINATE	2201
#define OBJECT_DATA_REQUEST	2203
#define OBJECT_LOCK_COMPLETED	2206
#define OBJECT_DATA_RETURN	2208

#define MAX_OBJECTS	16
#define MANY		40	/* the pages which case f wires */
#define MAX_RETURNED	(MANY + 8)
#define ASK_MS		5000	/* how long a case waits for its request */
#define MAX_JOBS	16

#define KERNEL_CALL(call) do {                  \
    kern_return_t kr_ = (call);                 \
    ASSERT_RET (kr_, #call);                    \
  } while (0)

/* What the test writes at the first word of the page it calls PAGE of an
   object.  */
#define VALUE(page)	(0xa5000000u + (page))

struct memory_object
{
  mach_port_t port;
  volatile mach_port_t control;
};

static struct memory_object objects[MAX_OBJECTS];
static unsigned int nobjects;

/* The port set the memory objects are members of, so that one thread can be
   the manager of all of them.  */
static mach_port_t object_set;

/* What the manager got back: the first word of page PAGE of object OBJECT,
   and whether the kernel sent it as dirty.  */
struct returned_page
{
  unsigned int object;
  unsigned int page;
  unsigned int value;
  unsigned int dirty;
};

static struct returned_page returned[MAX_RETURNED];
/* The records of pages which came back, one per page (the last time it was
   sent), and how many pages came back altogether.  */
static volatile unsigned int nreturned, nsent;

/* How many messages the manager has taken and how many it has answered.  A
   case waits for the two to be equal before it looks at what came back.  */
static volatile unsigned int manager_taken, manager_answered;

/* How many lock requests the kernel said it had completed.  */
static volatile unsigned int completions;

/* Cases which did not hold; the test fails at the end if there are any.  */
static int bad;

/* The data of the next item of a message, and step past it.  If the item is
   not in the message (the pages of a data_return, which the kernel maps into
   this task), its size in bytes is put in *BYTES.  */
static void *
next_item (char **cursor, vm_size_t *bytes)
{
  mach_msg_type_long_t *type = (mach_msg_type_long_t *) *cursor;
  boolean_t long_form = type->msgtl_header.msgt_longform;
  char *data = *cursor + (long_form ? sizeof *type : sizeof type->msgtl_header);
  vm_size_t bits = long_form
    ? (vm_size_t) type->msgtl_size * type->msgtl_number
    : (vm_size_t) type->msgtl_header.msgt_size
      * type->msgtl_header.msgt_number;
  vm_size_t step = type->msgtl_header.msgt_inline
    ? (bits + 7) / 8 : sizeof (void *);

  if (bytes != NULL)
    *bytes = type->msgtl_header.msgt_inline ? 0 : (bits + 7) / 8;
  *cursor = data + ((step + sizeof (uintptr_t) - 1) & ~(sizeof (uintptr_t) - 1));
  return data;
}

/* Wait until the manager has taken and answered what the kernel sent it.  */
static void
settle (void)
{
  int i;

  msleep (20);
  for (i = 0; i < 1000 && manager_answered != manager_taken; i++)
    msleep (1);
}

/* The memory manager.  It must not touch the map of this task while a case
   wires: a wiring holds the map with a read lock while it waits for a page,
   and an allocation or a deallocation would need the write lock.  A page
   which can be read is answered with memory_object_data_unavailable, which
   lets the kernel fill it with zeros and asks nothing of the map.  */
static void
pager (void *arg)
{
  union
  {
    mach_msg_header_t header;
    char space[256];
  } message;
  char *cursor;
  mach_port_t control;
  vm_offset_t offset, data;
  vm_size_t bytes;
  unsigned int i, page, npages, dirty;

  for (;;)
    {
      KERNEL_CALL (mach_msg (&message.header, MACH_RCV_MSG, 0, sizeof message,
                             object_set, MACH_MSG_TIMEOUT_NONE,
                             MACH_PORT_NULL));
      manager_taken++;
      cursor = message.space + sizeof message.header;
      control = *(mach_port_t *) next_item (&cursor, NULL);
      for (i = 0; i < nobjects; i++)
        if (objects[i].port == message.header.msgh_local_port)
          break;

      switch (message.header.msgh_id)
        {
        case OBJECT_INIT:
          ASSERT (i < nobjects, "a request for an object which was not made");
          objects[i].control = control;
          KERNEL_CALL (memory_object_ready (control, FALSE,
                                            MEMORY_OBJECT_COPY_DELAY));
          break;

        case OBJECT_DATA_REQUEST:
          ASSERT (i < nobjects, "a request for an object which was not made");
          offset = *(vm_offset_t *) next_item (&cursor, NULL);
          KERNEL_CALL (memory_object_data_unavailable (control, offset,
                                                       vm_page_size));
          KERNEL_CALL (mach_port_deallocate (mach_task_self (), control));
          break;

        case OBJECT_DATA_RETURN:
          /* The control port, the offset, the pages (which are not in the
             message: the kernel maps them into this task), whether they are
             dirty, and whether the kernel kept a copy - as the MIG-generated
             server stub for memory_object_data_return reads them.  */
          ASSERT (i < nobjects,
                  "a page of an object which was not made came back");
          offset = *(vm_offset_t *) next_item (&cursor, NULL);
          data = *(vm_offset_t *) next_item (&cursor, &bytes);
          dirty = *(boolean_t *) next_item (&cursor, NULL);
          npages = bytes / vm_page_size;
          for (page = 0; page < npages; page++)
            {
              volatile unsigned int *word
                = (volatile unsigned int *) (data + page * vm_page_size);
              unsigned int which = offset / vm_page_size + page;
              unsigned int j, slot = MAX_RETURNED;

              /* One record per page: a page which comes back again (cases g
                 and h ask twice and thousands of times) replaces its record,
                 so what is kept is the last time it was sent.  */
              for (j = 0; j < nreturned && j < MAX_RETURNED; j++)
                if (returned[j].object == i && returned[j].page == which)
                  {
                    slot = j;
                    break;
                  }
              if (slot == MAX_RETURNED && nreturned < MAX_RETURNED)
                slot = nreturned++;
              if (slot != MAX_RETURNED)
                {
                  returned[slot].object = i;
                  returned[slot].page = which;
                  returned[slot].value = word[0];
                  returned[slot].dirty = dirty;
                }
              nsent++;
            }
          /* The pages are not in the message, so they are given back by
             hand; the address is page aligned and the size a whole number
             of pages.  */
          KERNEL_CALL (syscall_vm_deallocate (mach_task_self (), data,
                                              round_page (bytes)));
          KERNEL_CALL (mach_port_deallocate (mach_task_self (), control));
          break;

        case OBJECT_TERMINATE:
          /* It comes while the main thread goes on, whose output must not
             mix with other output.  */
          break;

        case OBJECT_LOCK_COMPLETED:
          completions++;
          KERNEL_CALL (mach_port_deallocate (mach_task_self (), control));
          break;

        default:
          printf ("the memory manager got message %d\n", message.header.msgh_id);
          break;
        }
      manager_answered++;
    }
}

/* Make a memory object which is not mapped yet.  */
static unsigned int
new_object_port (void)
{
  mach_port_t port;
  unsigned int i = nobjects;

  settle ();
  ASSERT (i < MAX_OBJECTS, "too many memory objects");
  KERNEL_CALL (mach_port_allocate (mach_task_self (), MACH_PORT_RIGHT_RECEIVE,
                                   &port));
  KERNEL_CALL (mach_port_insert_right (mach_task_self (), port, port,
                                       MACH_MSG_TYPE_MAKE_SEND));
  KERNEL_CALL (mach_port_move_member (mach_task_self (), port, object_set));

  objects[i].port = port;
  objects[i].control = MACH_PORT_NULL;
  nobjects = i + 1;

  return i;
}

/* A memory object of NPAGES pages, mapped into this task; the address is in
   *ADDRESS.  */
static unsigned int
new_object (unsigned int npages, vm_address_t *address)
{
  unsigned int i = new_object_port ();

  *address = 0;
  KERNEL_CALL (vm_map (mach_task_self (), address, npages * vm_page_size,
                       0, TRUE, objects[i].port, 0, FALSE,
                       VM_PROT_READ | VM_PROT_WRITE, VM_PROT_ALL,
                       VM_INHERIT_NONE));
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

/* The control port of object I.  The kernel gives it in the object's first
   message, which the manager answers in a thread of its own, so wait for it
   here (a bounded wait: if it never comes, say so).  */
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

/* A port to be told when a lock request is through.  */
static mach_port_t
new_reply_port (void)
{
  mach_port_t port;

  KERNEL_CALL (mach_port_allocate (mach_task_self (), MACH_PORT_RIGHT_RECEIVE,
                                   &port));
  KERNEL_CALL (mach_port_insert_right (mach_task_self (), port, port,
                                       MACH_MSG_TYPE_MAKE_SEND));
  KERNEL_CALL (mach_port_move_member (mach_task_self (), port, object_set));
  return port;
}

struct lock_job
{
  unsigned int object;
  vm_offset_t offset;
  vm_size_t size;
  memory_object_return_t should_return;
  boolean_t should_flush;
  mach_port_t reply;
  thread_t thread;
  volatile int done;
};

static struct lock_job jobs[MAX_JOBS];
static unsigned int njobs;

/* One lock request, from a thread of its own: the kernel handles the message
   in the thread which sent it, so a request which waits for a wired page
   keeps this thread and not the manager.  */
static void
requestor (void *arg)
{
  struct lock_job *job = arg;

  memory_object_lock_request (object_control (job->object), job->offset,
                              job->size, job->should_return,
                              job->should_flush, VM_PROT_NO_CHANGE,
                              job->reply);
  job->done = 1;
  thread_terminate (mach_thread_self ());
}

/* Fill in a job and start a request in it.  A slot which a former request has
   left behind can be used again: its thread has ended (finish waits for that,
   unless the request never came back).  */
static struct lock_job *
start_in (unsigned int slot, unsigned int o, vm_offset_t offset,
          vm_size_t size, memory_object_return_t should_return,
          boolean_t should_flush)
{
  struct lock_job *job = &jobs[slot];

  ASSERT (slot < MAX_JOBS, "a lock request in a slot which is not there");
  job->object = o;
  job->offset = offset;
  job->size = size;
  job->should_return = should_return;
  job->should_flush = should_flush;
  job->reply = new_reply_port ();
  job->done = 0;
  job->thread = test_thread_start (mach_task_self (), requestor, job);
  return job;
}

/* Wait for a request to come back, and say whether it did.  Without the
   change it does not: the kernel waits for a wired page to be unwired, which
   never happens.  */
static int
finish (struct lock_job *job)
{
  int n;

  for (n = 0; n < ASK_MS && !job->done; n++)
    msleep (1);
  if (job->done)
    wait_thread_terminated (job->thread);
  settle ();
  return job->done;
}

/* One request, in a slot of its own.  */
static int
ask (unsigned int o, vm_offset_t offset, vm_size_t size,
     memory_object_return_t should_return, boolean_t should_flush)
{
  ASSERT (njobs < MAX_JOBS, "too many lock requests");
  return finish (start_in (njobs++, o, offset, size, should_return,
                           should_flush));
}

/* Did the manager get page PAGE of object O, with VALUE as its first word,
   sent as dirty (or not)?  The *last* time it came back counts: case g writes
   the page again and asks again, and both times it comes back.  */
static int
got_page (unsigned int o, unsigned int page, unsigned int value,
          unsigned int dirty)
{
  unsigned int i;
  int found = 0;

  for (i = 0; i < nreturned && i < MAX_RETURNED; i++)
    if (returned[i].object == o && returned[i].page == page)
      found = returned[i].value == value && returned[i].dirty == dirty;
  return found;
}

/* How many pages of object O the manager got.  */
static unsigned int
pages_of (unsigned int o)
{
  unsigned int i, n = 0;

  for (i = 0; i < nreturned && i < MAX_RETURNED; i++)
    if (returned[i].object == o)
      n++;
  return n;
}

/* Write VALUE(page) at the first word of every page of REGION from FIRST to
   LAST, which dirties those pages, and wire them.  */
static void
write_and_wire (vm_address_t region, unsigned int first, unsigned int last)
{
  unsigned int page;

  for (page = first; page <= last; page++)
    *(volatile unsigned int *) (region + page * vm_page_size) = VALUE (page);
  KERNEL_CALL (vm_wire (host_priv (), mach_task_self (), region,
                        (last - first + 1) * vm_page_size,
                        VM_PROT_READ | VM_PROT_WRITE));
}

/* a: one page, written and wired: the manager asks for the dirty data and
   gets it, while the page stays wired and mapped with what was written.  */
static void
case_a (void)
{
  vm_address_t region;
  unsigned int o = new_object (1, &region);

  write_and_wire (region, 0, 0);
  if (wired_count (region) != 1)
    failed ('a', "the page which was written is not wired");
  nreturned = 0;
  nsent = 0;
  if (!ask (o, 0, vm_page_size, MEMORY_OBJECT_RETURN_DIRTY, FALSE))
    failed ('a', "the request for a wired page which was written did not come back");
  if (pages_of (o) != 1)
    failed ('a', "the manager did not get the page which was written");
  else if (!got_page (o, 0, VALUE (0), TRUE))
    failed ('a', "the page which the manager got is not the one which was written");
  if (completions == 0)
    failed ('a', "the kernel did not say that the request was through");
  if (wired_count (region) != 1)
    failed ('a', "the page is not wired any more after the write back");
  if (*(volatile unsigned int *) region != VALUE (0))
    failed ('a', "the page does not hold what was written any more");
  /* The write back leaves the page where it is, so it can still be written;
     that makes it dirty again, and the next request sends it again.  */
  *(volatile unsigned int *) region = VALUE (1);
  if (*(volatile unsigned int *) region != VALUE (1))
    failed ('a', "the page cannot be written any more");

  KERNEL_CALL (vm_wire (host_priv (), mach_task_self (), region, vm_page_size,
                        VM_PROT_NONE));
  KERNEL_CALL (vm_deallocate (mach_task_self (), region, vm_page_size));
}

/* b: the same page again: it was cleaned, so the second request comes back
   without sending anything.  */
static void
case_b (void)
{
  vm_address_t region;
  unsigned int o = new_object (1, &region);
  unsigned int before;

  write_and_wire (region, 0, 0);
  nreturned = 0;
  nsent = 0;
  if (!ask (o, 0, vm_page_size, MEMORY_OBJECT_RETURN_DIRTY, FALSE))
    failed ('b', "the first request for a wired page which was written did not come back");
  if (pages_of (o) != 1)
    failed ('b', "the manager did not get the page which was written");
  before = nsent;
  if (!ask (o, 0, vm_page_size, MEMORY_OBJECT_RETURN_DIRTY, FALSE))
    failed ('b', "the second request for the same page did not come back");
  if (nsent != before)
    failed ('b', "the page came back twice although it was cleaned");

  KERNEL_CALL (vm_wire (host_priv (), mach_task_self (), region, vm_page_size,
                        VM_PROT_NONE));
  KERNEL_CALL (vm_deallocate (mach_task_self (), region, vm_page_size));
}

/* c: a wired page which was never written: nothing would change, so the
   request comes back at once and sends nothing (the boundary of the change,
   which holds with and without it).  */
static void
case_c (void)
{
  vm_address_t region;
  unsigned int o = new_object (1, &region);

  KERNEL_CALL (vm_wire (host_priv (), mach_task_self (), region, vm_page_size,
                        VM_PROT_READ | VM_PROT_WRITE));
  if (wired_count (region) != 1)
    failed ('c', "a clean page which was wired is not wired");
  nreturned = 0;
  nsent = 0;
  if (!ask (o, 0, vm_page_size, MEMORY_OBJECT_RETURN_DIRTY, FALSE))
    failed ('c', "the request for a wired page which was not written did not come back");
  if (pages_of (o) != 0)
    failed ('c', "the manager got a page which was not written");

  KERNEL_CALL (vm_wire (host_priv (), mach_task_self (), region, vm_page_size,
                        VM_PROT_NONE));
  KERNEL_CALL (vm_deallocate (mach_task_self (), region, vm_page_size));
}

/* d: two pages, both written and wired, in one request: both come back with
   their own data.  */
static void
case_d (void)
{
  vm_address_t region;
  unsigned int o = new_object (2, &region);

  write_and_wire (region, 0, 1);
  nreturned = 0;
  nsent = 0;
  if (!ask (o, 0, 2 * vm_page_size, MEMORY_OBJECT_RETURN_DIRTY, FALSE))
    failed ('d', "the request for two wired pages which were written did not come back");
  if (pages_of (o) != 2)
    failed ('d', "the manager did not get both pages");
  else if (!got_page (o, 0, VALUE (0), TRUE) || !got_page (o, 1, VALUE (1), TRUE))
    failed ('d', "the pages which the manager got are not the ones which were written");
  if (wired_count (region) != 1)
    failed ('d', "the two pages are not wired any more");

  KERNEL_CALL (vm_wire (host_priv (), mach_task_self (), region,
                        2 * vm_page_size, VM_PROT_NONE));
  KERNEL_CALL (vm_deallocate (mach_task_self (), region, 2 * vm_page_size));
}

/* e: a wired page which was written beside a page which was written but not
   wired: both come back, so the change does not disturb the way a page which
   is not wired is cleaned.  */
static void
case_e (void)
{
  vm_address_t region;
  unsigned int o = new_object (2, &region);

  *(volatile unsigned int *) region = VALUE (0);
  *(volatile unsigned int *) (region + vm_page_size) = VALUE (1);
  KERNEL_CALL (vm_wire (host_priv (), mach_task_self (), region, vm_page_size,
                        VM_PROT_READ | VM_PROT_WRITE));
  if (wired_count (region) != 1)
    failed ('e', "the first page is not wired");
  nreturned = 0;
  nsent = 0;
  if (!ask (o, 0, 2 * vm_page_size, MEMORY_OBJECT_RETURN_DIRTY, FALSE))
    failed ('e', "the request for a wired and a page which is not wired did not come back");
  if (pages_of (o) != 2)
    failed ('e', "the manager did not get both pages");
  else if (!got_page (o, 0, VALUE (0), TRUE) || !got_page (o, 1, VALUE (1), TRUE))
    failed ('e', "the pages which the manager got are not the ones which were written");

  KERNEL_CALL (vm_wire (host_priv (), mach_task_self (), region, vm_page_size,
                        VM_PROT_NONE));
  KERNEL_CALL (vm_deallocate (mach_task_self (), region, 2 * vm_page_size));
}

/* f: MANY pages, all written and wired, in one request: the kernel cleans
   them in batches, and every one of them comes back.  */
static void
case_f (void)
{
  vm_address_t region;
  unsigned int o = new_object (MANY, &region);
  unsigned int page;

  write_and_wire (region, 0, MANY - 1);
  nreturned = 0;
  nsent = 0;
  if (!ask (o, 0, MANY * vm_page_size, MEMORY_OBJECT_RETURN_DIRTY, FALSE))
    failed ('f', "the request for many wired pages which were written did not come back");
  if (pages_of (o) != MANY)
    failed ('f', "the manager did not get every page which was written");
  else
    for (page = 0; page < MANY; page++)
      if (!got_page (o, page, VALUE (page), TRUE))
        {
          failed ('f', "a page which the manager got is not the one which was written");
          break;
        }
  if (wired_count (region) != 1)
    failed ('f', "the many pages are not wired any more");

  KERNEL_CALL (vm_wire (host_priv (), mach_task_self (), region,
                        MANY * vm_page_size, VM_PROT_NONE));
  KERNEL_CALL (vm_deallocate (mach_task_self (), region,
                              MANY * vm_page_size));
}

/* g: after a write back the page can be written again, and the next request
   sends it again with the new data.  */
static void
case_g (void)
{
  vm_address_t region;
  unsigned int o = new_object (1, &region);
  unsigned int before;

  write_and_wire (region, 0, 0);
  nreturned = 0;
  nsent = 0;
  if (!ask (o, 0, vm_page_size, MEMORY_OBJECT_RETURN_DIRTY, FALSE))
    failed ('g', "the first request for a wired page which was written did not come back");
  if (!got_page (o, 0, VALUE (0), TRUE))
    failed ('g', "the manager did not get the page with what was written first");
  before = nsent;
  *(volatile unsigned int *) region = VALUE (7);
  if (!ask (o, 0, vm_page_size, MEMORY_OBJECT_RETURN_DIRTY, FALSE))
    failed ('g', "the request after the page was written again did not come back");
  if (nsent == before || !got_page (o, 0, VALUE (7), TRUE))
    failed ('g', "the page was not sent again after it was written again");

  KERNEL_CALL (vm_wire (host_priv (), mach_task_self (), region, vm_page_size,
                        VM_PROT_NONE));
  KERNEL_CALL (vm_deallocate (mach_task_self (), region, vm_page_size));
}

/* h: a write which lands while the page is copied must not be lost.  The page
   is wired, so it stays mapped meanwhile.  What a thread writes after the copy
   has passed that place is not in the copy, so the page has to count as
   modified afterwards.

   One thread writes to the page all the time and stops at some moment.  This
   one is the memory manager then, and asks for the page again and again.  Once
   the writer has stopped, one more request must leave the manager with what
   the page holds.  The time in question is less than a microsecond, so there
   are many short rounds.  The two threads need a processor each.  */

#define H_SECONDS	3
#define H_END		(~0u)

static volatile unsigned int h_round, h_stopped;
static volatile unsigned int *h_word;

static void
h_writer (void *arg)
{
  unsigned int round, i, value = VALUE (0), seed = 1;

  for (round = 1; ; round++)
    {
      while (h_round != round)
        if (h_round == H_END)
          thread_terminate (mach_thread_self ());

      seed = seed * 1103515245u + 12345u;
      for (i = (seed >> 16) % 8192; i > 0; i--)
        *h_word = ++value;
      h_stopped = round;
    }
}

/* Ask for the page if it is dirty, as the manager of an object whose port is
   in no set.  Return its first word if it came, else OLD.  */
static unsigned int
h_ask (mach_port_t port, mach_port_t control, unsigned int old)
{
  union
  {
    mach_msg_header_t header;
    char space[256];
  } message;
  mach_port_t right;
  vm_offset_t data;
  vm_size_t bytes;
  char *cursor;

  KERNEL_CALL (memory_object_lock_request (control, 0, vm_page_size,
                                           MEMORY_OBJECT_RETURN_DIRTY, FALSE,
                                           VM_PROT_NO_CHANGE, port));
  for (;;)
    {
      KERNEL_CALL (mach_msg (&message.header, MACH_RCV_MSG, 0, sizeof message,
                             port, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL));
      cursor = message.space + sizeof message.header;
      right = *(mach_port_t *) next_item (&cursor, NULL);
      if (message.header.msgh_id == OBJECT_DATA_RETURN)
        {
          next_item (&cursor, NULL);    /* the offset */
          data = *(vm_offset_t *) next_item (&cursor, &bytes);
          old = *(volatile unsigned int *) data;
          KERNEL_CALL (syscall_vm_deallocate (mach_task_self (), data,
                                              round_page (bytes)));
        }
      else
        ASSERT (message.header.msgh_id == OBJECT_LOCK_COMPLETED,
                "the memory manager got another message");
      KERNEL_CALL (mach_port_deallocate (mach_task_self (), right));
      if (message.header.msgh_id == OBJECT_LOCK_COMPLETED)
        return old;
    }
}

static void
case_h (void)
{
  host_basic_info_data_t hbi;
  mach_msg_type_number_t count = HOST_BASIC_INFO_COUNT;
  time_value64_t start, now;
  vm_address_t region;
  mach_port_t port, control;
  unsigned int o, got, round = 0, asked = 0, lost = 0;
  boolean_t stopped;
  thread_t writer;

  KERNEL_CALL (host_info (mach_host_self (), HOST_BASIC_INFO,
                          (host_info_t) &hbi, &count));
  if (hbi.avail_cpus < 2 || bad != 0)
    {
      printf ("h: left out, %s\n", bad != 0
              ? "this kernel does not write back a wired page"
              : "nobody can write while the only processor copies");
      return;
    }

  o = new_object (1, &region);
  write_and_wire (region, 0, 0);
  control = object_control (o);
  settle ();
  port = objects[o].port;
  KERNEL_CALL (mach_port_move_member (mach_task_self (), port,
                                      MACH_PORT_NULL));

  h_word = (volatile unsigned int *) region;
  h_round = h_stopped = 0;
  got = h_ask (port, control, 0);
  writer = test_thread_start (mach_task_self (), h_writer, 0);

  KERNEL_CALL (host_get_uptime64 (mach_host_self (), &start));
  do
    {
      h_round = ++round;
      do
        {
          stopped = h_stopped == round;
          got = h_ask (port, control, got);
          asked++;
        }
      while (!stopped);

      if (got != *h_word)
        {
          if (lost++ < 3)
            printf ("h: round %u: the manager has %x, the page holds %x\n",
                    round, got, *h_word);
          got = *h_word;
        }
      KERNEL_CALL (host_get_uptime64 (mach_host_self (), &now));
    }
  while (now.seconds - start.seconds < H_SECONDS);
  h_round = H_END;
  wait_thread_terminated (writer);

  printf ("h: %u rounds, %u requests, %u lost a write\n", round, asked, lost);
  if (lost != 0)
    failed ('h', "a write which landed while the page was copied was lost");

  KERNEL_CALL (mach_port_move_member (mach_task_self (), port, object_set));
  KERNEL_CALL (vm_wire (host_priv (), mach_task_self (), region, vm_page_size,
                        VM_PROT_NONE));
  KERNEL_CALL (vm_deallocate (mach_task_self (), region, vm_page_size));
}

/* The case asked for on the kernel command line, 0 if none is.  */
static char
asked_case (const char *command_line)
{
  const char *option = "wire_writeback_case=";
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

  ASSERT (bad == 0, "a wired page which was written was not written back");
  printf ("every case held\n");
  return 0;
}
