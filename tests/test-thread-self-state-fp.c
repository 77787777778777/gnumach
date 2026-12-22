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

#include <syscalls.h>
#include <testlib.h>

#include <mach/mach_types.h>
#include <mach/machine/thread_status.h>

/*
 * A thread that sets its own floating point state while it is using the
 * FPU must find the new state there afterwards.
 */

/* All exceptions masked; double precision, and extended precision rounding
   toward zero.  */
#define OLD_CONTROL 0x027f
#define NEW_CONTROL 0x0f7f

int main(int argc, char *argv[], int envc, char *envp[])
{
  static struct i386_float_state state;
  unsigned short old_control = OLD_CONTROL;
  unsigned short control;
  int err;

  state.initialized = 1;
  struct i386_fp_save *save = (struct i386_fp_save *)&state.hw_state[0];
  save->fp_control = NEW_CONTROL;
  save->fp_tag = 0xffff;	/* all registers empty */

  asm volatile("fldcw %0" : : "m" (old_control));
  err = thread_set_self_state(i386_FLOAT_STATE, (natural_t *)&state,
                              i386_FLOAT_STATE_COUNT);
  ASSERT_RET(err, "thread_set_self_state");
  asm volatile("fnstcw %0" : "=m" (control));

  printf("control word 0x%x\n", control);
  ASSERT(control == NEW_CONTROL, "the state set for this thread was ignored");
  return 0;
}
