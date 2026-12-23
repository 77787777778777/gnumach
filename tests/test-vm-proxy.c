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

/* A proxy gives access to a part of a memory object, and must not give
   access to anything else.  Each case says what it found; the test fails if
   one of them went wrong.  */

#include <syscalls.h>
#include <testlib.h>

#include <mach/machine/vm_param.h>
#include <mach/mach_types.h>
#include <mach/std_types.h>
#include <mach/time_value.h>

#include <device.user.h>
#include <gnumach.user.h>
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

static volatile int *
word (vm_address_t addr, unsigned int page)
{
  return (volatile int *) (addr + page * vm_page_size);
}

/* A region with an object of its own and a hole on either side, whose page I
   starts with the number SEED + I.  With SEED 0 its pages are left alone.  */
static vm_address_t
allocate (unsigned int pages, int seed)
{
  vm_size_t size = pages * vm_page_size;
  vm_address_t addr = 0;
  unsigned int i;

  ASSERT_RET (vm_allocate (mach_task_self (), &addr, size + 2 * vm_page_size,
                           TRUE), "vm_allocate");
  ASSERT_RET (vm_deallocate (mach_task_self (), addr,
                             size + 2 * vm_page_size), "vm_deallocate");
  addr += vm_page_size;
  ASSERT_RET (vm_allocate (mach_task_self (), &addr, size, FALSE),
              "vm_allocate at an address");
  for (i = 0; seed != 0 && i < pages; i++)
    *word (addr, i) = seed + i;
  return addr;
}

static kern_return_t
create_proxy (vm_address_t addr, vm_prot_t prot, unsigned int pages,
              mach_port_t *proxy)
{
  return vm_region_create_proxy (mach_task_self (), addr, prot,
                                 pages * vm_page_size, proxy);
}

static kern_return_t
map_proxy (mach_port_t proxy, vm_offset_t offset, unsigned int pages,
           vm_prot_t prot, vm_address_t *addr)
{
  *addr = 0;
  return vm_map (mach_task_self (), addr, pages * vm_page_size, 0, TRUE,
                 proxy, offset, FALSE, prot, prot, VM_INHERIT_NONE);
}

/* The number at the start of a page of another task.  */
static int
word_of_task (task_t task, vm_address_t addr, unsigned int page)
{
  vm_offset_t data;
  mach_msg_type_number_t count;
  int value;

  ASSERT_RET (vm_read (task, addr + page * vm_page_size, vm_page_size,
                       &data, &count), "vm_read");
  value = *(volatile int *) data;
  ASSERT_RET (vm_deallocate (mach_task_self (), data, count),
              "vm_deallocate");
  return value;
}

/* What a server does which passes on a part of a device's memory.  */
static const char *
device_mapping (void)
{
  mach_port_t device, object, proxy;
  vm_address_t direct = 0, through;
  integer_t before, seen;

  CALL (device_open (device_priv (), 0, "time", &device));
  CALL (device_map (device, VM_PROT_READ, 0, vm_page_size, &object, 0));
  CALL (vm_map (mach_task_self (), &direct, vm_page_size, 0, TRUE, object, 0,
                FALSE, VM_PROT_READ, VM_PROT_READ, VM_INHERIT_NONE));
  CALL (create_proxy (direct, VM_PROT_READ, 1, &proxy));
  CALL (map_proxy (proxy, 0, 1, VM_PROT_READ, &through));

  before = ((volatile struct mapped_time_value *) direct)->seconds;
  seen = ((volatile struct mapped_time_value *) through)->seconds;
  EXPECT (seen == before || seen == before + 1, "it shows something else");
  return 0;
}

static const char *
mapping_offset (void)
{
  vm_address_t base = allocate (4, 100), addr;
  mach_port_t proxy;

  CALL (create_proxy (base + 2 * vm_page_size, VM_PROT_READ, 1, &proxy));
  CALL (map_proxy (proxy, 0, 1, VM_PROT_READ, &addr));
  EXPECT (*word (addr, 0) == 102, "it shows another page");
  EXPECT (map_proxy (proxy, vm_page_size, 1, VM_PROT_READ, &addr)
          == KERN_INVALID_ARGUMENT, "mapped what follows the proxy");
  EXPECT (map_proxy (proxy, 0, 2, VM_PROT_READ, &addr)
          == KERN_INVALID_ARGUMENT, "mapped more than the proxy");
  EXPECT (map_proxy (proxy, - (vm_offset_t) (2 * vm_page_size), 1,
                     VM_PROT_READ, &addr)
          == KERN_INVALID_ARGUMENT, "mapped what precedes the proxy");
  return 0;
}

/* One object below two regions with different protections.  */
static const char *
region_end (void)
{
  vm_address_t base = allocate (4, 200), addr;
  mach_port_t proxy;

  CALL (vm_protect (mach_task_self (), base + 2 * vm_page_size,
                    2 * vm_page_size, FALSE, VM_PROT_READ));
  CALL (create_proxy (base + vm_page_size, VM_PROT_READ, 1, &proxy));
  CALL (map_proxy (proxy, 0, 1, VM_PROT_READ, &addr));
  EXPECT (*word (addr, 0) == 201, "it shows another page");
  EXPECT (create_proxy (base + vm_page_size, VM_PROT_READ, 2, &proxy)
          == KERN_INVALID_ARGUMENT, "it goes on in the next region");
  return 0;
}

