/*
 *  Copyright (C) 2024 Free Software Foundation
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
 * Receive messages into buffers which are unmapped, read-only, not yet
 * touched, or only partly usable.  A bare header can be copied out by
 * other code than a longer message, so each case runs with both.
 */

#include <syscalls.h>
#include <testlib.h>

#include <mach/machine/vm_param.h>
#include <mach/std_types.h>
#include <mach/mach_types.h>
#include <mach/message.h>

#include <mach.user.h>
#include <mach_port.user.h>

#define DATA_LEN 32
#define MSG_ID 4711

struct test_msg
{
  mach_msg_header_t header;
  mach_msg_type_t type;
  char data[DATA_LEN];
};

static mach_port_t queue;	/* the messages under test wait here */
static mach_port_t carried;	/* a right for this travels with them */
static mach_port_t server;	/* answers requests */
static mach_port_t client;	/* receives the answers */

static void fill(struct test_msg *msg, mach_msg_size_t size)
{
  memset(msg, 0, sizeof *msg);
  msg->header.msgh_size = size;
  msg->header.msgh_id = MSG_ID;
  if (size > sizeof msg->header)
    {
      msg->type.msgt_name = MACH_MSG_TYPE_CHAR;
      msg->type.msgt_size = 8;
      msg->type.msgt_number = DATA_LEN;
      msg->type.msgt_inline = TRUE;
    }
}

static mach_msg_return_t receive(vm_address_t buf, mach_msg_size_t rcv_size,
				 mach_port_t port)
{
  return mach_msg((mach_msg_header_t *) buf,
		  MACH_RCV_MSG | MACH_RCV_TIMEOUT,
		  0, rcv_size, port, 0, MACH_PORT_NULL);
}

static void expect_empty(mach_port_t port)
{
  struct test_msg msg;

  ASSERT(receive((vm_address_t) &msg, sizeof msg, port) == MACH_RCV_TIMED_OUT,
	 "a message stayed queued");
}

/* Queue a message of SIZE bytes, receive it into BUF and expect WANT.  The
   message has to be gone afterwards.  Return the number of send rights for
   the carried port which the receive left us with, and drop them.  */
static mach_port_urefs_t deliver(vm_address_t buf, mach_msg_size_t size,
				 mach_msg_size_t rcv_size,
				 mach_msg_return_t want, const char *what)
{
  struct test_msg msg;
  mach_port_urefs_t refs;
  kern_return_t err;

  fill(&msg, size);
  msg.header.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MAKE_SEND,
					MACH_MSG_TYPE_MAKE_SEND);
  msg.header.msgh_remote_port = queue;
  msg.header.msgh_local_port = carried;
  err = mach_msg(&msg.header, MACH_SEND_MSG, size, 0, MACH_PORT_NULL,
		 MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
  ASSERT_RET(err, "send");

  printf("%s, %u bytes\n", what, (unsigned) size);
  err = receive(buf, rcv_size, queue);
  if (err != want)
    printf("got 0x%x, wanted 0x%x\n", err, want);
  ASSERT(err == want, what);
  expect_empty(queue);

  err = mach_port_get_refs(mach_task_self(), carried,
			   MACH_PORT_RIGHT_SEND, &refs);
  ASSERT_RET(err, "mach_port_get_refs");
  if (refs)
    {
      err = mach_port_mod_refs(mach_task_self(), carried,
			       MACH_PORT_RIGHT_SEND,
			       -(mach_port_delta_t) refs);
      ASSERT_RET(err, "mach_port_mod_refs");
    }
  return refs;
}

static vm_address_t pages(unsigned int count)
{
  vm_address_t addr = 0;

  ASSERT_RET(vm_allocate(mach_task_self(), &addr, count * vm_page_size, TRUE),
	     "vm_allocate");
  return addr;
}

static void drop(vm_address_t addr, unsigned int count)
{
  ASSERT_RET(vm_deallocate(mach_task_self(), addr, count * vm_page_size),
	     "vm_deallocate");
}

