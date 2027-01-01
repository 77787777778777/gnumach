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
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with the program ; if not, write to the Free Software
 * Foundation, Inc., 675 Mass Ave, Cambridge, MA 02139, USA.
 */

/*
 * The memory of a task is there again when its port has died, or when the
 * task_terminate of somebody else has returned.  Who has waited for the end
 * of the task may need the memory at once.
 */

#include <syscalls.h>
#include <testlib.h>

#include <mach/message.h>
#include <mach/notify.h>
#include <mach/mach_types.h>
#include <mach.user.h>
#include <mach_port.user.h>

#define ROUNDS		20
#define SIZE		(32 * 1024 * 1024)	/* what each child uses */
#define END_TIMEOUT	10000	/* milliseconds for a task to end */

/* So many pages can be missing for other reasons.  There can also be more free
   ones than before, so this has to be a signed number.  */
#define OTHERS		((long) (SIZE / vm_page_size / 8))

/* A page which a child shares with us.  */
static volatile int *ready;

/* Set by the parent before the child is created, which gets a copy.  */
static int by_itself;

static void child_main(void *arg)
{
	vm_address_t region = 0;
	int err;

	err = vm_allocate(mach_task_self(), &region, SIZE, TRUE);
	ASSERT_RET(err, "vm_allocate");
	for (vm_size_t offset = 0; offset < SIZE; offset += vm_page_size)
		*(volatile char *) (region + offset) = 1;
	*ready = 1;
	while (!by_itself)
		msleep(1000);
	for (;;)
		task_terminate(mach_task_self());
}

static long free_pages(void)
{
	vm_statistics_data_t stat;
	int err = vm_statistics(mach_task_self(), &stat);

	ASSERT_RET(err, "vm_statistics");
	return stat.free_count;
}

/* One child.  Return how many of its pages are not there when we know that it
   has ended.  */
static long one_round(mach_port_t notify)
{
	mach_dead_name_notification_t msg;
	mach_port_t previous;
	thread_t thread;
	task_t child;
	long before, missing;
	int err;

	*ready = 0;
	before = free_pages();
	err = task_create(mach_task_self(), TRUE, &child);
	ASSERT_RET(err, "task_create");
	err = mach_port_request_notification(mach_task_self(), child,
					     MACH_NOTIFY_DEAD_NAME, 1, notify,
					     MACH_MSG_TYPE_MAKE_SEND_ONCE,
					     &previous);
	ASSERT_RET(err, "mach_port_request_notification");
	thread = test_thread_start(child, child_main, 0);

	if (!by_itself) {
		while (!*ready)
			msleep(1);
		err = task_terminate(child);
		missing = before - free_pages();
		ASSERT_RET(err, "task_terminate");
	}
	err = mach_msg(&msg.not_header, MACH_RCV_MSG | MACH_RCV_TIMEOUT,
		       0, sizeof msg, notify, END_TIMEOUT, MACH_PORT_NULL);
	if (by_itself)
		missing = before - free_pages();
	ASSERT_RET(err, "the task did not end");
	ASSERT(msg.not_header.msgh_id == MACH_NOTIFY_DEAD_NAME
	       && msg.not_port == child, "unexpected notification");
	ASSERT(*ready, "the child did not do its work");

	/* The name of the task and the one the notification added.  */
	err = mach_port_destroy(mach_task_self(), child);
	ASSERT_RET(err, "mach_port_destroy");
	err = mach_port_deallocate(mach_task_self(), thread);
	ASSERT_RET(err, "mach_port_deallocate");

	/* In the end it has to be there in any case.  */
	for (int i = 0; before - free_pages() > OTHERS; i++) {
		ASSERT(i < 1000, "the memory of the task is lost");
		msleep(10);
	}
	return missing;
}

int main(int argc, char *argv[], int envc, char *envp[])
{
	vm_address_t page = 0;
	mach_port_t notify;
	int err, late = 0;

	err = vm_allocate(mach_task_self(), &page, vm_page_size, TRUE);
	ASSERT_RET(err, "vm_allocate");
	err = vm_inherit(mach_task_self(), page, vm_page_size,
			 VM_INHERIT_SHARE);
	ASSERT_RET(err, "vm_inherit");
	ready = (volatile int *) page;
	err = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
				 &notify);
	ASSERT_RET(err, "mach_port_allocate");

	for (by_itself = 0; by_itself <= 1; by_itself++) {
		int rounds = 0;
		long most = 0;

		for (int i = 0; i < ROUNDS; i++) {
			long missing = one_round(notify);

			if (missing > OTHERS)
				rounds++;
			if (missing > most)
				most = missing;
		}
		printf("%s: after %d of %d ends the memory was not there yet,"
		       " up to %ld KB\n",
		       by_itself ? "a task which ends itself"
		       : "a task which another one ends",
		       rounds, ROUNDS, most * (long) (vm_page_size / 1024));
		late += rounds;
	}
	ASSERT(late == 0, "a task has ended, but its memory is still in use");
	return 0;
}
