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

/* Two threads copy two pages of one external object crosswise, many times.
   The pager of the object is a thread of the test.

   While one thread copies into a page, the page is busy, and the other thread
   sets wanted and sleeps until it is free.  The bits busy, wanted and dirty of
   a page share one word.  If the copy sets dirty without the lock of the
   object, it can take wanted away again, and the other thread sleeps for
   ever.

   Both threads count their copies.  The main thread waits until both have
   ended, or until the counts do not change for five seconds; then it says
   which thread stands still and after how many rounds.  The five seconds are
   without progress, not a fixed amount of work in a fixed time, so an
   emulated machine which is merely slow is not taken for a stopped one.  */

#include <syscalls.h>
#include <testlib.h>

#include <mach/machine/vm_param.h>
#include <mach/mach_types.h>
#include <mach/memory_object.h>
#include <mach/message.h>

#include <gnumach.user.h>
#include <mach.user.h>
#include <mach_port.user.h>

#define OBJECT_INIT		2200
#define OBJECT_DATA_REQUEST	2203

#define KERNEL_CALL(call) do {                  \
    kern_return_t kr_ = (call);                 \
    ASSERT_RET (kr_, #call);                    \
  } while (0)

/* The pages the pager supplies carry a value which tells them apart.  */
#define PAGE_VALUE(off)		(0xA500UL + (off) / vm_page_size)

/* How many times each of the two crossing copies is made.  */
#define CROSS_ITERATIONS	20000

/* Five seconds without a copy from either thread.  */
#define PROGRESS_LIMIT_MS	5000

/* The page which the test task and the child task share.  */
struct control
{
  volatile int init_done;	/* the pager has said memory_object_ready */
  volatile unsigned int requests;
  volatile unsigned int supplied;

  volatile int quit;		/* the pager may end */
  volatile int cross_failures;
  volatile int cross_result;
  volatile unsigned long cross_iter[2];
  volatile int cross_ended[2];
  volatile int cross_done;
  volatile unsigned long cross_value[2];
};

static struct control *ctl;

/* Vars of the child task.  */
static mach_port_t object;
static vm_address_t src_address, dst_address;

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

/* Give the kernel a page of the object with the value of OFFSET in it.  */
static void
supply_page (mach_port_t control, vm_offset_t offset)
{
  vm_address_t page = 0;

  KERNEL_CALL (vm_allocate (mach_task_self (), &page, vm_page_size, TRUE));
  *(volatile unsigned long *) page = PAGE_VALUE (offset);
  KERNEL_CALL (memory_object_data_supply (control, offset, page, vm_page_size,
                                          TRUE, VM_PROT_NONE, FALSE,
                                          MACH_PORT_NULL));
  ctl->supplied++;
}

/* Be the pager of the object: answer every page request with a page.  */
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
      mach_msg_return_t mr;
      mach_port_t control;
      vm_offset_t offset;
      char *cursor;

      if (ctl->quit)
        thread_terminate (mach_thread_self ());

      mr = mach_msg (&message.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
                     sizeof message, object, 20, MACH_PORT_NULL);
      if (mr == MACH_MSG_SUCCESS)
        {
          cursor = message.space + sizeof message.header;
          control = *(mach_port_t *) next_item (&cursor);
          if (message.header.msgh_id == OBJECT_INIT)
            {
              mach_port_t name = *(mach_port_t *) next_item (&cursor);

              KERNEL_CALL (memory_object_ready (control, FALSE,
                                          MEMORY_OBJECT_COPY_NONE));
              KERNEL_CALL (mach_port_deallocate (mach_task_self (), control));
              KERNEL_CALL (mach_port_deallocate (mach_task_self (), name));
              ctl->init_done = 1;
            }
          else if (message.header.msgh_id == OBJECT_DATA_REQUEST)
            {
              offset = *(vm_offset_t *) next_item (&cursor);
              ctl->requests++;
              supply_page (control, offset);
              KERNEL_CALL (mach_port_deallocate (mach_task_self (),
                                                 control));
            }
          else
            {
              printf ("message %d for the pager\n", message.header.msgh_id);
              FAILURE ("an unexpected message for the pager");
            }
        }
      else if (mr != MACH_RCV_TIMED_OUT)
        {
          printf ("mach_msg in the pager: %d\n", mr);
          FAILURE ("the pager cannot receive");
        }
    }
}

/* One of the two copies which cross: copy one page of the object onto the
   other, many times, and say how far it came.  */
static void
cross_copier (void *arg)
{
  int me = (int) (uintptr_t) arg;
  vm_address_t from = me == 0 ? src_address : dst_address;
  vm_address_t to = me == 0 ? dst_address : src_address;
  unsigned long n;

  for (n = 0; n < CROSS_ITERATIONS; n++)
    {
      kern_return_t kr = vm_copy (mach_task_self (), from, vm_page_size, to);

      if (kr != KERN_SUCCESS)
        {
          ctl->cross_failures++;
          ctl->cross_result = kr;
          break;
        }
      ctl->cross_iter[me] = n + 1;
    }
  ctl->cross_ended[me] = 1;
  /* Whoever comes second has to see both marks.  */
  __sync_synchronize ();
  if (ctl->cross_ended[0] && ctl->cross_ended[1])
    {
      ctl->cross_value[0] = *(volatile unsigned long *) src_address;
      ctl->cross_value[1] = *(volatile unsigned long *) dst_address;
      ctl->cross_done = 1;
    }
  thread_terminate (mach_thread_self ());
}

