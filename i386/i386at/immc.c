/*
 * Copyright (c) 1995-1994 The University of Utah and
 * the Computer Systems Laboratory at the University of Utah (CSL).
 * All rights reserved.
 *
 * Permission to use, copy, modify and distribute this software is hereby
 * granted provided that (1) source code retains these copyright, permission,
 * and disclaimer notices, and (2) redistributions including binaries
 * reproduce the notices in supporting documentation, and (3) all advertising
 * materials mentioning features or use of this software display the following
 * acknowledgement: ``This product includes software developed by the
 * Computer Systems Laboratory at the University of Utah.''
 *
 * THE UNIVERSITY OF UTAH AND CSL ALLOW FREE USE OF THIS SOFTWARE IN ITS "AS
 * IS" CONDITION.  THE UNIVERSITY OF UTAH AND CSL DISCLAIM ANY LIABILITY OF
 * ANY KIND FOR ANY DAMAGES WHATSOEVER RESULTING FROM THE USE OF THIS SOFTWARE.
 *
 * CSL requests users of this software to return to csl-dist@cs.utah.edu any
 * improvements that they make and grant CSL redistribution rights.
 *
 *      Author: Bryan Ford, University of Utah CSL
 */

#if	ENABLE_IMMEDIATE_CONSOLE

#include <device/cons.h>
#include <mach/boolean.h>
#include <mach/machine/multiboot.h>
#include <mach/machine/multiboot2.h>
#include <i386/pat.h>
#include <i386/vm_param.h>
#include <i386at/immc.h>
#include <vm/pmap.h>
#include <string.h>

#ifdef __x86_64__
#include <i386at/fb_disp.h>
#endif

/* This is a special "feature" (read: kludge)
   intended for use only for kernel debugging.
   It enables an extremely simple console output mechanism
   that sends text straight to CGA/EGA/VGA video memory.
   It has the nice property of being functional right from the start,
   so it can be used to debug things that happen very early
   before any devices are initialized.  */

static uint32_t immc_cols = 80;
#ifdef __x86_64__
static uint32_t immc_rows = 25;
#endif

static void
immc_ega_scroll (void)
{
  memmove((void *) phystokv(0xb8000),
	  (void *) phystokv(0xb8000+80*2), 80*2*24);
  memset((void *) phystokv((0xb8000+80*2*24)), 0, 80*2);
}

static void
immc_ega_putc (uint32_t col, char c)
{
  volatile unsigned char *p;

  p = (void *) phystokv(0xb8000 + 80*2*24 + col*2);
  p[0] = c;
  p[1] = 0x0f;
}

void (*immc_disp_scroll) (void) = immc_ega_scroll;
void (*immc_disp_putc) (uint32_t col, char c) = immc_ega_putc;

static void
immc_putc(char c)
{
	static uint32_t ofs = UINT32_MAX;

	if (ofs == UINT32_MAX || ofs >= immc_cols)
	{
		ofs = 0;
		immc_putc('\n');
	}

	if (c == '\n')
	{
		immc_disp_scroll();
		ofs = 0;
	}
	else if (c == '\r')
	{
		ofs = 0;
	}
	else if (c == '\t')
	{
               ofs = (ofs & ~7U) + 8;
	}
	else
	{
		if (ofs >= immc_cols)
		{
			immc_putc('\r');
			immc_putc('\n');
		}

		immc_disp_putc (ofs, c);
		ofs++;
	}
}

/* The frame buffer immediate console is only supported on 64 bit. It
   is assumed that any 32 bit kernel would be running on a traditional
   BIOS with an EGA like display being available.
 */
#ifdef __x86_64__

/* Keep determination of the frame buffer mapping very simple by
   choosing a page table L4 slot that is unused and map it there. */
#ifndef KERNEL_MAP_BASE
#error  KERNEL_MAP_BASE undefined
#endif

#if KERNEL_MAP_BASE >= (1U << L4SHIFT) && KERNEL_MAP_BASE < (2U << L4SHIFT)
#define IMMC_FB_L4_INDEX 0x1FFUL
#else
#define IMMC_FB_L4_INDEX 1UL
#endif
#define IMMC_FB_VADDR ((void *)(IMMC_FB_L4_INDEX << L4SHIFT))