static void read_only(vm_address_t addr)
{
  ASSERT_RET(vm_protect(mach_task_self(), addr, vm_page_size,
			FALSE, VM_PROT_READ),
	     "vm_protect");
}

static void expect_delivered(vm_address_t buf, mach_msg_size_t size)
{
  mach_msg_header_t *header = (mach_msg_header_t *) buf;

  ASSERT(header->msgh_size == size, "size of the received message");
  ASSERT(header->msgh_id == MSG_ID, "id of the received message");
}

static void serve(void *arg)
{
  struct test_msg msg;
  mach_msg_option_t option = MACH_RCV_MSG;
  mach_msg_size_t size = 0;
  mach_msg_return_t err;

  (void) arg;
  while (1)
    {
      err = mach_msg(&msg.header, option, size, sizeof msg, server,
		     MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
      ASSERT_RET(err, "server");
      msg.header.msgh_bits =
	MACH_MSGH_BITS(MACH_MSGH_BITS_REMOTE(msg.header.msgh_bits), 0);
      msg.header.msgh_local_port = MACH_PORT_NULL;
      size = msg.header.msgh_size;
      option = MACH_SEND_MSG | MACH_RCV_MSG;
    }
}

static void request(vm_address_t buf, mach_msg_size_t size)
{
  struct test_msg *msg = (struct test_msg *) buf;

  fill(msg, size);
  msg->header.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND,
					 MACH_MSG_TYPE_MAKE_SEND_ONCE);
  msg->header.msgh_remote_port = server;
  msg->header.msgh_local_port = client;
}

