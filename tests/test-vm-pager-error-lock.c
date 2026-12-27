/* A memory manager may answer a data request with memory_object_data_error and
   then change the lock of the same page, before the thread which waits for the
   page has run again.  The kernel holds no data for the page then and must not
   stop, and the thread must get a memory error.  The thread is kept suspended
   meanwhile.  */

#include <syscalls.h>
#include <testlib.h>

#include <mach/machine/vm_param.h>
#include <mach/mach_types.h>
#include <mach/memory_object.h>
#include <mach/exception.h>
#include <mach/message.h>
#include <mach/thread_info.h>
#include <mach/thread_special_ports.h>

#include <gnumach.user.h>
#include <mach.user.h>
#include <mach_port.user.h>

#define OBJECT_INIT		2200
#define OBJECT_DATA_REQUEST	2203
#define EXCEPTION_RAISE		2400

#define KERNEL_CALL(call) do {                  \
    kern_return_t kr_ = (call);                 \
    ASSERT_RET (kr_, #call);                    \
  } while (0)

static mach_port_t object;
static vm_address_t region;
static volatile int requests;
static volatile mach_port_t held_control;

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

static void
pager (void *arg)
{
  union
  {
    mach_msg_header_t header;
    char space[256];
  } message;
  mach_port_t control;
  char *cursor;

  while (1)
    {
      KERNEL_CALL (mach_msg (&message.header, MACH_RCV_MSG, 0, sizeof message,
                             object, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL));
      cursor = message.space + sizeof message.header;
      control = *(mach_port_t *) next_item (&cursor);
      if (message.header.msgh_id == OBJECT_INIT)
        KERNEL_CALL (memory_object_ready (control, FALSE,
                                          MEMORY_OBJECT_COPY_DELAY));
      else if (message.header.msgh_id == OBJECT_DATA_REQUEST)
        {
          held_control = control;
          requests++;
        }
      else
        FAILURE ("an unexpected message for the pager");
    }
}

static void
read_page (void *arg)
{
  (void) *(volatile int *) region;
  FAILURE ("a page with an error was read");
}

int
main (int argc, char *argv[], int envc, char *envp[])
{
  mach_port_t task = mach_task_self ();
  struct thread_basic_info info;
  mach_msg_type_number_t count;
  mach_port_t exceptions;
  thread_t thread;
  char *cursor;
  int i;
  union
  {
    mach_msg_header_t header;
    char space[256];
  } message;

  KERNEL_CALL (mach_port_allocate (task, MACH_PORT_RIGHT_RECEIVE, &object));
  KERNEL_CALL (mach_port_insert_right (task, object, object,
                                       MACH_MSG_TYPE_MAKE_SEND));
  test_thread_start (task, pager, 0);
  KERNEL_CALL (vm_map (task, &region, vm_page_size, 0, TRUE, object,
                       0, FALSE, VM_PROT_READ, VM_PROT_READ,
                       VM_INHERIT_NONE));

  KERNEL_CALL (mach_port_allocate (task, MACH_PORT_RIGHT_RECEIVE, &exceptions));
  KERNEL_CALL (mach_port_insert_right (task, exceptions, exceptions,
                                       MACH_MSG_TYPE_MAKE_SEND));
  thread = test_thread_start (task, read_page, 0);
  KERNEL_CALL (thread_set_special_port (thread, THREAD_EXCEPTION_PORT,
                                        exceptions));
  for (i = 0; i < 100; i++)
    {
      msleep (50);
      count = THREAD_BASIC_INFO_COUNT;
      KERNEL_CALL (thread_info (thread, THREAD_BASIC_INFO,
                                (thread_info_t) &info, &count));
      if (requests > 0 && info.run_state == TH_STATE_WAITING)
        break;
    }
  ASSERT (i < 100, "the thread does not wait for the page");

  KERNEL_CALL (thread_suspend (thread));
  KERNEL_CALL (memory_object_data_error (held_control, 0, vm_page_size,
                                         KERN_FAILURE));
  KERNEL_CALL (memory_object_lock_request (held_control, 0, vm_page_size,
                                           MEMORY_OBJECT_RETURN_NONE, FALSE,
                                           VM_PROT_WRITE, MACH_PORT_NULL));

  KERNEL_CALL (thread_resume (thread));
  KERNEL_CALL (mach_msg (&message.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
                         sizeof message, exceptions, 5000, MACH_PORT_NULL));
  ASSERT (message.header.msgh_id == EXCEPTION_RAISE, "no exception");
  cursor = message.space + sizeof message.header;
  next_item (&cursor);          /* the thread */
  next_item (&cursor);          /* the task */
  ASSERT (*(int *) next_item (&cursor) == EXC_BAD_ACCESS, "another exception");
  ASSERT (*(int *) next_item (&cursor) == KERN_MEMORY_ERROR, "another error");
  ASSERT (requests == 1, "the pager was asked again");

  printf ("the thread got the memory error\n");
  return 0;
}
