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
 * A thread sends the same shared memory again and again, and changes its
 * first page before each message.  So each copy gets an object of its own,
 * which the kernel puts between the previous copy and the memory.  At that
 * time another thread looks at the previous copy for the first time: its
 * page faults have to find their way to the memory all the same.
 */

#include <testlib.h>
#include <syscalls.h>
#include <mach.user.h>
#include <mach_host.user.h>
#include <mach_port.user.h>

#define PAIRS	2	/* of a sender and a receiver */
#define PAGES	16
#define ROUNDS	10000
#define SPREAD	512	/* of the time between the two threads, in loops */
#define LIMIT	1000	/* of 10 ms, without a new copy */

struct pair
{
  mach_port_t port;
  vm_address_t area;
  volatile unsigned int seen;	/* copies which the receiver looked at */
};

struct memory_message
{
  mach_msg_header_t head;
  mach_msg_type_long_t type;
  vm_address_t address;
};

static struct pair pairs[PAIRS];

static volatile unsigned int *page_of(vm_address_t area, unsigned int page)
{
  return (volatile unsigned int *)(area + page * vm_page_size);
}

static void sender(void *arg)
{
  struct pair *pair = arg;
  struct memory_message message;
  unsigned int round;
  int err;

  for (round = 1; round <= ROUNDS; round++)
    {
      /* The receiver has just taken the previous copy, or is about to.  */
      for (volatile unsigned int delay = round % SPREAD; delay > 0; delay--)
        ;

      *page_of(pair->area, 0) = round;

      memset(&message, 0, sizeof message);
      message.head.msgh_bits = MACH_MSGH_BITS_COMPLEX
        | MACH_MSGH_BITS(MACH_MSG_TYPE_MAKE_SEND, 0);
      message.head.msgh_size = sizeof message;
      message.head.msgh_remote_port = pair->port;
      message.type.msgtl_header.msgt_longform = TRUE;
      message.type.msgtl_name = MACH_MSG_TYPE_INTEGER_32;
      message.type.msgtl_size = 32;
      message.type.msgtl_number = PAGES * vm_page_size / 4;
      message.address = pair->area;
      err = mach_msg(&message.head, MACH_SEND_MSG, sizeof message, 0,
                     MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
      ASSERT_RET(err, "sending the memory");
    }

  while (1)
    msleep(1000);
}

static void receiver(void *arg)
{
  struct pair *pair = arg;
  struct memory_message message;
  unsigned int round, page, value, expected;
  int err;

  for (round = 1; round <= ROUNDS; round++)
    {
      err = mach_msg(&message.head, MACH_RCV_MSG, 0, sizeof message,
                     pair->port, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
      ASSERT_RET(err, "receiving the memory");

      for (page = 0; page < PAGES; page++)
        {
          value = *page_of(message.address, page);
          expected = page ? page : round;
          if (value != expected)
            {
              printf("copy %u, page %u: %u instead of %u\n",
                     round, page, value, expected);
              FAILURE("a copy differs from the memory");
            }
        }

      err = syscall_vm_deallocate(mach_task_self(), message.address,
                                  PAGES * vm_page_size);
      ASSERT_RET(err, "vm_deallocate");
      pair->seen = round;
    }

  while (1)
    msleep(1000);
}

int main(int argc, char *argv[], int envc, char *envp[])
{
  vm_size_t size = PAGES * vm_page_size;
  unsigned int before = 0, now = 0, still = 0;
  host_basic_info_data_t info;
  mach_msg_type_number_t count = HOST_BASIC_INFO_COUNT;
  task_t child;
  int i, err;

  err = host_info(mach_host_self(), HOST_BASIC_INFO, (host_info_t)&info,
                  &count);
  ASSERT_RET(err, "host_info");
  if (info.avail_cpus < 2)
    {
      printf("only one processor, no copy during a page fault\n");
      return 0;
    }

  for (i = 0; i < PAIRS; i++)
    {
      err = vm_allocate(mach_task_self(), &pairs[i].area, size, TRUE);
      ASSERT_RET(err, "vm_allocate");
      for (unsigned int page = 0; page < PAGES; page++)
        *page_of(pairs[i].area, page) = page;
      err = vm_inherit(mach_task_self(), pairs[i].area, size,
                       VM_INHERIT_SHARE);
      ASSERT_RET(err, "vm_inherit");

      err = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
                               &pairs[i].port);
      ASSERT_RET(err, "mach_port_allocate");
      err = mach_port_set_qlimit(mach_task_self(), pairs[i].port, 1);
      ASSERT_RET(err, "mach_port_set_qlimit");
    }

  /* From now on the memory is shared, and its copies have copy objects.  */
  err = task_create(mach_task_self(), TRUE, &child);
  ASSERT_RET(err, "task_create");

  for (i = 0; i < PAIRS; i++)
    {
      test_thread_start(mach_task_self(), receiver, &pairs[i]);
      test_thread_start(mach_task_self(), sender, &pairs[i]);
    }

  while (now < PAIRS * ROUNDS)
    {
      msleep(10);
      for (i = 0, now = 0; i < PAIRS; i++)
        now += pairs[i].seen;
      still = now == before ? still + 1 : 0;
      before = now;
      ASSERT(still < LIMIT, "the threads do not get on");
    }

  printf("%u copies of %d pages, all right\n", now, PAGES);
  return 0;
}
