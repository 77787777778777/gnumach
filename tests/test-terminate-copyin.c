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

/* A thread which waits for a page inside the kernel, not in a copy: it
   sends a message whose data lie in a page whose pager does not answer, or
   it receives a message into such a page.  The page never comes, so the
   thread waits in the kernel's copy of the data.  Ending the task from
   outside (task_terminate) must return in 5 seconds, and so must the task
   ending itself while another of its threads waits so.

   Every wait here has a time limit, so that a kernel which does not return
   says so in a sentence instead of stopping the test.  The cases are all run
   and counted: the test fails at the end if any of them failed.  */

#include <syscalls.h>
#include <testlib.h>

#include <mach/machine/vm_param.h>
#include <mach/mach_types.h>
#include <mach/memory_object.h>
#include <mach/message.h>
#include <mach/task_info.h>

#include <gnumach.user.h>
#include <mach.user.h>
#include <mach_host.user.h>
#include <mach_port.user.h>

#define OBJECT_INIT		2200
#define OBJECT_DATA_REQUEST	2203

#define KERNEL_CALL(call) do {                  \
    kern_return_t kr_ = (call);                 \
    ASSERT_RET (kr_, #call);                    \
  } while (0)

/* What the child task of a case does.  */
enum work
{
  WORK_SEND,		/* sends a message whose data lie in the page */
  WORK_RECV,		/* receives a message into the page */
  WORK_SELF,		/* another thread waits so; the task ends itself */
};

/* The page which the test task and the child task share.  */
struct control
{
  volatile int init_done;	/* the pager has said memory_object_ready */
  volatile int asked;		/* the pager was asked for the page */
  volatile unsigned int requests;

  volatile int terminate_done;
  volatile int terminate_result;
  volatile int worker_done;
  volatile int worker_result;
};

static struct control *ctl;

/* Vars of the child task.  */
static mach_port_t object;	/* the pager port of the object */
static vm_address_t page_address;	/* the page whose pager does not answer */
static vm_address_t send_message;	/* a message which reaches into it */
static mach_port_t send_target;	/* where the send goes */
static mach_port_t recv_port;	/* where the message to receive waits */

/* Vars of the parent task.  */
static task_t stopped_task;
static int failures;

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

/* Be the pager of the page: say the object is ready, and never give the
   page.  Tell the parent when it is asked for it.  */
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
      char *cursor;

      mr = mach_msg (&message.header, MACH_RCV_MSG, 0, sizeof message,
                     object, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
      if (mr != MACH_MSG_SUCCESS)
        FAILURE ("the pager cannot receive");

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
          /* Keep the page back for ever.  */
          ctl->requests++;
          ctl->asked = 1;
        }
      else
        FAILURE ("an unexpected message for the pager");
    }
  return;
}

/* Send a message which begins in ordinary memory and reaches into the page
   which never comes: the copy of the message into the kernel faults there.  */