/* This definition of IMMC_FB_NUM_PAGETABLES is sufficient to map a
   32bpp frame buffer of size 1920x1080. */
#define IMMC_FB_NUM_PAGETABLES 4
#define IMMC_MAXCOLS 160
#define IMMC_MAXROWS  60

static uint8_t  immc_matrix[IMMC_MAXCOLS * IMMC_MAXROWS];
static uint8_t *immc_fb_vaddr;

/* IMMC_SCROLL_DOWN can be defined to begin the output at the top of
   the screen and scroll down. This is not particularly useful other
   than to provide a means to test fb_disp_mvdown(). */
static void
immc_fb_scroll (void)
{
#ifndef IMMC_SCROLL_DOWN
  if (immc_rows > 1)
    fb_disp_mvup (immc_cols, 0, immc_cols * (immc_rows - 1));

  fb_disp_clear ((immc_rows - 1) * immc_cols, immc_cols);
#else
  if (immc_rows > 1)
    fb_disp_mvdown((immc_cols * (immc_rows - 1)) - 1,
		   (immc_cols * immc_rows) - 1,
		   immc_cols * (immc_rows - 1));

  fb_disp_clear(0, immc_cols);
#endif
}

static void
immc_fb_putc (uint32_t col, char c)
{
#ifndef IMMC_SCROLL_DOWN
  fb_disp_put(col + (immc_cols * (immc_rows - 1)), c);
#else
  fb_disp_put(col, c);
#endif
}

static pt_entry_t
immc_l3_table[NPTES] __aligned(PAGE_SIZE);
static pt_entry_t
immc_l2_table[NPTES] __aligned(PAGE_SIZE);
static pt_entry_t
immc_l1_tables[IMMC_FB_NUM_PAGETABLES][NPTES] __aligned(PAGE_SIZE);

/* A successful initialisation results in a non-NULL immc_fb_vaddr. */
static void
immc_enable_fb(const uint64_t paddr,
	       const uint32_t pitch,
	       const uint32_t width,
	       const uint32_t height,
	       const uint8_t  bpp)
{
  uint64_t fb_size = ((uint64_t)pitch * (uint64_t)height);

  const uint64_t paddr_end = (round_page (paddr + fb_size) - 1);
  uint64_t paddr_map = trunc_page (paddr);

  /* Check for invalid input parameters. */
  if (pitch == 0 || paddr_end < paddr_map)
    return;

  memset (immc_l3_table, 0, sizeof (immc_l3_table));
  memset (immc_l2_table, 0, sizeof (immc_l2_table));

  static_assert (IMMC_FB_NUM_PAGETABLES < NPTES);

  pt_mem_type_t mem_type;

  if (! x86_pat_memtype_to_pte (X86_PAT_WC, &mem_type))
    mem_type = x86_pat_uncached ();

  /* Map as much of the frame buffer as possible given the limit of
     IMMC_FB_NUM_PAGETABLES page tables. */
  for (unsigned int i = 0;
       i < IMMC_FB_NUM_PAGETABLES && paddr_map < paddr_end;
       i++)
    {
      immc_l2_table[i] = (pa_to_pte (_kvtophys (&immc_l1_tables[i]))
			  | INTEL_PTE_VALID | INTEL_PTE_WRITE);

      for (unsigned int j = 0; j < NPTES; j++)
	{
	  if (paddr_map < paddr_end)
	    {
	      immc_l1_tables[i][j] = (pa_to_pte (paddr_map)
				     | mem_type
				     | INTEL_PTE_VALID | INTEL_PTE_WRITE);
	      paddr_map += PAGE_SIZE;
	    }
	  else
	    immc_l1_tables[i][j] = 0UL;
	}
    }

  immc_l3_table[0] = (pa_to_pte (_kvtophys (&immc_l2_table))
		      | INTEL_PTE_VALID | INTEL_PTE_WRITE);

  uint32_t mapped_height = ((paddr_map - paddr) / pitch);

  if (mapped_height > height)
    mapped_height = height;

  pt_entry_t *l4_vaddr = (pt_entry_t *)phystokv (get_cr3 ());

  if (l4_vaddr != NULL && l4_vaddr[IMMC_FB_L4_INDEX] == 0)
    {
      l4_vaddr[IMMC_FB_L4_INDEX] =
	(pa_to_pte (_kvtophys (&immc_l3_table))
	 | INTEL_PTE_VALID | INTEL_PTE_WRITE);

      if (fb_disp_init (IMMC_FB_VADDR, pitch, width, mapped_height, bpp))
	{
	  immc_rows = fb_disp_max_rows();
	  immc_cols = fb_disp_max_cols();

	  if (immc_rows > IMMC_MAXROWS)
	    immc_rows = IMMC_MAXROWS;

	  if (immc_cols > IMMC_MAXCOLS)
	    immc_cols = IMMC_MAXCOLS;

	  if (fb_disp_set_dimensions (immc_cols, immc_rows, immc_matrix))
	    immc_fb_vaddr = IMMC_FB_VADDR;
	}

      if (immc_fb_vaddr == NULL)
	{
	  l4_vaddr[IMMC_FB_L4_INDEX] = 0UL;
	  flush_tlb ();
	}
    }
}
#endif /* __x86_64__ */