/* The request and the answer use the same buffer.  */
static mach_msg_return_t call(vm_address_t buf, mach_msg_size_t size)
{
  return mach_msg((mach_msg_header_t *) buf, MACH_SEND_MSG | MACH_RCV_MSG,
		  size, sizeof(struct test_msg), client,
		  MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
}

/* The kernel reads a bare header out of memory which it has to fault in
   on the way, and out of memory which is not there.  */
static void test_send(void)
{
  const mach_msg_size_t size = sizeof(mach_msg_header_t);
  struct test_msg good;
  mach_msg_header_t *header;
  vm_address_t a;
  mach_msg_return_t err;

  printf("send\n");
  /* The destination is on the page we write to, the end of the header on
     a page which nobody has touched.  */
  a = pages(2);
  header = (mach_msg_header_t *) (a + vm_page_size - 16);
  header->msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MAKE_SEND, 0);
  header->msgh_size = size;
  header->msgh_remote_port = queue;
  err = mach_msg(header, MACH_SEND_MSG, size, 0, MACH_PORT_NULL,
		 MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
  ASSERT_RET(err, "send running into an untouched page");
  ASSERT_RET(receive((vm_address_t) &good, sizeof good, queue), "receive");
  ASSERT(good.header.msgh_id == 0, "id of the received message");
  drop(a, 2);

  err = mach_msg(header, MACH_SEND_MSG, size, 0, MACH_PORT_NULL,
		 MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
  ASSERT(err == MACH_SEND_INVALID_DATA, "send from an unmapped buffer");

  /* All zeroes: read all right, then refused.  */
  a = pages(1);
  err = mach_msg((mach_msg_header_t *) a, MACH_SEND_MSG, size, 0,
		 MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
  ASSERT(err == MACH_SEND_INVALID_HEADER, "send from an untouched page");
  drop(a, 1);
}

static void test_receive(mach_msg_size_t size)
{
  struct test_msg good;
  mach_port_urefs_t whole, trimmed;
  vm_address_t a;

  whole = deliver((vm_address_t) &good, size, sizeof good,
		  MACH_MSG_SUCCESS, "writable buffer");
  ASSERT(whole == 1, "no right for the carried port");
  trimmed = deliver((vm_address_t) &good, size, size - 4,
		    MACH_RCV_TOO_LARGE, "buffer too small");

  a = pages(1);
  ASSERT(deliver(a, size, sizeof good, MACH_MSG_SUCCESS,
		 "untouched page") == whole, "rights");
  expect_delivered(a, size);
  drop(a, 1);

  a = pages(2);
  ASSERT(deliver(a + vm_page_size - 16, size, sizeof good, MACH_MSG_SUCCESS,
		 "two untouched pages") == whole, "rights");
  expect_delivered(a + vm_page_size - 16, size);
  drop(a, 2);

  a = pages(1);
  drop(a, 1);
  ASSERT(deliver(a, size, sizeof good, MACH_RCV_INVALID_DATA,
		 "unmapped buffer") == whole, "rights");
  ASSERT(deliver(a, size, size - 4, MACH_RCV_TOO_LARGE,
		 "unmapped buffer which is too small") == trimmed, "rights");

  a = pages(1);
  read_only(a);
  ASSERT(deliver(a, size, sizeof good, MACH_RCV_INVALID_DATA,
		 "read-only buffer") == whole, "rights");
  ASSERT(*(int *) a == 0, "a read-only page was written");
  drop(a, 1);

  a = pages(2);
  drop(a + vm_page_size, 1);
  ASSERT(deliver(a + vm_page_size - 16, size, sizeof good,
		 MACH_RCV_INVALID_DATA,
		 "buffer running into an unmapped page") == whole, "rights");
  drop(a, 1);

  a = pages(2);
  read_only(a + vm_page_size);
  ASSERT(deliver(a + vm_page_size - 16, size, sizeof good,
		 MACH_RCV_INVALID_DATA,
		 "buffer running into a read-only page") == whole, "rights");
  ASSERT(*(int *) (a + vm_page_size) == 0, "a read-only page was written");
  drop(a, 2);

#ifndef __i386__
  /* The first task's stack ends there, so the start can be writable.  Not
     for 32-bit programs: a 32-bit kernel relies on a segment limit at this
     address, which QEMU without KVM does not check.  */
  ASSERT(deliver((vm_address_t) (VM_MAX_ADDRESS - 16), size, sizeof good,
		 MACH_RCV_INVALID_DATA,
		 "buffer past the end of the address space") == whole,
	 "rights");
#endif
}

static void test_call(mach_msg_size_t size)
{
  struct test_msg good;
  vm_address_t a;
  mach_msg_return_t err;

  printf("call, %u bytes\n", (unsigned) size);
  a = pages(1);
  request(a, size);
  ASSERT_RET(call(a, size), "call");
  expect_delivered(a, size);

  /* The server is waiting by now, so this is answered by a direct switch
     back to us.  */
  request(a, size);
  read_only(a);
  err = call(a, size);
  if (err != MACH_RCV_INVALID_DATA)
    printf("got 0x%x\n", err);
  ASSERT(err == MACH_RCV_INVALID_DATA, "call with a read-only buffer");
  expect_empty(client);
  drop(a, 1);

  request((vm_address_t) &good, size);
  ASSERT_RET(call((vm_address_t) &good, size), "call afterwards");
  expect_delivered((vm_address_t) &good, size);
}

int main(int argc, char *argv[], int envc, char *envp[])
{
  static const mach_msg_size_t sizes[] =
    { sizeof(mach_msg_header_t), sizeof(struct test_msg) };
  unsigned int i;

  ASSERT_RET(mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
				&queue), "queue");
  ASSERT_RET(mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
				&carried), "carried");
  ASSERT_RET(mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
				&server), "server");
  ASSERT_RET(mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
				&client), "client");
  ASSERT_RET(mach_port_insert_right(mach_task_self(), server, server,
				    MACH_MSG_TYPE_MAKE_SEND), "insert_right");
  test_thread_start(mach_task_self(), serve, NULL);

  test_send();
  for (i = 0; i < sizeof sizes / sizeof sizes[0]; i++)
    {
      test_receive(sizes[i]);
      test_call(sizes[i]);
    }

  return 0;
}
