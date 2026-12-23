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

/* A proxy keeps a right to its memory object, but the port of the memory
   object can die all the same.  Mapping the proxy has to fail then.  Each case
   says what it found; the test fails if one of them went wrong.  */

#include <syscalls.h>
#include <testlib.h>

#include <mach/machine/vm_param.h>
#include <mach/mach_types.h>
#include <mach/message.h>
#include <mach/std_types.h>

#include <mach.user.h>
#include <mach4.user.h>
#include <mach_port.user.h>

#define RW (VM_PROT_READ | VM_PROT_WRITE)

/* In a case: give up on it when a call fails or a condition is not met.  */
#define CALL(call) do {                                         \
    kern_return_t kr_ = (call);                                 \
    if (kr_ != KERN_SUCCESS)                                    \
      {                                                         \
        printf ("%s: %s\n", #call, e2s (kr_));                  \
        return "a call failed";                                 \
      }                                                         \
  } while (0)

#define EXPECT(cond, what) do {                                 \
    if (!(cond))                                                \
      return what;                                              \
  } while (0)

/* A port of our own can be a memory object, as long as nobody touches the
   mappings.  The messages for it can wait.  */
static kern_return_t
create_object (mach_port_t *object)
{
  return mach_port_allocate (mach_task_self (), MACH_PORT_RIGHT_RECEIVE,
                             object);
}

static kern_return_t
destroy_object (mach_port_t object)
{
  return mach_port_mod_refs (mach_task_self (), object,
                             MACH_PORT_RIGHT_RECEIVE, -1);
}

static kern_return_t
create_proxy (mach_port_t object, mach_msg_type_name_t right,
              rpc_vm_offset_t start, rpc_vm_size_t len, mach_port_t *proxy)
{
  rpc_vm_offset_t offset = 0;

  return memory_object_create_proxy (mach_task_self (), RW, &object, right, 1,
                                     &offset, 1, &start, 1, &len, 1, proxy);
}

static kern_return_t
map_page (mach_port_t object, vm_address_t *addr)
{
  *addr = 0;
  return vm_map (mach_task_self (), addr, vm_page_size, 0, TRUE, object, 0,
                 FALSE, RW, RW, VM_INHERIT_NONE);
}

static const char *
arguments (void)
{
  mach_port_t objects[2], dead, proxy;
  rpc_vm_offset_t offsets[2] = { 0, 0 }, starts[2] = { 0, 0 };
  rpc_vm_size_t lens[2] = { vm_page_size, vm_page_size };

  EXPECT (create_proxy (MACH_PORT_NULL, MACH_MSG_TYPE_COPY_SEND, 0,
                        vm_page_size, &proxy) == KERN_INVALID_NAME,
          "no port was accepted");

  CALL (create_object (&dead));
  CALL (mach_port_insert_right (mach_task_self (), dead, dead,
                                MACH_MSG_TYPE_MAKE_SEND));
  CALL (destroy_object (dead));
  EXPECT (create_proxy (dead, MACH_MSG_TYPE_COPY_SEND, 0, vm_page_size, &proxy)
          == KERN_INVALID_NAME, "a dead name was accepted");

  CALL (create_object (&objects[0]));
  objects[1] = objects[0];
  EXPECT (create_proxy (objects[0], MACH_MSG_TYPE_MAKE_SEND,
                        - (rpc_vm_offset_t) vm_page_size, 2 * vm_page_size,
                        &proxy) == KERN_INVALID_ARGUMENT,
          "a range which wraps around was accepted");
  EXPECT (memory_object_create_proxy (mach_task_self (), RW, objects,
                                      MACH_MSG_TYPE_MAKE_SEND, 2, offsets, 2,
                                      starts, 2, lens, 2, &proxy)
          == KERN_INVALID_ARGUMENT, "two ranges were accepted");
  EXPECT (memory_object_create_proxy (mach_task_self (), RW, objects,
                                      MACH_MSG_TYPE_MAKE_SEND, 1, offsets, 1,
                                      starts, 1, lens, 0, &proxy)
          == KERN_INVALID_ARGUMENT, "a missing length was accepted");
  return 0;
}