/* Set the child task up: map the two pages of the object, start the pager
   and bring both pages in, then start the two copies.  */
static void
child_setup (void *arg)
{
  mach_port_t self = mach_task_self ();
  vm_address_t region = 0;
  unsigned int i;
  unsigned long v0, v1;

  KERNEL_CALL (mach_port_allocate (self, MACH_PORT_RIGHT_RECEIVE, &object));
  KERNEL_CALL (mach_port_insert_right (self, object, object,
                                       MACH_MSG_TYPE_MAKE_SEND));

  KERNEL_CALL (vm_map (self, &region, 2 * vm_page_size, 0, TRUE, object,
                       0, FALSE, VM_PROT_READ | VM_PROT_WRITE,
                       VM_PROT_READ | VM_PROT_WRITE, VM_INHERIT_NONE));
  src_address = region;
  dst_address = region + vm_page_size;

  test_thread_start (self, pager, 0);

  for (i = 0; i < 1000 && !ctl->init_done; i++)
    msleep (10);
  ASSERT (ctl->init_done, "the pager has not said that it is ready");

  /* Bring both pages in before the copies start, so that they find them in
     memory.  */
  v0 = *(volatile unsigned long *) src_address;
  v1 = *(volatile unsigned long *) dst_address;
  ASSERT (v0 == PAGE_VALUE (0) && v1 == PAGE_VALUE (vm_page_size),
          "the pages of the object do not hold their values");

  test_thread_start (self, cross_copier, (void *) (uintptr_t) 0);
  test_thread_start (self, cross_copier, (void *) (uintptr_t) 1);
  thread_terminate (mach_thread_self ());
}

/* Wait until *FLAG is not zero, at most MS milliseconds.  */
static int
wait_until (volatile int *flag, unsigned int ms)
{
  unsigned int waited = 0;

  while (!*flag && waited < ms)
    {
      msleep (50);
      waited += 50;
    }
  return *flag != 0;
}

/* Make a page of this task, and a child task which shares it.  */
static task_t
start_child (void)
{
  vm_address_t page = 0;
  task_t child;
  unsigned int i;

  KERNEL_CALL (vm_allocate (mach_task_self (), &page, vm_page_size, TRUE));
  KERNEL_CALL (vm_inherit (mach_task_self (), page, vm_page_size,
                           VM_INHERIT_SHARE));
  for (i = 0; i < vm_page_size / sizeof (unsigned long); i++)
    ((volatile unsigned long *) page)[i] = 0;
  ctl = (struct control *) page;

  KERNEL_CALL (task_create (mach_task_self (), TRUE, &child));
  test_thread_start (child, child_setup, 0);
  return child;
}

/* Wait for both copies, or for five seconds without a copy from either
   thread.  Say which thread stands still and after how many rounds.  */
static int
cross_case (void)
{
  const char *what = "two copies which cross";
  unsigned long before, after;

  (void) start_child ();

  for (;;)
    {
      before = ctl->cross_iter[0] + ctl->cross_iter[1];
      if (wait_until (&ctl->cross_done, PROGRESS_LIMIT_MS))
        break;
      after = ctl->cross_iter[0] + ctl->cross_iter[1];
      if (after != before)
        continue;

      if (ctl->cross_iter[0] < CROSS_ITERATIONS
          && ctl->cross_iter[1] < CROSS_ITERATIONS)
        printf ("%s: both threads stand still after %lu and %lu rounds\n",
                what, ctl->cross_iter[0], ctl->cross_iter[1]);
      else if (ctl->cross_iter[0] < CROSS_ITERATIONS)
        printf ("%s: thread 0 stands still after %lu rounds, thread 1 did %lu\n",
                what, ctl->cross_iter[0], ctl->cross_iter[1]);
      else if (ctl->cross_iter[1] < CROSS_ITERATIONS)
        printf ("%s: thread 1 stands still after %lu rounds, thread 0 did %lu\n",
                what, ctl->cross_iter[1], ctl->cross_iter[0]);
      else
        printf ("%s: both threads ended but the last copy did not finish\n",
                what);
      ctl->quit = 1;
      return 0;
    }

  if (ctl->cross_failures != 0)
    {
      printf ("%s: the copies failed %d times, %d\n", what,
              ctl->cross_failures, ctl->cross_result);
      ctl->quit = 1;
      return 0;
    }
  if (ctl->cross_iter[0] != CROSS_ITERATIONS
      || ctl->cross_iter[1] != CROSS_ITERATIONS)
    {
      printf ("%s: the threads copied %lu and %lu times, not %d\n", what,
              ctl->cross_iter[0], ctl->cross_iter[1], CROSS_ITERATIONS);
      ctl->quit = 1;
      return 0;
    }
  if (!((ctl->cross_value[0] == PAGE_VALUE (0)
         && ctl->cross_value[1] == PAGE_VALUE (0))
        || (ctl->cross_value[0] == PAGE_VALUE (vm_page_size)
            && ctl->cross_value[1] == PAGE_VALUE (vm_page_size))))
    {
      printf ("%s: the pages hold %lx and %lx\n", what, ctl->cross_value[0],
              ctl->cross_value[1]);
      ctl->quit = 1;
      return 0;
    }
  ctl->quit = 1;
  return 1;
}

int
main (int argc, char *argv[], int envc, char *envp[])
{
  if (cross_case ())
    printf ("two copies which cross: both threads ended\n");
  else
    FAILURE ("a thread which copies a page did not end");

  return 0;
}
