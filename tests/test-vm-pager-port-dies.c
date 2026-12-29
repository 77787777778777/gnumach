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

/* The port of a memory object belongs to its pager, which can destroy it at
   any time.  If another processor removes the last mapping of the object at
   that moment, the kernel must not count on the port being alive: then it
   stops in an assertion.  */

#include <syscalls.h>
#include <testlib.h>

#include <mach/machine/vm_param.h>
#include <mach/mach_types.h>

#include <gnumach.user.h>
#include <mach.user.h>
#include <mach_host.user.h>
#include <mach_port.user.h>

#define OBJECTS	10000
#define DELAYS	2000		/* turns of a loop */

#define KERNEL_CALL(call) do {                  \
    kern_return_t kr_ = (call);                 \
    ASSERT_RET (kr_, #call);                    \
  } while (0)

static mach_port_t object;
static volatile int number;	/* of the object which ends now */
static volatile int destroyed;	/* the last one whose port is gone */

static void
delay (int count)
{
  volatile int turns;

  for (turns = 0; turns < count; turns++)
    ;
}

/* The pager: destroy the port of each object.  */
static void
destroy_ports (void *arg)
{
  int now;

  for (;;)
    {
      now = number;
      if (now == destroyed)
        continue;
      delay (now % DELAYS - DELAYS / 2);
      KERNEL_CALL (mach_port_mod_refs (mach_task_self (), object,
                                       MACH_PORT_RIGHT_RECEIVE, -1));
      destroyed = now;
    }
}

int
main (int argc, char *argv[], int envc, char *envp[])
{
  mach_port_t task = mach_task_self ();
  host_basic_info_data_t host;
  mach_msg_type_number_t count = HOST_BASIC_INFO_COUNT;
  int i;

  KERNEL_CALL (host_info (mach_host_self (), HOST_BASIC_INFO,
                          (host_info_t) &host, &count));
  if (host.avail_cpus < 2)
    {
      printf ("one processor only, nothing to race with\n");
      return 0;
    }
  test_thread_start (task, destroy_ports, 0);

  for (i = 1; i <= OBJECTS; i++)
    {
      vm_address_t address = 0;

      KERNEL_CALL (mach_port_allocate (task, MACH_PORT_RIGHT_RECEIVE,
                                       &object));
      KERNEL_CALL (mach_port_insert_right (task, object, object,
                                           MACH_MSG_TYPE_MAKE_SEND));
      KERNEL_CALL (vm_map (task, &address, vm_page_size, 0, TRUE, object, 0,
                           FALSE, VM_PROT_READ, VM_PROT_READ,
                           VM_INHERIT_NONE));

      /* The port goes a little earlier or later than the mapping.  */
      number = i;
      delay (DELAYS / 2 - i % DELAYS);
      KERNEL_CALL (vm_deallocate (task, address, vm_page_size));
      while (destroyed != i)
        ;
      KERNEL_CALL (mach_port_mod_refs (task, object, MACH_PORT_RIGHT_DEAD_NAME,
                                       -1));
    }
  printf ("%d objects ended while their ports were destroyed\n", OBJECTS);
  return 0;
}