void
immc_enable(const void *mbi, const uint32_t magic)
{
#ifdef __x86_64__
  if (magic == MULTIBOOT_LOADER_MAGIC)
    {
      const struct multiboot_raw_info *mb1 =
	(const struct multiboot_raw_info *)mbi;

      if (mb1->flags & MULTIBOOT_FRAMEBUFFER
	  && mb1->fb_info.framebuffer_type == MULTIBOOT_FRAMEBUFFER_TYPE_RGB)
	{
	  immc_enable_fb(mb1->fb_info.framebuffer_addr,
			 mb1->fb_info.framebuffer_pitch,
			 mb1->fb_info.framebuffer_width,
			 mb1->fb_info.framebuffer_height,
			 mb1->fb_info.framebuffer_bpp);
	}
    }
  else if (magic == MULTIBOOT2_BOOTLOADER_MAGIC)
    {
      const struct multiboot2_raw_info *mb2 =
	(const struct multiboot2_raw_info *)mbi;
      const struct multiboot2_tag_framebuffer *fb_tag = NULL;
      const uint32_t tags_len =
	(mb2->total_size - offsetof(struct multiboot2_raw_info, content));
      uint32_t offset = 0;

      while (offset < tags_len)
	{
	  const struct multiboot2_tag *tag =
	    (const struct multiboot2_tag *)&mb2->content[offset];

	  if (tag->type == MULTIBOOT2_TAG_TYPE_FRAMEBUFFER)
	    {
	      fb_tag = (const struct multiboot2_tag_framebuffer *)tag;

	      if (fb_tag->common.framebuffer_type
		  == MULTIBOOT2_FRAMEBUFFER_TYPE_RGB)
		{
		  immc_enable_fb(fb_tag->common.framebuffer_addr,
				 fb_tag->common.framebuffer_pitch,
				 fb_tag->common.framebuffer_width,
				 fb_tag->common.framebuffer_height,
				 fb_tag->common.framebuffer_bpp);
		  break;
		}
	    }

	  offset += MULTIBOOT2_NEXT_TAG_OFFSET(tag->size);
	}
    }

  if (immc_fb_vaddr != NULL)
    {
      immc_disp_scroll = immc_fb_scroll;
      immc_disp_putc = immc_fb_putc;

      fb_disp_cls();
    }
#endif /* __x86_64__ */

  romputc = immc_putc;
}

/* kernel_pmap is not locked in this module. The immediate console is
   operational only during early boot when there is 1 active CPU. */
void
immc_pmap_configure (void)
{
#ifdef __x86_64__
  if (immc_fb_vaddr != NULL &&
      kernel_pmap->l4base[IMMC_FB_L4_INDEX] == 0UL)
    {
      kernel_pmap->l4base[IMMC_FB_L4_INDEX] =
	(pa_to_pte (_kvtophys (&immc_l3_table))
	 | INTEL_PTE_VALID | INTEL_PTE_WRITE);
    }
#endif /* __x86_64__ */
}

void
immc_disable (void)
{
#ifdef __x86_64__
  if (immc_fb_vaddr != NULL)
    {
      kernel_pmap->l4base[IMMC_FB_L4_INDEX] = 0UL;
      flush_tlb();
      immc_fb_vaddr = NULL;
    }
#endif /* __x86_64__ */

  romputc = NULL;
}
#endif /* ENABLE_IMMEDIATE_CONSOLE */
