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

/* Two threads receive from the same port, or from the same port set.  One of
   them waits there already, and the other one sends a message to the port and
   waits for the next one in the same call.  The first thread must get the
   message, and the second one its answer.  */

#include <string.h>

#include <syscalls.h>
#include <testlib.h>

#include <mach/message.h>

#include <mach.user.h>
#include <mach_port.user.h>

#define ROUNDS 100

struct message
{
  mach_msg_header_t header;
  mach_msg_type_t type;
  int number;
};

/* A way to send a message to a port and to wait for the next one.  */
struct way
{
  const char *what;
  mach_msg_type_name_t send;	/* the right the message is sent to */
  boolean_t reply;		/* does it carry a right for an answer?  */
  boolean_t use_set;		/* wait at a set with the port in it?  */
};

static const struct way ways[] =
{
  { "a request to a port", MACH_MSG_TYPE_COPY_SEND, TRUE, FALSE },
  { "a request to a port in a set", MACH_MSG_TYPE_COPY_SEND, TRUE, TRUE },
  { "a reply to a port", MACH_MSG_TYPE_MOVE_SEND_ONCE, FALSE, FALSE },
  { "a reply to a port in a set", MACH_MSG_TYPE_MOVE_SEND_ONCE, FALSE, TRUE },
};

struct pair
{
  mach_port_t port;		/* takes the messages */
  mach_port_t receives;		/* the port, or a set with it */
};

static void
fill (struct message *msg, mach_msg_bits_t bits, mach_port_t remote,
      mach_port_t local, int number)
{
  memset (msg, 0, sizeof *msg);
  msg->header.msgh_bits = bits;
  msg->header.msgh_size = sizeof *msg;
  msg->header.msgh_remote_port = remote;
  msg->header.msgh_local_port = local;
  msg->type.msgt_name = MACH_MSG_TYPE_INTEGER_32;
  msg->type.msgt_size = 32;
  msg->type.msgt_number = 1;
  msg->type.msgt_inline = TRUE;
  msg->number = number;
}

/* The thread which waits first.  It answers with the next number.  */
static void
partner (void *arg)
{
  struct pair *pair = arg;
  struct message msg;

  for (;;)
    {
      mach_msg_type_name_t right = MACH_MSG_TYPE_MOVE_SEND_ONCE;
      mach_port_t dest;

      ASSERT_RET (mach_msg (&msg.header, MACH_RCV_MSG, 0, sizeof msg,
			    pair->receives, MACH_MSG_TIMEOUT_NONE,
			    MACH_PORT_NULL),
		  "the partner receives");
      dest = msg.header.msgh_remote_port;
      if (dest == MACH_PORT_NULL)
	{
	  right = MACH_MSG_TYPE_MAKE_SEND_ONCE;
	  dest = pair->port;
	}
      fill (&msg, MACH_MSGH_BITS (right, 0), dest, MACH_PORT_NULL,
	    msg.number + 1);
      ASSERT_RET (mach_msg (&msg.header, MACH_SEND_MSG, sizeof msg, 0,
			    MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE,
			    MACH_PORT_NULL),
		  "the partner answers");
    }
}

/* It has nothing else to wait for than the next message.  */
static void
wait_until_it_waits (thread_t thread)
{
  thread_basic_info_data_t info;
  mach_msg_type_number_t count;

  do
    {
      msleep (1);
      count = THREAD_BASIC_INFO_COUNT;
      ASSERT_RET (thread_info (thread, THREAD_BASIC_INFO,
			       (thread_info_t) &info, &count),
		  "thread_info");
    }
  while (info.run_state != TH_STATE_WAITING);
}

static void
test (const struct way *way, struct pair *pair)
{
  thread_t thread;
  int i;

  ASSERT_RET (mach_port_allocate (mach_task_self (), MACH_PORT_RIGHT_RECEIVE,
				  &pair->port),
	      "mach_port_allocate");
  ASSERT_RET (mach_port_insert_right (mach_task_self (), pair->port, pair->port,
				      MACH_MSG_TYPE_MAKE_SEND),
	      "mach_port_insert_right");
  pair->receives = pair->port;
  if (way->use_set)
    {
      ASSERT_RET (mach_port_allocate (mach_task_self (),
				      MACH_PORT_RIGHT_PORT_SET,
				      &pair->receives),
		  "mach_port_allocate a set");
      ASSERT_RET (mach_port_move_member (mach_task_self (), pair->port,
					 pair->receives),
		  "mach_port_move_member");
    }

  thread = test_thread_start (mach_task_self (), partner, pair);

  for (i = 0; i < ROUNDS; i++)
    {
      mach_port_t dest = pair->port;
      struct message msg;

      wait_until_it_waits (thread);

      if (way->send == MACH_MSG_TYPE_MOVE_SEND_ONCE)
	{
	  mach_msg_type_name_t type;

	  ASSERT_RET (mach_port_extract_right (mach_task_self (), pair->port,
					       MACH_MSG_TYPE_MAKE_SEND_ONCE,
					       &dest, &type),
		      "mach_port_extract_right");
	}

      fill (&msg,
	    MACH_MSGH_BITS (way->send,
			    way->reply ? MACH_MSG_TYPE_MAKE_SEND_ONCE : 0),
	    dest, way->reply ? pair->port : MACH_PORT_NULL, 2 * i);
      ASSERT_RET (mach_msg (&msg.header, MACH_SEND_MSG | MACH_RCV_MSG,
			    sizeof msg, sizeof msg, pair->receives,
			    MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL),
		  "send and receive");
      ASSERT (msg.number == 2 * i + 1, "this is not the partner's answer");
    }

  printf ("%s: %d answers\n", way->what, ROUNDS);
}

int
main (int argc, char *argv[], int envc, char *envp[])
{
  static struct pair pairs[sizeof ways / sizeof ways[0]];
  int i;

  for (i = 0; i < sizeof ways / sizeof ways[0]; i++)
    test (&ways[i], &pairs[i]);
  return 0;
}
