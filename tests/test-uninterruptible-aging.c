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
 * Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA 02111-1307 USA
 */

/*
 * A thread which has computed for a while has a poor priority.  When it is
 * woken from an uninterruptible wait, it must get the processor after a while
 * even though other threads compute with a better one: the priority of a thread
 * on the run queue gets better with the time it waits there.  Here the wait is
 * for a page which the thread wires, and which this task supplies.
 */

#include <syscalls.h>
#include <testlib.h>

#include <mach/std_types.h>
#include <mach/mach_types.h>
#include <mach/memory_object.h>
#include <mach/thread_info.h>
#include <mach/vm_wire.h>

#include <mach.user.h>
#include <mach_host.user.h>
#include <mach_port.user.h>

#define OBJECT_INIT		2200
#define OBJECT_DATA_REQUEST	2203

#define COMPUTE		3000	/* milliseconds */
#define LIMIT		10000	/* milliseconds */
#define STEP		100	/* milliseconds */
#define OTHERS		4
#define WORSE		10	/* than the others' base priority */

static vm_address_t region;
static volatile int wire, wired, compete, stop;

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

/* Wait for the message ID for the pager of OBJECT, return the control port.  */
static mach_port_t
object_message (mach_port_t object, int id)
{
  union
  {
    mach_msg_header_t header;
    char space[256];
  } message;
  char *cursor = message.space + sizeof message.header;
  int err;

  err = mach_msg (&message.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
                  sizeof message, object, LIMIT, MACH_PORT_NULL);
  ASSERT_RET (err, "mach_msg receive");
  ASSERT (message.header.msgh_id == id, "another message for the pager");
  return *(mach_port_t *) next_item (&cursor);
}

static void
wirer (void *arg)
{
  int err;

  while (!wire)
    ;
  err = vm_wire (host_priv (), mach_task_self (), region, vm_page_size,
                 VM_PROT_READ);
  ASSERT_RET (err, "vm_wire");
  wired = 1;
  while (1)
    msleep (1000);
}

static void
other (void *arg)
{
  while (!compete)
    msleep (10);
  while (!stop)
    ;
  while (1)
    msleep (1000);
}

static integer_t
run_state (thread_t thread)
{
  struct thread_basic_info info;
  mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;
  int err = thread_info (thread, THREAD_BASIC_INFO, (thread_info_t) &info,
                         &count);

  ASSERT_RET (err, "thread_info");
  return info.run_state;
}

static void
priorities (thread_t thread, struct thread_sched_info *info)
{
  mach_msg_type_number_t count = THREAD_SCHED_INFO_COUNT;
  int err = thread_info (thread, THREAD_SCHED_INFO, (thread_info_t) info,
                         &count);

  ASSERT_RET (err, "thread_info");
}

int
main (int argc, char *argv[], int envc, char *envp[])
{
  struct thread_sched_info info, best;
  mach_port_t task = mach_task_self (), object, control;
  thread_t thread, others[OTHERS];
  int err, i, waited;

  err = mach_port_allocate (task, MACH_PORT_RIGHT_RECEIVE, &object);
  ASSERT_RET (err, "mach_port_allocate");
  err = mach_port_insert_right (task, object, object, MACH_MSG_TYPE_MAKE_SEND);
  ASSERT_RET (err, "mach_port_insert_right");
  err = vm_map (task, &region, vm_page_size, 0, TRUE, object, 0, FALSE,
                VM_PROT_READ, VM_PROT_READ, VM_INHERIT_NONE);
  ASSERT_RET (err, "vm_map");
  control = object_message (object, OBJECT_INIT);
  err = memory_object_ready (control, FALSE, MEMORY_OBJECT_COPY_NONE);
  ASSERT_RET (err, "memory_object_ready");

  /* All threads have to be there before the wiring starts, which keeps the map
     of the task locked until it has got the page.  */
  for (i = 0; i < OTHERS; i++)
    others[i] = test_thread_start (task, other, 0);
  thread = test_thread_start (task, wirer, 0);
  priorities (thread, &info);
  err = thread_priority (thread, info.base_priority + WORSE, FALSE);
  ASSERT_RET (err, "thread_priority");
  msleep (COMPUTE);

  /* It asks for the page and waits.  The others have the processors when the
     page comes.  */
  wire = 1;
  control = object_message (object, OBJECT_DATA_REQUEST);
  for (waited = 0; run_state (thread) != TH_STATE_UNINTERRUPTIBLE; waited++)
    {
      ASSERT (waited < LIMIT / 10, "the thread does not wait for the page");
      msleep (10);
    }
  compete = 1;
  msleep (50);
  err = memory_object_data_unavailable (control, 0, vm_page_size);
  ASSERT_RET (err, "memory_object_data_unavailable");

  for (waited = 0; !wired && waited < LIMIT; waited += STEP)
    {
      msleep (STEP);
      if (waited % 1000 != 0)
        continue;
      priorities (others[0], &best);
      for (i = 1; i < OTHERS; i++)
        {
          priorities (others[i], &info);
          if (info.cur_priority < best.cur_priority)
            best = info;
        }
      priorities (thread, &info);
      printf ("after %d ms: priority %d, the best of the others %d\n",
              waited + STEP, info.cur_priority, best.cur_priority);
    }
  ASSERT (wired, "a thread which is ready to run does not get a processor");
  stop = 1;
  printf ("it ran again after at most %d ms\n", waited);
  return 0;
}
