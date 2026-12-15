/*
 *  Copyright (C) 2023 Free Software Foundation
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

#ifndef COPY_USER_H
#define COPY_USER_H

#include <stdint.h>
#include <sys/types.h>

#include <machine/locore.h>
#include <mach/message.h>

int copyinmsg(
	const void	*userbuf,
	void		*kernelbuf,
	size_t		usize,
	size_t		ksize);

#ifdef __LP64__
/* Defined in copy_user.c for both USER32 and 64-bit paths; the
 * 64-bit form adds the header-only copyout32 fast path. */
extern int copyoutmsg(
	const void	*kernelbuf,
	void		*userbuf,
	size_t		kn);
#else
#define copyoutmsg	copyout
#endif

/*
 * The copyin_32to64() and copyout_64to32() routines are meant for data types
 * that have different size in kernel and user space. They should be independent
 * of endianness and hopefully can be reused on all archs.
 * These types are e.g.:
 * - port names vs port pointers, on a 64-bit kernel
 * - memory addresses, on a 64-bit kernel and 32-bit user
 */

static inline int copyin_32to64(const uint32_t *uaddr, uint64_t *kaddr)
{
  uint32_t rkaddr;
  int ret;
  ret = copyin(uaddr, &rkaddr, sizeof(uint32_t));
  if (ret)
    return ret;
  *kaddr = rkaddr;
  return 0;
}

static inline int copyout_64to32(const uint64_t *kaddr, uint32_t *uaddr)
{
  uint32_t rkaddr=*kaddr;
  return copyout(&rkaddr, uaddr, sizeof(uint32_t));
}

static inline int copyin_address(const rpc_vm_offset_t *uaddr, vm_offset_t *kaddr)
{
#ifdef USER32
  return copyin_32to64(uaddr, kaddr);
#else /* USER32 */
  return copyin(uaddr, kaddr, sizeof(*uaddr));
#endif /* USER32 */
}

static inline int copyout_address(const vm_offset_t *kaddr, rpc_vm_offset_t *uaddr)
{
#ifdef USER32
  return copyout_64to32(kaddr, uaddr);
#else /* USER32 */
  return copyout(kaddr, uaddr, sizeof(*kaddr));
#endif /* USER32 */
}

static inline int copyin_port(const mach_port_name_t *uaddr, mach_port_t *kaddr)
{
#ifdef __LP64__
  return copyin_32to64(uaddr, kaddr);
#else /* __LP64__ */
  return copyin(uaddr, kaddr, sizeof(*uaddr));
#endif /* __LP64__ */
}

static inline int copyout_port(const mach_port_t *kaddr, mach_port_name_t *uaddr)
{
#ifdef __LP64__
  return copyout_64to32(kaddr, uaddr);
#else /* __LP64__ */
  return copyout(kaddr, uaddr, sizeof(*kaddr));
#endif /* __LP64__ */
}

/*
 * Bulk helpers for out-of-line port arrays: one faulting copy of the
 * narrow user array, widened/narrowed in kernel memory.  copyin widens
 * in place backwards (element i: 4*i -> 8*i), which is safe only
 * because the narrow array sits at the head of the destination.
 */

static inline int copyin_ports(const mach_port_name_t *uaddr, mach_port_t *kaddr, natural_t number)
{
#ifdef __LP64__
  if (number == 0)
    return 0;
  if (copyin(uaddr, kaddr, sizeof(mach_port_name_t) * number))
    return 1;
  for (natural_t i = number; i != 0; i--)
    kaddr[i - 1] = ((mach_port_name_t *)kaddr)[i - 1];
  return 0;
#else /* __LP64__ */
  return copyin(uaddr, kaddr, sizeof(mach_port_t) * number);
#endif /* __LP64__ */
}

/*
 * Narrow into a stack buffer for one bulk copy-out; larger arrays fall
 * back to per-element copies to bound kernel stack use.
 */
#define COPYOUT_PORTS_STACK_MAX 64

static inline int copyout_ports(const mach_port_t *kaddr, mach_port_name_t *uaddr, natural_t number)
{
#ifdef __LP64__
  if (number <= COPYOUT_PORTS_STACK_MAX)
    {
      mach_port_name_t tmp[COPYOUT_PORTS_STACK_MAX];
      natural_t i;
      for (i = 0; i < number; i++)
        tmp[i] = (mach_port_name_t)kaddr[i];
      return copyout(tmp, uaddr, sizeof(mach_port_name_t) * number);
    }
  else
    {
      natural_t i;
      for (i = 0; i < number; i++)
        if (copyout_port(kaddr + i, uaddr + i))
          return 1;
      return 0;
    }
#else /* __LP64__ */
  return copyout(kaddr, uaddr, sizeof(mach_port_t) * number);
#endif /* __LP64__ */
}

#if defined(__LP64__) && defined(USER32)
/* For 32 bit userland, kernel and user land messages are not the same size. */
size_t msg_usize(const mach_msg_header_t *kmsg);
#else
static inline size_t msg_usize(const mach_msg_header_t *kmsg)
{
  return kmsg->msgh_size;
}
#endif /* __LP64__ && USER32 */

#endif /* COPY_USER_H */
