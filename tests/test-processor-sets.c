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
#include <string.h>

#include <mach/mach_types.h>
#include <mach/processor_info.h>
#include <mach_host.user.h>
#include <mach.user.h>

/*
 * Checks which processors the processor sets hold, and that the threads of an
 * ordinary task run on the processors of the default set and on no other.
 *
 * By default the boot processor serves the default set and, on a
 * multiprocessor kernel, the other processors are in a second set.  The
 * "default_pset_cpus=N" kernel option puts processors 0 to N-1 in the default
 * set; with N at least the number of processors it is the only set.  The boot
 * script passes the kernel command line as the third argument.
 */

#define OPTION		"default_pset_cpus="
#define MAX_THREADS	16
#define SPIN_MS		1000

static volatile int stop;
static volatile unsigned int finished;
/* The processors the threads have run on, one bit for each APIC ID.  */
static volatile unsigned int ordinary_cpus, other_cpus;
static mach_port_t other_set;

/* The number of processors COMMAND_LINE asks for in the default set, 0 if it
   does not ask.  The kernel ignores a value which is not a positive number.  */
static unsigned long asked_default_cpus(const char *command_line)
{
  const char *value;
  unsigned long n = 0;

  if (strncmp(command_line, OPTION, strlen(OPTION)) == 0)
    value = command_line + strlen(OPTION);
  else if ((value = strstr(command_line, " " OPTION)) != NULL)
    value += strlen(" " OPTION);
  else
    return 0;
  for (; *value >= '0' && *value <= '9'; value++)
    if (n < 100000)
      n = n * 10 + (*value - '0');
  return n;
}

/* The APIC ID of the processor this runs on.  */
static unsigned int apic_id(void)
{
  unsigned int a = 1, b, c = 0, d;

  __asm__ volatile("cpuid" : "+a" (a), "=b" (b), "+c" (c), "=d" (d));
  return b >> 24;
}

static unsigned int count_bits(unsigned int mask)
{
  unsigned int count = 0;

  for (; mask != 0; mask &= mask - 1)
    count++;
  return count;
}

static void record_processors(volatile unsigned int *cpus)
{
  while (!stop) {
    unsigned int id = apic_id();
    ASSERT(id < 32, "unexpected APIC ID");
    __atomic_fetch_or(cpus, 1u << id, __ATOMIC_RELAXED);
  }
  __atomic_add_fetch(&finished, 1, __ATOMIC_RELEASE);
  thread_terminate(mach_thread_self());
  FAILURE("thread_terminate");
}

static void ordinary_thread(void *arg)
{
  (void)arg;
  record_processors(&ordinary_cpus);
}

static void other_thread(void *arg)
{
  (void)arg;
  int err = thread_assign(mach_thread_self(), other_set);
  ASSERT_RET(err, "thread_assign");
  record_processors(&other_cpus);
}

/* Keep more threads than processors busy in each set for a while, and see
   which processors they ran on.  */
static void test_where_threads_run(int default_count, int other_count)
{
  unsigned int ordinary = 2 * default_count, others = 2 * other_count;

  if (ordinary > MAX_THREADS)
    ordinary = MAX_THREADS;
  if (others > MAX_THREADS)
    others = MAX_THREADS;
  for (unsigned int i = 0; i < ordinary; i++)
    test_thread_start(mach_task_self(), ordinary_thread, 0);
  for (unsigned int i = 0; i < others; i++)
    test_thread_start(mach_task_self(), other_thread, 0);

  msleep(SPIN_MS);
  stop = 1;
  while (__atomic_load_n(&finished, __ATOMIC_ACQUIRE) < ordinary + others)
    msleep(10);

  printf("ordinary threads ran on processors 0x%x, threads of the other set "
         "on 0x%x\n", ordinary_cpus, other_cpus);
  ASSERT(count_bits(ordinary_cpus) == default_count,
         "ordinary threads did not run on the processors of the default set");
  ASSERT(count_bits(other_cpus) == other_count,
         "threads of the other set did not run on its processors");
  ASSERT((ordinary_cpus & other_cpus) == 0,
         "an ordinary thread ran on a processor of the other set");
}

static void test_processor_sets(unsigned long asked)
{
  mach_port_t thishost = mach_host_self();
  host_basic_info_data_t hbi;
  mach_msg_type_number_t count = HOST_BASIC_INFO_COUNT;
  int err;

  err = host_info(thishost, HOST_BASIC_INFO, (host_info_t)&hbi, &count);
  ASSERT_RET(err, "host_info");
  ASSERT(hbi.avail_cpus > 0, "no available CPU");

  mach_port_t assigned = MACH_PORT_NULL;
  err = task_get_assignment(mach_task_self(), &assigned);
  ASSERT_RET(err, "task_get_assignment");

  processor_set_name_array_t psets = 0;
  mach_msg_type_number_t npsets = 0;
  err = host_processor_sets(thishost, &psets, &npsets);
  ASSERT_RET(err, "host_processor_sets");

  int assigned_processors = -1, other_processors = 0;
  for (mach_msg_type_number_t i = 0; i < npsets; i++) {
    processor_set_basic_info_data_t bi;
    mach_msg_type_number_t cnt = PROCESSOR_SET_BASIC_INFO_COUNT;
    mach_port_t host = MACH_PORT_NULL;
    err = processor_set_info(psets[i], PROCESSOR_SET_BASIC_INFO, &host,
                             (processor_set_info_t)&bi, &cnt);
    ASSERT_RET(err, "processor_set_info");
    if (psets[i] == assigned)
      assigned_processors = bi.processor_count;
    else {
      other_processors = bi.processor_count;
      err = host_processor_set_priv(host_priv(), psets[i], &other_set);
      ASSERT_RET(err, "host_processor_set_priv");
    }
  }
  printf("processor sets %u, assigned set processors %d, other set "
         "processors %d, available cpus %d, asked for %u\n",
         (unsigned)npsets, assigned_processors, other_processors,
         hbi.avail_cpus, (unsigned)asked);

  if (asked >= (unsigned long)hbi.avail_cpus) {
    ASSERT(npsets == 1, "a second processor set was made");
    ASSERT(assigned_processors == hbi.avail_cpus,
           "the default set does not hold every processor");
  } else if (hbi.max_cpus == 1) {
    ASSERT(npsets == 1, "a uniprocessor kernel has one processor set");
    ASSERT(assigned_processors == 1, "the default set holds one processor");
  } else {
    ASSERT(npsets == 2, "a multiprocessor kernel has two processor sets");
    ASSERT(assigned_processors == (asked > 0 ? (int)asked : 1),
           "the default set does not hold the processors asked for");
    ASSERT(other_processors == hbi.avail_cpus - assigned_processors,
           "the other set does not hold the other processors");
  }

  test_where_threads_run(assigned_processors, other_processors);
}

int main(int argc, char *argv[], int envc, char *envp[])
{
  ASSERT(argc > 3, "the kernel command line was not passed");
  test_processor_sets(asked_default_cpus(argv[3]));
  return 0;
}
