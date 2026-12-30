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

/* The interrupts of a device whose driver runs in user space.  The kernel
   sends a message for each of them and keeps the line masked until the driver
   acknowledges it.  QEMU's device "edu" raises its line when it is told to and
   holds it until it is told to let go, as PCI devices do.  If the kernel does
   not end such an interrupt in the interrupt controllers, the next one never
   comes.  */

#include <syscalls.h>
#include <testlib.h>

#include <device/device_types.h>
#include <mach/message.h>

#include <device.user.h>
#include <mach.user.h>
#include <mach_host.user.h>
#include <mach_i386.user.h>
#include <mach_port.user.h>

#define PCI_ADDRESS	0xcf8
#define PCI_DATA	0xcfc
#define PCI_BAR0	0x10
#define PCI_LINE	0x3c
#define EDU_ID		0x11e81234

/* The registers of the device, as words.  A set bit in EDU_STATUS holds the
   line up; the other two set and clear them.  */
#define EDU_STATUS	(0x24 / 4)
#define EDU_RAISE	(0x60 / 4)
#define EDU_CLEAR	(0x64 / 4)

#define INTERRUPTS	5000
#define AGAIN		100
/* An interrupt takes far less than a millisecond.  */
#define COMES_MS	5000
#define STAYS_AWAY_MS	200

#define KERNEL_CALL(call) do {                  \
    kern_return_t kr_ = (call);                 \
    ASSERT_RET (kr_, #call);                    \
  } while (0)

static mach_port_t irq, handler;
static volatile uint32_t *edu;

static uint32_t
pci_read (int slot, int reg)
{
  uint32_t value;

  asm volatile ("outl %0, %w1" : :
                "a" (0x80000000 | slot << 11 | reg), "Nd" (PCI_ADDRESS));
  asm volatile ("inl %w1, %0" : "=a" (value) : "Nd" (PCI_DATA));
  return value;
}

/* Look for the device and map its registers.  Return its line, or -1.  */
static int
find_edu (void)
{
  mach_port_t ports, mem, pager;
  vm_address_t address = 0;
  int slot;

  KERNEL_CALL (i386_io_perm_create (device_priv (), PCI_ADDRESS, PCI_DATA + 3,
                                    &ports));
  KERNEL_CALL (i386_io_perm_modify (mach_task_self (), ports, TRUE));
  for (slot = 0; pci_read (slot, 0) != EDU_ID; slot++)
    if (slot == 31)
      return -1;

  KERNEL_CALL (device_open (device_priv (), D_READ | D_WRITE, "mem", &mem));
  KERNEL_CALL (device_map (mem, VM_PROT_READ | VM_PROT_WRITE,
                           pci_read (slot, PCI_BAR0) & ~0xf, vm_page_size,
                           &pager, 0));
  KERNEL_CALL (vm_map (mach_task_self (), &address, vm_page_size, 0, TRUE,
                       pager, 0, FALSE, VM_PROT_READ | VM_PROT_WRITE,
                       VM_PROT_READ | VM_PROT_WRITE, VM_INHERIT_NONE));
  edu = (volatile uint32_t *) address;
  return pci_read (slot, PCI_LINE) & 0xff;
}

/* Whether the kernel tells of an interrupt within MS milliseconds.  */
static boolean_t
interrupted (int ms)
{
  struct
  {
    mach_msg_header_t head;
    char body[64];
  } message;
  mach_msg_return_t err;

  err = mach_msg (&message.head, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
                  sizeof message, handler, ms, MACH_PORT_NULL);
  if (err == MACH_RCV_TIMED_OUT)
    return FALSE;
  ASSERT_RET (err, "receive");
  return TRUE;
}

static void
acknowledge (void)
{
  KERNEL_CALL (device_intr_ack (irq, handler, MACH_MSG_TYPE_MAKE_SEND));
}

/* In microseconds.  */
static uint32_t
uptime (void)
{
  time_value64_t t;

  KERNEL_CALL (host_get_uptime64 (mach_host_self (), &t));
  return (uint32_t) t.seconds * 1000000 + (uint32_t) t.nanoseconds / 1000;
}

int
main (int argc, char *argv[], int envc, char *envp[])
{
  uint32_t start;
  int line, i;

  line = find_edu ();
  if (line < 0)
    {
      printf ("gnumach-test-skip: there is no device \"edu\"\n");
      return 0;
    }

  KERNEL_CALL (device_open (device_priv (), D_READ | D_WRITE, "irq", &irq));
  KERNEL_CALL (mach_port_allocate (mach_task_self (), MACH_PORT_RIGHT_RECEIVE,
                                   &handler));
  KERNEL_CALL (device_intr_register (irq, line, 0, handler,
                                     MACH_MSG_TYPE_MAKE_SEND));

  /* One after the other.  */
  start = uptime ();
  for (i = 0; i < INTERRUPTS; i++)
    {
      edu[EDU_RAISE] = 1;
      if (! interrupted (COMES_MS))
        {
          printf ("interrupt %d of line %d did not come\n", i + 1, line);
          FAILURE ("the device cannot interrupt any more");
        }
      edu[EDU_CLEAR] = 1;
      acknowledge ();
    }
  printf ("%d interrupts of line %d, %u us each\n", INTERRUPTS, line,
          (uptime () - start) / INTERRUPTS);

  /* The device does not let go of its line: the kernel has to be quiet until
     the driver has acknowledged the interrupt, and then it comes again.  */
  edu[EDU_RAISE] = 1;
  for (i = 0; i < AGAIN; i++)
    {
      ASSERT (interrupted (COMES_MS), "an interrupt does not come again");
      if (i == 0)
        ASSERT (! interrupted (STAYS_AWAY_MS), "the line is not masked");
      acknowledge ();
    }

  /* It lets go: there is one message at most, of the time before.  */
  edu[EDU_CLEAR] = 1;
  ASSERT (edu[EDU_STATUS] == 0, "the device does not let go of its line");
  if (interrupted (STAYS_AWAY_MS))
    acknowledge ();
  ASSERT (! interrupted (STAYS_AWAY_MS),
          "an interrupt that the device did not ask for");

  /* And it can still interrupt.  */
  edu[EDU_RAISE] = 1;
  ASSERT (interrupted (COMES_MS), "no interrupt any more");
  edu[EDU_CLEAR] = 1;
  acknowledge ();
  return 0;
}
