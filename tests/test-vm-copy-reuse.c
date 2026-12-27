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

/*
 * Programs and libraries are mapped as copies of their file.  All copies can
 * use the same copy object until somebody changes the file, also those which
 * are made while a page fault in an older copy waits for its page.  If each
 * of them gets an object of its own, then every later page fault in an old
 * copy has to look through all of these.
 */

#include <testlib.h>
#include <syscalls.h>

#include <mach/memory_object.h>
#include <mach_debug/vm_info.h>

#include <mach.user.h>
#include <mach_debug.user.h>
#include <mach_port.user.h>

#define OBJECT_INIT		2200
#define OBJECT_DATA_REQUEST	2203

#define COPIES	16
#define PAGES	(COPIES + 1)
#define CHANGED	1000

#define KERNEL_CALL(call) do {                  \
    kern_return_t kr_ = (call);                 \
    ASSERT_RET (kr_, #call);                    \
  } while (0)

/* Wait until CONDITION is true.  */
#define WAIT_FOR(condition, what) do {          \
    for (int left_ = 2000; !(condition); left_--) \
      {                                         \
        ASSERT (left_ > 0, what);               \
        msleep (10);                            \
      }                                         \
  } while (0)

struct data_request
{
  mach_msg_header_t head;
  mach_msg_type_t control_type;
  mach_port_t control;
  mach_msg_type_t offset_type;
  vm_offset_t offset;
  mach_msg_type_t length_type;
  vm_size_t length;
};

static mach_port_t object;
/* The pager keeps the requests for pages until it may answer.  */
static volatile int answer;
static volatile unsigned int asked, read;

static vm_address_t copies[COPIES];
static volatile unsigned int values[PAGES];

static volatile unsigned int *
page_of (vm_address_t area, unsigned int page)
{
  return (volatile unsigned int *) (area + page * vm_page_size);
}

static void
supply (mach_port_t control, vm_offset_t offset, vm_size_t length)
{
  vm_address_t data;

  KERNEL_CALL (vm_allocate (mach_task_self (), &data, length, TRUE));
  for (vm_offset_t done = 0; done < length; done += vm_page_size)
    *(unsigned int *) (data + done) = (offset + done) / vm_page_size + 1;
  KERNEL_CALL (memory_object_data_supply (control, offset, data, length, TRUE,
                                          VM_PROT_NONE, FALSE,
                                          MACH_PORT_NULL));
}

static void
pager (void *arg)
{
  static struct data_request waiting[PAGES];
  unsigned int count = 0;
  union
  {
    struct data_request request;
    char space[512];
  } message;
  kern_return_t err;

  for (;;)
    {
      err = mach_msg (&message.request.head, MACH_RCV_MSG | MACH_RCV_TIMEOUT,
                      0, sizeof message, object, 10, MACH_PORT_NULL);
      if (err == KERN_SUCCESS)
        switch (message.request.head.msgh_id)
          {
          case OBJECT_INIT:
            KERNEL_CALL (memory_object_ready (message.request.control, FALSE,
                                              MEMORY_OBJECT_COPY_DELAY));
            break;

          case OBJECT_DATA_REQUEST:
            ASSERT (count < PAGES, "too many requests");
            waiting[count++] = message.request;
            asked++;
            break;

          default:
            printf ("message %d\n", message.request.head.msgh_id);
            FAILURE ("an unexpected message for the pager");
          }
      else
        ASSERT (err == MACH_RCV_TIMED_OUT, "receive for the pager");

      while (answer && count > 0)
        {
          count--;
          supply (waiting[count].control, waiting[count].offset,
                  waiting[count].length);
        }
    }
}

static vm_address_t
map (boolean_t copy)
{
  vm_address_t address = 0;

  KERNEL_CALL (vm_map (mach_task_self (), &address, PAGES * vm_page_size, 0,
                       TRUE, object, 0, copy, VM_PROT_READ | VM_PROT_WRITE,
                       VM_PROT_READ | VM_PROT_WRITE, VM_INHERIT_NONE));
  return address;
}

static rpc_vm_offset_t
object_at (vm_address_t address)
{
  vm_region_info_t info;
  mach_port_t name;

  KERNEL_CALL (mach_vm_region_info (mach_task_self (), address, &info, &name));
  if (MACH_PORT_VALID (name))
    KERNEL_CALL (mach_port_deallocate (mach_task_self (), name));
  return info.vri_object;
}

/* Read page PAGE of a copy, the last page of the first copy.  */
static void
reader (void *arg)
{
  unsigned int page = (uintptr_t) arg;

  values[page] = *page_of (copies[page % COPIES], page);
  __sync_fetch_and_add (&read, 1);
  while (1)
    msleep (1000);
}

/* Start a thread which reads PAGE, and return when it waits for the pager.  */
static void
start_reader (unsigned int page)
{
  unsigned int before = asked;

  test_thread_start (mach_task_self (), reader, (void *) (uintptr_t) page);
  WAIT_FOR (asked != before, "nobody asked for the page");
}

int
main (int argc, char *argv[], int envc, char *envp[])
{
  vm_address_t shared, later;
  unsigned int i, count = 1;

  KERNEL_CALL (mach_port_allocate (mach_task_self (),
                                   MACH_PORT_RIGHT_RECEIVE, &object));
  KERNEL_CALL (mach_port_insert_right (mach_task_self (), object, object,
                                       MACH_MSG_TYPE_MAKE_SEND));
  test_thread_start (mach_task_self (), pager, 0);

  for (i = 0; i < COPIES; i++)
    {
      copies[i] = map (TRUE);
      start_reader (i);
    }
  for (i = 1; i < COPIES; i++)
    count += object_at (copies[i]) != object_at (copies[i - 1]);
  printf ("%d copies made during page faults use %u copy objects\n",
          COPIES, count);

  answer = 1;
  WAIT_FOR (read == COPIES, "a page did not arrive");
  answer = 0;
  for (i = 0; i < COPIES; i++)
    ASSERT (values[i] == i + 1, "a copy has a wrong page");

  /* A changed page is a difference, page fault or not.  */
  shared = map (FALSE);
  start_reader (COPIES);
  *page_of (shared, 0) = CHANGED;
  later = map (TRUE);
  ASSERT (object_at (later) != object_at (copies[COPIES - 1]),
          "a copy of the changed memory uses the old copy object");
  ASSERT (*page_of (later, 0) == CHANGED, "a new copy lacks the change");
  for (i = 0; i < COPIES; i++)
    ASSERT (*page_of (copies[i], 0) == 1, "an old copy was changed");

  answer = 1;
  WAIT_FOR (read == PAGES, "the last page did not arrive");
  ASSERT (values[COPIES] == PAGES, "a copy has a wrong last page");
  ASSERT (*page_of (later, COPIES) == PAGES, "a new copy has a wrong page");

  ASSERT (count == 1, "unchanged copies do not share their copy object");
  return 0;
}
