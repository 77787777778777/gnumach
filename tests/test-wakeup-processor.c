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

/* When a thread sleeps and all processors are idle, the clock interrupt that
   ends its sleep wakes one of them, the first one.  The thread has to go on
   there.  If it goes to another processor, that one has to be woken as well,
   with an interrupt between processors.  */

#include <syscalls.h>
#include <testlib.h>

#define SLEEPS		200
#define PROCESSORS	256

static int times[PROCESSORS];

/* The number of this processor's local APIC.  QEMU counts from 0, and it is
   the first processor that gets the clock interrupt.  */
static unsigned int
this_processor (void)
{
  unsigned int a = 1, b, c = 0, d;

  asm volatile ("cpuid" : "+a" (a), "=b" (b), "+c" (c), "=d" (d));
  return b >> 24;
}

int
main (int argc, char *argv[], int envc, char *envp[])
{
  int i;

  for (i = 0; i < SLEEPS; i++)
    {
      msleep (10);
      times[this_processor ()]++;
    }

  for (i = 0; i < PROCESSORS; i++)
    if (times[i])
      printf ("%d of %d times on processor %d\n", times[i], SLEEPS, i);
  /* Now and then the first processor has something else to do.  */
  ASSERT (times[0] > SLEEPS / 2,
          "a processor that was awake has woken another one");
  return 0;
}
