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
 * Writes characters one by one to a serial port, so that most of them start
 * its output again, while another processor takes the port's interrupts.
 * Once the output stands still, a write has to wait as soon as the queue is
 * full, until the driver notices after some seconds.
 */

#include <syscalls.h>
#include <testlib.h>

#include <device/device_types.h>
#include <mach/mach_types.h>

#include <device.user.h>
#include <mach.user.h>
#include <mach_host.user.h>

#define WRITES 50000

static uint64_t uptime(void)
{
  time_value64_t t;
  int err = host_get_uptime64(mach_host_self(), &t);

  ASSERT_RET(err, "host_get_uptime64");
  return (uint64_t)t.seconds * 1000000000ULL + (uint64_t)t.nanoseconds;
}

int main(int argc, char *argv[], int envc, char *envp[])
{
  processor_set_name_array_t sets = 0;
  mach_msg_type_number_t nsets = 0;
  mach_port_t com, control;
  uint64_t before, longest = 0;
  int err;

  err = device_open(device_priv(), D_WRITE, "com1", &com);
  if (err == D_NO_SUCH_DEVICE) {
    printf("com-output: there is no second serial port\n");
    return 0;
  }
  ASSERT_RET(err, "device_open");

  /* The first processor takes the interrupts.  */
  err = host_processor_sets(mach_host_self(), &sets, &nsets);
  ASSERT_RET(err, "host_processor_sets");
  if (nsets > 1) {
    err = host_processor_set_priv(host_priv(), sets[nsets - 1], &control);
    ASSERT_RET(err, "host_processor_set_priv");
    err = thread_assign(mach_thread_self(), control);
    ASSERT_RET(err, "thread_assign");
  }

  before = uptime();
  for (unsigned int i = 1; i <= WRITES; i++) {
    int written = 0;

    err = device_write_inband(com, 0, 0, "x", 1, &written);
    ASSERT_RET(err, "device_write_inband");
    ASSERT(written == 1, "the character was not taken");
    if (i % 500 == 0) {
      uint64_t now = uptime();

      if (now - before > longest)
        longest = now - before;
      if (longest > 3000000000ULL) {
        printf("com-output: 500 writes up to number %u took %u ms\n", i,
               (unsigned int)(longest / 1000000));
        FAILURE("the output stood still");
      }
      before = now;
    }
  }
  printf("com-output: %u writes from %s processor, 500 of them took up to"
         " %u ms\n", WRITES, nsets > 1 ? "another" : "the same",
         (unsigned int)(longest / 1000000));
  return 0;
}
