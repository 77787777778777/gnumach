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

/* The kernel masks an interrupt line which is triggered by its level until
   the driver has acknowledged the interrupt.  The driver can do that on
   another processor while the first one is still busy with the interrupt.
   However the two meet, the line has to be open afterwards, or its device is
   not heard again.

   The line here is the one of the power management in QEMU's PC.  Once its
   timer has overflowed, the line is high while the timer's interrupt is
   enabled, so that this program can raise and lower it.

   The first processor takes all interrupts.  It is kept busy, so that both the
   kernel's thread which tells the driver and the driver run on another one.  */

#include <syscalls.h>
#include <testlib.h>

#include <device/device_types.h>
#include <device/notify.h>
#include <mach/message.h>

#include <device.user.h>
#include <mach_host.user.h>
#include <mach_i386.user.h>
#include <mach_port.user.h>

#define LINE		9
#define INTERRUPTS	20000
#define WAIT_MS		2000

#define PCI_ADDRESS	0xcf8
#define PCI_DATA	0xcfc
#define PCI_LAST	0xcff
#define PM_DEVICE	0x80000b00	/* bus 0, device 1, function 3 */
#define PM_ID		0x71138086
#define PM_BASE		0x40

#define PM_STATUS	0
#define PM_ENABLE	2
#define PM_TIMER	1		/* a bit in both */

static inline void
outl (uint32_t value, uint16_t port)
{
  asm volatile ("outl %0, %1" : : "a" (value), "Nd" (port));
}

static inline uint32_t
inl (uint16_t port)
{
  uint32_t value;
  asm volatile ("inl %1, %0" : "=a" (value) : "Nd" (port));
  return value;
}

static inline void
outw (uint16_t value, uint16_t port)
{
  asm volatile ("outw %0, %1" : : "a" (value), "Nd" (port));
}

static inline uint16_t
inw (uint16_t port)
{
  uint16_t value;
  asm volatile ("inw %1, %0" : "=a" (value) : "Nd" (port));
  return value;
}

/* The number of the processor which runs this, by its local APIC.  */
static inline unsigned int
processor (void)
{
  unsigned int a = 1, b, c = 0, d;
  asm volatile ("cpuid" : "+a" (a), "=b" (b), "+c" (c), "=d" (d));
  return b >> 24;
}

static volatile boolean_t first_busy;

static void
keep_busy (void *arg)
{
  int i;

  for (;;)
    {
      first_busy = processor () == 0;
      if (!first_busy)
        msleep (1);	/* and wake up on another one, maybe */
      for (i = 0; i < 1000; i++)
        asm volatile ("pause");
    }
}

static void
allow_ports (unsigned int from, unsigned int to)
{
  mach_port_t ports;

  ASSERT_RET (i386_io_perm_create (device_priv (), from, to, &ports),
              "i386_io_perm_create");
  ASSERT_RET (i386_io_perm_modify (mach_task_self (), ports, TRUE),
              "i386_io_perm_modify");
}

static uint32_t
pci_read (uint32_t address)
{
  outl (address, PCI_ADDRESS);
  return inl (PCI_DATA);
}

int
main (int argc, char *argv[], int envc, char *envp[])
{
  device_intr_notification_t message;
  mach_port_t handler;
  device_t irq;
  host_basic_info_data_t host;
  mach_msg_type_number_t count = HOST_BASIC_INFO_COUNT;
  kern_return_t kr;
  unsigned int base;
  int i, times_busy = 0;

  allow_ports (PCI_ADDRESS, PCI_LAST);
  if (pci_read (PM_DEVICE) != PM_ID)
    {
      printf ("intr-level: no line to raise on this machine\n");
      return 0;
    }
  base = pci_read (PM_DEVICE | PM_BASE) & 0xffc0;
  allow_ports (base, base + PM_ENABLE + 1);

  /* The timer overflows every 2.3 seconds.  */
  outw (0, base + PM_ENABLE);
  while (!(inw (base + PM_STATUS) & PM_TIMER))
    msleep (100);

  ASSERT_RET (device_open (device_priv (), D_READ | D_WRITE, "irq", &irq),
              "device_open");
  ASSERT_RET (mach_port_allocate (mach_task_self (), MACH_PORT_RIGHT_RECEIVE,
                                  &handler), "mach_port_allocate");
  ASSERT_RET (device_intr_register (irq, LINE, 0, handler,
                                    MACH_MSG_TYPE_MAKE_SEND),
              "device_intr_register");

  ASSERT_RET (host_info (mach_host_self (), HOST_BASIC_INFO,
                         (host_info_t) &host, &count), "host_info");
  if (host.avail_cpus > 1)
    test_thread_start (mach_task_self (), keep_busy, 0);

  for (i = 0; i < INTERRUPTS; i++)
    {
      times_busy += first_busy;
      outw (PM_TIMER, base + PM_ENABLE);
      kr = mach_msg (&message.intr_header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
                     sizeof message, handler, WAIT_MS, MACH_PORT_NULL);
      if (kr == MACH_RCV_TIMED_OUT)
        break;
      ASSERT_RET (kr, "receive");
      ASSERT (message.intr_header.msgh_id == DEVICE_INTR_NOTIFY,
              "not an interrupt");
      outw (0, base + PM_ENABLE);
      ASSERT_RET (device_intr_ack (irq, handler, MACH_MSG_TYPE_MAKE_SEND),
                  "device_intr_ack");
    }

  printf ("intr-level: %d of %d interrupts came, the first processor was busy "
          "at %d of them\n", i, INTERRUPTS, times_busy);
  ASSERT (i == INTERRUPTS, "the line is high and no interrupt comes");
  return 0;
}