static void
send_worker (void *arg)
{
  mach_msg_return_t mr;

  memset ((void *) send_message, 0, 16);
  mr = mach_msg ((mach_msg_header_t *) send_message, MACH_SEND_MSG, 64, 0,
                 MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
  ctl->worker_result = mr;
  ctl->worker_done = 1;
  thread_terminate (mach_thread_self ());
}

/* Receive a message into the page which never comes.  */
static void
recv_worker (void *arg)
{
  mach_msg_return_t mr;

  mr = mach_msg ((mach_msg_header_t *) page_address, MACH_RCV_MSG, 0, 512,
                 recv_port, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
  ctl->worker_result = mr;
  ctl->worker_done = 1;
  thread_terminate (mach_thread_self ());
}

/* Put a message into RECV_PORT from ordinary memory.  */
static void
queue_message (void)
{
  struct
  {
    mach_msg_header_t header;
    mach_msg_type_t type;
    char data[32];
  } msg;
  mach_msg_return_t mr;

  memset (&msg, 0, sizeof msg);
  msg.header.msgh_bits = MACH_MSGH_BITS (MACH_MSG_TYPE_MAKE_SEND, 0);
  msg.header.msgh_remote_port = recv_port;
  msg.header.msgh_size = sizeof msg;
  msg.header.msgh_id = 9;
  msg.type.msgt_name = MACH_MSG_TYPE_CHAR;
  msg.type.msgt_size = 8;
  msg.type.msgt_number = sizeof msg.data;
  msg.type.msgt_inline = TRUE;
  memset (msg.data, 0x5A, sizeof msg.data);

  mr = mach_msg (&msg.header, MACH_SEND_MSG, sizeof msg, 0, MACH_PORT_NULL,
                 MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
  ASSERT (mr == MACH_MSG_SUCCESS, "cannot send the message to receive");
}

/* Set the child task up: make the object and its pager, map the page, then
   do WORK.  */
static void
child_setup (void *arg)
{
  unsigned int work = (unsigned int) (uintptr_t) arg;
  mach_port_t self = mach_task_self ();
  vm_address_t region = 0;
  vm_address_t where;
  unsigned int i;

  KERNEL_CALL (mach_port_allocate (self, MACH_PORT_RIGHT_RECEIVE, &object));
  KERNEL_CALL (mach_port_insert_right (self, object, object,
                                       MACH_MSG_TYPE_MAKE_SEND));
  /* A page of our own just before the page whose pager never answers, so
     that a message can begin in the first and reach into the second.  */
  KERNEL_CALL (vm_allocate (self, &region, 2 * vm_page_size, TRUE));
  KERNEL_CALL (vm_deallocate (self, region + vm_page_size, vm_page_size));
  where = region + vm_page_size;
  KERNEL_CALL (vm_map (self, &where, vm_page_size, 0, FALSE, object, 0, FALSE,
                       VM_PROT_READ | VM_PROT_WRITE,
                       VM_PROT_READ | VM_PROT_WRITE, VM_INHERIT_NONE));
  page_address = where;
  send_message = where - 16;

  if (work == WORK_SEND || work == WORK_SELF)
    {
      KERNEL_CALL (mach_port_allocate (self, MACH_PORT_RIGHT_RECEIVE,
                                       &send_target));
    }
  if (work == WORK_RECV)
    {
      KERNEL_CALL (mach_port_allocate (self, MACH_PORT_RIGHT_RECEIVE,
                                       &recv_port));
      queue_message ();
    }

  test_thread_start (self, pager, 0);
  for (i = 0; i < 1000 && !ctl->init_done; i++)
    msleep (10);
  ASSERT (ctl->init_done, "the pager has not said that it is ready");

  if (work == WORK_SEND)
    test_thread_start (self, send_worker, 0);
  else if (work == WORK_RECV)
    test_thread_start (self, recv_worker, 0);
  else
    {
      /* Another thread waits for the page in a message send; this task
         ends itself while it does.  */
      test_thread_start (self, send_worker, 0);
      for (i = 0; i < 1000 && !ctl->asked; i++)
        msleep (10);
      ASSERT (ctl->asked, "the pager was not asked for the page");
      KERNEL_CALL (task_terminate (mach_task_self ()));
    }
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

/* Whether TASK is there.  When it has gone, its port is dead, or it is no
   longer that of a task.  */
static int
is_there (task_t task)
{
  struct task_basic_info info;
  mach_msg_type_number_t count = TASK_BASIC_INFO_COUNT;

  return ! task_info (task, TASK_BASIC_INFO, (task_info_t) &info, &count);
}

static void
terminate_in_thread (void *arg)
{
  ctl->terminate_result = task_terminate (stopped_task);
  ctl->terminate_done = 1;
  thread_terminate (mach_thread_self ());
}

/* Make a shared page of this task and start a child task which does WORK;
   the fields of the page are the control.  */
static task_t
start_child (unsigned int work)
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
  test_thread_start (child, child_setup, (void *) (uintptr_t) work);
  return child;
}

/* task_terminate of a child task from outside, while its thread waits for
   the page in the kernel.  */
static int
terminate_case (unsigned int work, const char *what)
{
  task_t child = start_child (work);

  if (!wait_until (&ctl->asked, 10000))
    {
      printf ("%s: the pager was not asked for the page\n", what);
      failures++;
      return 0;
    }
  stopped_task = child;
  test_thread_start (mach_task_self (), terminate_in_thread, 0);
  if (!wait_until (&ctl->terminate_done, 5000))
    {
      printf ("%s: task_terminate did not return in 5 seconds\n", what);
      failures++;
      return 0;
    }
  if (ctl->terminate_result != KERN_SUCCESS)
    {
      printf ("%s: task_terminate failed, %d\n", what, ctl->terminate_result);
      failures++;
      return 0;
    }
  if (is_there (child))
    {
      msleep (100);
      if (is_there (child))
        {
          printf ("%s: the task is still there after task_terminate\n", what);
          failures++;
          return 0;
        }
    }
  return 1;
}

/* A task ends itself while one of its threads waits for the page; it must
   be gone within 5 seconds.  */
static int
self_case (const char *what)
{
  task_t child = start_child (WORK_SELF);
  unsigned int waited = 0;

  if (!wait_until (&ctl->asked, 10000))
    {
      printf ("%s: the pager was not asked for the page\n", what);
      failures++;
      return 0;
    }
  while (is_there (child) && waited < 5000)
    {
      msleep (50);
      waited += 50;
    }
  if (is_there (child))
    {
      printf ("%s: the task is still there after 5 seconds\n", what);
      failures++;
      return 0;
    }
  return 1;
}

int
main (int argc, char *argv[], int envc, char *envp[])
{
  failures = 0;

  /* a. a message sent whose data lie in the page which never comes.  */
  if (terminate_case (WORK_SEND,
                      "send buffer, task_terminate from outside"))
    printf ("send buffer, task_terminate from outside: the task was ended\n");

  /* b. a message received into that page.  */
  if (terminate_case (WORK_RECV,
                      "receive buffer, task_terminate from outside"))
    printf ("receive buffer, task_terminate from outside: the task was "
            "ended\n");

  /* c. a task which ends itself while its thread waits so.  */
  if (self_case ("send buffer, the task ends itself"))
    printf ("send buffer, the task ends itself: the task is gone\n");

  ASSERT (failures == 0, "a case did not pass");
  return 0;
}