static const char *
address_before (void)
{
  vm_address_t base = allocate (5, 300), addr;
  mach_port_t proxy;

  CALL (vm_deallocate (mach_task_self (), base + vm_page_size,
                       vm_page_size));
  CALL (create_proxy (base + vm_page_size, VM_PROT_READ, 3, &proxy));
  CALL (map_proxy (proxy, 0, 3, VM_PROT_READ, &addr));
  EXPECT (*word (addr, 0) == 302 && *word (addr, 2) == 304,
          "it does not start at the region");
  EXPECT (create_proxy (base + vm_page_size, VM_PROT_READ, 4, &proxy)
          == KERN_INVALID_ARGUMENT, "it is longer than the region");
  return 0;
}

static const char *
copied_before (void)
{
  vm_address_t base = allocate (2, 400), addr;
  mach_port_t proxy;
  task_t child;

  CALL (task_create (mach_task_self (), TRUE, &child));
  CALL (create_proxy (base, RW, 2, &proxy));
  CALL (map_proxy (proxy, 0, 2, RW, &addr));
  EXPECT (*word (base, 0) == 400 && *word (addr, 1) == 401,
          "it shows something else");

  *word (addr, 0) = 1;
  EXPECT (word_of_task (child, base, 0) == 400,
          "a write through it changed the copy");
  EXPECT (*word (base, 0) == 1, "a write through it missed the region");
  *word (base, 1) = 2;
  EXPECT (*word (addr, 1) == 2, "it does not show a write to the region");
  EXPECT (word_of_task (child, base, 1) == 401,
          "a write to the region changed the copy");
  CALL (task_terminate (child));
  return 0;
}

static const char *
written_after_copy (void)
{
  vm_address_t base = allocate (2, 500), addr;
  mach_port_t proxy;
  task_t child;

  CALL (task_create (mach_task_self (), TRUE, &child));
  CALL (create_proxy (base, VM_PROT_READ, 2, &proxy));
  CALL (map_proxy (proxy, 0, 2, VM_PROT_READ, &addr));
  EXPECT (*word (addr, 0) == 500, "it shows something else");
  *word (base, 0) = 1;
  EXPECT (*word (addr, 0) == 1, "it does not show a write to the region");
  CALL (task_terminate (child));
  return 0;
}

static const char *
copied_later (void)
{
  vm_address_t base = allocate (2, 600), addr;
  mach_port_t proxy;
  task_t child;

  CALL (create_proxy (base, RW, 2, &proxy));
  CALL (map_proxy (proxy, 0, 2, RW, &addr));
  EXPECT (*word (addr, 0) == 600, "it shows something else");
  CALL (task_create (mach_task_self (), TRUE, &child));

  *word (addr, 0) = 1;
  EXPECT (word_of_task (child, base, 0) == 600,
          "a write through it changed the copy");
  EXPECT (*word (base, 0) == 1, "a write through it missed the region");
  *word (base, 1) = 2;
  EXPECT (*word (addr, 1) == 2, "it does not show a write to the region");
  CALL (task_terminate (child));
  return 0;
}

/* The region goes away and its copy stays.  Allocating memory after the copy
   makes the kernel merge the objects of the copy.  */
static const char *
region_gone (void)
{
  vm_address_t base = allocate (2, 700), addr;
  vm_address_t next = base + 2 * vm_page_size;
  mach_port_t proxy;
  task_t child;

  CALL (create_proxy (base, RW, 2, &proxy));
  CALL (task_create (mach_task_self (), TRUE, &child));
  CALL (vm_deallocate (mach_task_self (), base, 2 * vm_page_size));
  CALL (vm_allocate (child, &next, vm_page_size, FALSE));

  CALL (map_proxy (proxy, 0, 2, RW, &addr));
  EXPECT (*word (addr, 0) == 700, "it shows something else");
  *word (addr, 0) = 1;
  EXPECT (word_of_task (child, base, 0) == 700,
          "a write through it changed the copy");
  CALL (task_terminate (child));
  return 0;
}

static const char *
untouched_region (void)
{
  vm_address_t base = allocate (2, 0), addr;
  mach_port_t proxy;

  /* A kernel which follows a null pointer must not find memory of ours.  */
  CALL (vm_deallocate (mach_task_self (), 0, vm_page_size));
  CALL (create_proxy (base, RW, 2, &proxy));
  CALL (map_proxy (proxy, 0, 2, RW, &addr));
  *word (addr, 1) = 1;
  EXPECT (*word (base, 0) == 0 && *word (base, 1) == 1,
          "it shows something else");
  return 0;
}

static const struct
{
  const char *name;
  const char *(*run) (void);
} cases[] =
{
  { "device mapping", device_mapping },
  { "offset of the mapping", mapping_offset },
  { "end of the region", region_end },
  { "address before the region", address_before },
  { "copied before", copied_before },
  { "written after a copy", written_after_copy },
  { "copied later", copied_later },
  { "region gone", region_gone },
  /* The last one, because a kernel which gets it wrong crashes.  */
  { "untouched region", untouched_region },
};

int
main (int argc, char *argv[], int envc, char *envp[])
{
  const char *wrong;
  mach_port_t manager;
  unsigned int i, failures = 0;

  /* Anonymous memory needs a default memory manager before it can have a
     proxy.  Its messages can wait, the test never needs an answer.  */
  ASSERT_RET (mach_port_allocate (mach_task_self (), MACH_PORT_RIGHT_RECEIVE,
                                  &manager), "mach_port_allocate");
  ASSERT_RET (vm_set_default_memory_manager (host_priv (), &manager),
              "vm_set_default_memory_manager");

  for (i = 0; i < sizeof cases / sizeof cases[0]; i++)
    {
      printf ("proxy, %s: ", cases[i].name);
      wrong = cases[i].run ();
      printf ("%s\n", wrong ? wrong : "right");
      if (wrong)
        failures++;
    }
  ASSERT (failures == 0, "a proxy gave access to something else");
  return 0;
}