static const char *
other_port (void)
{
  mach_port_t proxy;
  vm_address_t addr;

  CALL (create_proxy (mach_task_self (), MACH_MSG_TYPE_COPY_SEND, 0,
                      vm_page_size, &proxy));
  EXPECT (map_page (proxy, &addr) == KERN_INVALID_ARGUMENT,
          "mapped a port which is not a memory object");
  return 0;
}

static const char *
living_object (void)
{
  mach_port_t object, proxy;
  vm_address_t addr, again;

  CALL (create_object (&object));
  CALL (create_proxy (object, MACH_MSG_TYPE_MAKE_SEND, 0, vm_page_size,
                      &proxy));
  CALL (map_page (proxy, &addr));
  CALL (map_page (proxy, &again));
  CALL (vm_deallocate (mach_task_self (), addr, vm_page_size));
  CALL (vm_deallocate (mach_task_self (), again, vm_page_size));
  CALL (map_page (proxy, &addr));
  CALL (vm_deallocate (mach_task_self (), addr, vm_page_size));
  return 0;
}

static const char *
dead_while_mapped (void)
{
  mach_port_t object, proxy;
  vm_address_t addr, again;

  CALL (create_object (&object));
  CALL (create_proxy (object, MACH_MSG_TYPE_MAKE_SEND, 0, vm_page_size,
                      &proxy));
  CALL (map_page (proxy, &addr));
  CALL (destroy_object (object));
  EXPECT (map_page (proxy, &again) == KERN_INVALID_ARGUMENT,
          "mapped a dead object");
  CALL (vm_deallocate (mach_task_self (), addr, vm_page_size));
  return 0;
}

static const char *
dead_before_mapping (void)
{
  mach_port_t object, proxy;
  vm_address_t addr;

  CALL (create_object (&object));
  CALL (create_proxy (object, MACH_MSG_TYPE_MAKE_SEND, 0, vm_page_size,
                      &proxy));
  CALL (destroy_object (object));
  EXPECT (map_page (proxy, &addr) == KERN_INVALID_ARGUMENT,
          "mapped a dead object");
  return 0;
}

static const char *
dead_after_mapping (void)
{
  mach_port_t object, proxy;
  vm_address_t addr;

  CALL (create_object (&object));
  CALL (create_proxy (object, MACH_MSG_TYPE_MAKE_SEND, 0, vm_page_size,
                      &proxy));
  CALL (map_page (proxy, &addr));
  CALL (destroy_object (object));
  CALL (vm_deallocate (mach_task_self (), addr, vm_page_size));
  EXPECT (map_page (proxy, &addr) == KERN_INVALID_ARGUMENT,
          "mapped a dead object");
  return 0;
}

static const struct
{
  const char *name;
  const char *(*run) (void);
} cases[] =
{
  { "arguments", arguments },
  { "other port", other_port },
  { "living object", living_object },
  { "dead while mapped", dead_while_mapped },
  /* A kernel which gets one of these wrong can crash.  */
  { "dead before mapping", dead_before_mapping },
  { "dead after mapping", dead_after_mapping },
  { "living object again", living_object },
};

int
main (int argc, char *argv[], int envc, char *envp[])
{
  const char *wrong;
  unsigned int i, failures = 0;

  for (i = 0; i < sizeof cases / sizeof cases[0]; i++)
    {
      printf ("proxy, %s: ", cases[i].name);
      wrong = cases[i].run ();
      printf ("%s\n", wrong ? wrong : "right");
      if (wrong)
        failures++;
    }
  ASSERT (failures == 0, "a proxy of a dead or wrong port went wrong");
  return 0;
}
