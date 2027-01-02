/*
  RPCEmu - An Acorn system emulator

  Copyright (C) 2005-2010 Sarah Walker
  Copyright (C) 2025-2026 Andy Timmins

  This program is free software; you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation; either version 2 of the License, or
  (at your option) any later version.

  This program is distributed in the hope that it will be useful,
  but WITHOUT ANY WARRANTY; without even the implied warranty of
  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
  GNU General Public License for more details.

  You should have received a copy of the GNU General Public License
  along with this program; if not, write to the Free Software
  Foundation, Inc., 675 Mass Ave, Cambridge, MA 02139, USA.
 */

/* Memory handling */
#include <assert.h>

#include "rpcemu.h"
#include "vidc20.h"
#include "mem.h"
#include "openbus.h"
#include "iomd.h"
#include "ide.h"
#include "arm.h"
#include "cp15.h"
#include "superio.h"
#include "podules.h"
#include "gfxcard.h"
#include "savestate.h"
#include "fdc.h"

/* References -
   Acorn Risc PC - Technical Reference Manual
*/

uint32_t *ram00 = NULL; /**< Word pointer to SIMM 0 Bank 0 of physical RAM */
uint32_t *ram01 = NULL; /**< Word pointer to SIMM 0 Bank 1 of physical RAM */
uint32_t *ram1  = NULL; /**< Word pointer to SIMM 1 of physical RAM */
uint32_t *sdram0 = NULL; /**< Word pointer to Kinetic on-card SDRAM bank 0 (128MB) */
uint32_t *sdram1 = NULL; /**< Word pointer to Kinetic on-card SDRAM bank 1 (128MB) */
uint32_t *rom   = NULL; /**< Word pointer to ROM */
uint32_t *vram  = NULL; /**< Word pointer to Video RAM */

int mmu = 0;     /**< Bool of whether the MMU is enabled */
int memmode = 0; /**< Bool of whether ARM is in a privileged mode */
static int memcache_memmode = -1; /**< memmode the single-entry caches were filled under */

uint32_t mem_rammask; /**< Mask used for SIMM Bank 0/1 to handle the repeating address space */
uint32_t mem_vrammask; /**< Mask used for VRAM to handle the repeating address space */

static uint8_t *ramb00 = NULL; /**< Byte pointer to SIMM 0 Bank 0 of physical RAM */
static uint8_t *ramb01 = NULL; /**< Byte pointer to SIMM 0 Bank 1 of physical RAM */
static uint8_t *ramb1  = NULL; /**< Byte pointer to SIMM 1 of physical RAM */
static uint8_t *sdramb0 = NULL; /**< Byte pointer to Kinetic SDRAM bank 0 */
static uint8_t *sdramb1 = NULL; /**< Byte pointer to Kinetic SDRAM bank 1 */

#define SDRAM_BANK_SIZE  (128 * 1024 * 1024) /**< Kinetic SDRAM bank size */
#define SDRAM_BANK_MASK  0x7ffffff            /**< 128MB address mask within an SDRAM bank */

/**
 * Address mask within SIMM 1.
 *
 * SIMM 1 is not shaped like SIMM 0. SIMM 0 is two banks of mem_rammask + 1
 * bytes, one at 0x10000000 and one at 0x14000000; SIMM 1 is a single 128MB
 * block spanning 0x18000000-0x1fffffff, fitted only on a 256MB machine. So it
 * needs its own mask, and using mem_rammask on it folds its upper half onto its
 * lower half.
 */
#define SIMM1_MASK       0x7ffffff
uint8_t *romb = NULL;          /**< Byte pointer to ROM */
static uint8_t *vramb  = NULL; /**< Byte pointer to Video RAM */

static uint32_t readmemcache = 0,readmemcache2 = 0;
static uint32_t writememcache = 0,writememcache2 = 0;
static uint32_t writemembcache = 0,writemembcache2 = 0;

static uint32_t phys_space_mask; /**< Mask used to convert to physical memory address space */

/**
 * Expand an 8-bit I/O read into a 32-bit word with all byte lanes aliased.
 */
static uint32_t
mem_io_byte_to_word(uint8_t val)
{
	return (uint32_t) val * 0x01010101u;
}

void clearmemcache(void)
{
	readmemcache = 0xffffffff;
	writememcache = 0xffffffff;
	writemembcache = 0xffffffff;
	memcache_memmode = -1;
}

/*
 * Drop the single-entry page caches if the privilege level has changed.
 *
 * These three cache "last page translated" and are consulted before
 * translateaddress(), so unlike the TLB they have nowhere to keep permissions.
 * Rather than give each one a permission mask, they are simply invalidated when
 * privilege changes, which costs three stores and happens only on the slow path.
 */
static inline void
memcache_check_mode(void)
{
	if (memcache_memmode != memmode) {
		memcache_memmode = memmode;
		readmemcache = 0xffffffff;
		writememcache = 0xffffffff;
		writemembcache = 0xffffffff;
	}
}

static int vraddrlpos[2], vwaddrlpos[2];

/* Entries installed since the last reset, so a reset visits only those */
static int vraddrlfill[2], vwaddrlfill[2];

/**
 * Drop every fast-map entry, read and write, at both privilege levels.
 *
 * Called on each guest TLB flush. RISC OS flushes once per page it remaps, so
 * moving a few MB of memory flushes ~100,000 times; walking only the entries
 * added since the previous flush keeps that from scanning the whole ring each
 * time.
 */
void
mem_vaddr_reset(void)
{
	int m, k;

	for (m = 0; m < 2; m++) {
		uintptr_t *rmap = mem_read_map(m);
		uintptr_t *wmap = mem_write_map(m);

		for (k = 1; k <= vraddrlfill[m]; k++) {
			const int c = (vraddrlpos[m] - k) & (VADDR_RING_SIZE - 1);

			if (vraddrls[m][c] != 0xffffffff) {
				rmap[vraddrls[m][c]] = 0xffffffff;
				vraddrls[m][c] = 0xffffffff;
				vraddrphys[m][c] = 0xffffffff;
			}
		}
		for (k = 1; k <= vwaddrlfill[m]; k++) {
			const int c = (vwaddrlpos[m] - k) & (VADDR_RING_SIZE - 1);

			if (vwaddrls[m][c] != 0xffffffff) {
				wmap[vwaddrls[m][c]] = 0xffffffff;
				vwaddrls[m][c] = 0xffffffff;
				vwaddrphys[m][c] = 0xffffffff;
			}
		}
		vraddrlfill[m] = 0;
		vwaddrlfill[m] = 0;
	}
}

/**
 * Initialise memory (called only once on program startup)
 */
void mem_init(void)
{
	rom  = malloc(ROMSIZE);

	/* Allocate the VRAM at the largest supported size (16MB - the most that
	   fits the Risc PC's 0x02000000 VRAM aperture). The active size is
	   selected per-machine and only narrows mem_vrammask in mem_reset(). */
	vram = malloc(16 * 1024 * 1024);
	if (rom == NULL || vram == NULL) {
		fatal("Unable to allocate memory for ROM/VRAM");
	}
	romb  = (uint8_t *) rom;
	vramb = (uint8_t *) vram;
}

/**
 * Initialise/reset RAM (called on startup and emulated machine reset)
 *
 * @param ramsize Amount of RAM in megabytes
 * @param vram_size Amount of VRAM in megabytes
 */
void
mem_reset(uint32_t ramsize, uint32_t vram_size)
{
	int have_sdram;

	assert(ramsize >= 4); /* At least 4MB */
	assert(ramsize <= 512); /* At most 512MB (Kinetic); 256MB on other models */
	assert(((ramsize - 1) & ramsize) == 0); /* Must be a power of 2 */

	/* Only the Kinetic StrongARM card carries the extra on-card SDRAM; clamp
	   any other model back to the 256MB the motherboard IOMD can address. */
	if (machine.model != Model_Kinetic && ramsize > 256) {
		ramsize = 256;
	}

	/* Any RAM above the motherboard's 256MB lives in the two 128MB Kinetic
	   SDRAM banks (physical 0x20000000 and 0x30000000). */
	have_sdram = ramsize > 256;

	/* Convert ramsize from megabytes to bytes */
	ramsize *= (1024 * 1024);

	if (have_sdram) {
		/* The motherboard still provides its full 256MB; the surplus is SDRAM */
		ramsize = 256 * 1024 * 1024;

		sdram0 = realloc(sdram0, SDRAM_BANK_SIZE);
		sdram1 = realloc(sdram1, SDRAM_BANK_SIZE);
		if (sdram0 == NULL || sdram1 == NULL) {
			fatal("Unable to allocate memory for the Kinetic SDRAM banks");
		}
		sdramb0 = (uint8_t *) sdram0;
		sdramb1 = (uint8_t *) sdram1;
		memset(sdram0, 0, SDRAM_BANK_SIZE);
		memset(sdram1, 0, SDRAM_BANK_SIZE);
	} else {
		free(sdram0);
		free(sdram1);
		sdram0 = NULL;
		sdram1 = NULL;
		sdramb0 = NULL;
		sdramb1 = NULL;
	}

	if (ramsize == (256 * 1024 * 1024)) {
		ramsize = 128 * 1024 * 1024; /* 128MB for first SIMM */

		/* Allocate additional 128MB */
		ram1 = realloc(ram1, 128 * 1024 * 1024);
		if (ram1 == NULL) {
			fatal("Unable to allocate memory for the second 128MB SIMM");
		}
		ramb1 = (uint8_t *) ram1;
		memset(ram1, 0, 128 * 1024 * 1024);
	} else {
		free(ram1);
		ram1 = NULL;
		ramb1 = NULL;
	}

	/* Calculate mem_rammask */
	mem_rammask = (ramsize / 2) - 1;

	/* Calculate mem_vramask */
	if (vram_size != 0) {
		mem_vrammask = (vram_size * 1024 * 1024) - 1;
	} else {
		mem_vrammask = 0;
	}

	ram00 = realloc(ram00, ramsize / 2);
	ram01 = realloc(ram01, ramsize / 2);
	if (ram00 == NULL || ram01 == NULL) {
		fatal("Unable to allocate memory for RAM");
	}
	ramb00 = (uint8_t *) ram00;
	ramb01 = (uint8_t *) ram01;
	memset(ram00, 0, ramsize / 2);
	memset(ram01, 0, ramsize / 2);

	vraddrlpos[0] = vraddrlpos[1] = 0;
	vwaddrlpos[0] = vwaddrlpos[1] = 0;
	vraddrlfill[0] = vraddrlfill[1] = VADDR_RING_SIZE;
	vwaddrlfill[0] = vwaddrlfill[1] = VADDR_RING_SIZE;

	if (machine.model == Model_Phoebe || machine.model == Model_Kinetic) {
		/* 30 address bits are decoded (IOMD2 on Phoebe; the Kinetic card
		   places its SDRAM at 0x20000000/0x30000000). This gives a physical
		   memory map of 1G that repeats in the 4G address space. */
		phys_space_mask = 0x3fffffff;
	} else {
		/* 29 address bits are connected to IOMD. This results in a
		   physical memory map of 512M that repeats in the 4G address space */
		phys_space_mask = 0x1fffffff;
	}
}

/**
 * Resolve a physical RAM address to the host memory behind it, for the paths
 * that fetch straight out of RAM by physical address rather than going through
 * the MMU: sound DMA, and the VIDC cursor shape.
 *
 * Those two used to decode the address themselves, with a bit test that ignored
 * the region base and applied mem_rammask to every region. That is wrong for
 * SIMM 1, whose upper half was folded onto its lower half (see SIMM1_MASK), and
 * it does not recognise the Kinetic SDRAM banks at all, which it silently
 * treated as SIMM 0 bank 0. One decode, used by both, cannot disagree with
 * itself.
 *
 * @param      phys_addr Physical address
 * @param[out] mask      Mask to apply to addresses within the returned region
 * @return Host pointer to the base of the region, or NULL if no RAM is fitted
 *         there (the caller should then do nothing rather than read anything)
 */
const uint32_t *
mem_dma_region(uint32_t phys_addr, uint32_t *mask)
{
	*mask = mem_rammask;

	switch (phys_addr & 0x3f000000) {
	case 0x10000000: /* SIMM 0 bank 0 */
	case 0x11000000:
	case 0x12000000:
	case 0x13000000:
		return ram00;

	case 0x14000000: /* SIMM 0 bank 1 */
	case 0x15000000:
	case 0x16000000:
	case 0x17000000:
		return ram01;

	case 0x18000000: /* SIMM 1, one 128MB block, only fitted at 256MB */
	case 0x19000000:
	case 0x1a000000:
	case 0x1b000000:
	case 0x1c000000:
	case 0x1d000000:
	case 0x1e000000:
	case 0x1f000000:
		*mask = SIMM1_MASK;
		return ram1; /* NULL below 256MB */

	case 0x20000000: /* Kinetic SDRAM bank 0 */
	case 0x21000000:
	case 0x22000000:
	case 0x23000000:
	case 0x24000000:
	case 0x25000000:
	case 0x26000000:
	case 0x27000000:
	case 0x28000000:
	case 0x29000000:
	case 0x2a000000:
	case 0x2b000000:
	case 0x2c000000:
	case 0x2d000000:
	case 0x2e000000:
	case 0x2f000000:
		*mask = SDRAM_BANK_MASK;
		return sdram0; /* NULL without the Kinetic's on-card SDRAM */

	case 0x30000000: /* Kinetic SDRAM bank 1 */
	case 0x31000000:
	case 0x32000000:
	case 0x33000000:
	case 0x34000000:
	case 0x35000000:
	case 0x36000000:
	case 0x37000000:
	case 0x38000000:
	case 0x39000000:
	case 0x3a000000:
	case 0x3b000000:
	case 0x3c000000:
	case 0x3d000000:
	case 0x3e000000:
	case 0x3f000000:
		*mask = SDRAM_BANK_MASK;
		return sdram1;

	default:
		/* ROM, I/O, VRAM and the podule windows. Neither caller has any
		   business fetching from those. */
		return NULL;
	}
}

/*
 * Install a page in the read maps of every privilege level allowed to read it.
 *
 * The permissions come from tlbperm[], which translateaddress2() filled when it
 * walked the tables, so this costs one array read. A privilege level that may not
 * read the page simply has no entry, and its accesses take the slow path where
 * translateaddress() raises the fault.
 *
 * Returns the biased host pointer whether or not it was installed anywhere, so
 * the caller can use it directly rather than reading a map back.
 */
static inline uintptr_t
vradd(uint32_t a, const void *v, uint32_t f, uint32_t p)
{
	const uint8_t perm = tlbperm[a >> 12];
	int privileged;

	NOT_USED(f);

	for (privileged = 0; privileged < 2; privileged++) {
		uintptr_t *map = mem_read_map(privileged);
		const uint8_t bit = privileged ? TLB_PERM_PRIV_R : TLB_PERM_USER_R;
		int pos;

		if (!(perm & bit)) {
			continue;
		}

		pos = vraddrlpos[privileged];
		if (vraddrls[privileged][pos] != 0xffffffff) {
			map[vraddrls[privileged][pos]] = 0xffffffff;
		}
		vraddrls[privileged][pos] = a >> 12;
		map[a >> 12] = (uintptr_t) v;
		vraddrphys[privileged][pos] = p;
		vraddrlpos[privileged] = (pos + 1) & (VADDR_RING_SIZE - 1);
		if (vraddrlfill[privileged] < VADDR_RING_SIZE) {
			vraddrlfill[privileged]++;
		}
	}

	return (uintptr_t) v;
}

/*
 * Install a page in the write maps of every privilege level allowed to write it.
 * As vradd(), but a write also invalidates any code compiled from the page.
 */
static inline void
vwadd(uint32_t a, const void *v, uint32_t f, uint32_t p)
{
	const uint8_t perm = tlbperm[a >> 12];
	int privileged;

	NOT_USED(f);

	/* Unconditional: a write to this page is about to happen one way or the
	   other, so anything compiled from it is stale even if no fast-path entry
	   is installed. */
	cacheclearpage(a >> 12);

	for (privileged = 0; privileged < 2; privileged++) {
		uintptr_t *map = mem_write_map(privileged);
		const uint8_t bit = privileged ? TLB_PERM_PRIV_W : TLB_PERM_USER_W;
		int pos;

		if (!(perm & bit)) {
			continue;
		}

		pos = vwaddrlpos[privileged];
		if (vwaddrls[privileged][pos] != 0xffffffff) {
			map[vwaddrls[privileged][pos]] = 0xffffffff;
		}
		vwaddrls[privileged][pos] = a >> 12;
		map[a >> 12] = (uintptr_t) v;
		vwaddrphys[privileged][pos] = p;
		vwaddrlpos[privileged] = (pos + 1) & (VADDR_RING_SIZE - 1);
		if (vwaddrlfill[privileged] < VADDR_RING_SIZE) {
			vwaddrlfill[privileged]++;
		}
	}
}

/**
 * Read a 32-bit word from a physical address.
 *
 * @param addr Physical address
 * @return 32-bit word read from given physical address
 */
uint32_t
mem_phys_read32(uint32_t addr)
{
	addr &= phys_space_mask;

	switch (addr & (phys_space_mask & 0xff000000)) { /* Select in 16MB chunks */
	case 0x00000000: /* ROM */
		return rom[(addr & 0x7fffff) >> 2];

	case 0x02000000: /* VRAM */
		if (mem_vrammask == 0)
			return 0xffffffff;
		return vram[(addr & mem_vrammask) >> 2];

	case 0x03000000: /* IO */
		/*
		 * OPEN Bus second bus master registers, 0x03600000-0x037fffff.
		 *
		 * Reserved for this by the Risc PC TRM, and left unclaimed by IOMD, so
		 * nothing here was decoded before. The layout inside the window is the
		 * card's own business; with no card fitted the read answers all ones,
		 * which is what an undriven bus gives. See openbus.h.
		 */
		if (openbus_present() && openbus_addr_in_window(addr)) {
			return openbus_reg_read(addr, OPENBUS_SIZE_32);
		}
		if ((addr & 0xc00000) == 0) {
			/* 03000000 - 033fffff */
			uint32_t bank = (addr >> 16) & 7;

			switch (bank) {
			case 0:
				/* 03000000-0300ffff is the expansion cards' MEMC space,
				   16KB a slot for slots 0-3; IOMD is at 03200000. */
				if ((addr & 0xff0000) == 0) {
					return podules_read16((addr >> 14) & 3, PODULE_IO_TYPE_MEMC, addr & 0x3fff);
				}
				/* IOMD Registers */
				return iomd_read(addr);
			case 1:
			case 2:
				if ((addr == 0x3310000) && (machine.iomd_type == IOMDType_IOMD))
					return iomd_mouse_buttons_read();
				if (addr >= 0x3010000 && addr < 0x3012000) {
					/* SuperIO */
					if ((addr & 0xffc) == 0x7c0) {
						return readidew();
					}
					{
						const uint8_t byte = superio_read(addr);
						return mem_io_byte_to_word(byte);
					}
				}
				break;
			case 4:
				/* Podule space 0, 1, 2, 3 */
				return podules_read16((addr >> 14) & 3, PODULE_IO_TYPE_IOC, addr & 0x3fff);
			case 7:
				/* Podule space 4, 5, 6, 7 */
				return podules_read16(((addr >> 14) & 3) + 4, PODULE_IO_TYPE_IOC, addr & 0x3fff);
			}
		}
		if ((machine.model == Model_Phoebe) && (addr & 0xcffffc) == 0x8007c0) {
			return readidew();
		}
		break;

	case 0x08000000: /* EASI space */
	case 0x09000000:
	case 0x0a000000:
	case 0x0b000000:
	case 0x0c000000:
	case 0x0d000000:
	case 0x0e000000:
	case 0x0f000000:
		/* The graphics card's framestore is reached directly: every pixel the
		   VDU drivers write arrives here, and going through the expansion card
		   handlers for each word would make the card unusably slow. */
		if (gfxcard_fb != NULL && (addr - gfxcard_fb_phys) < GFXCARD_FB_SIZE) {
			uint32_t v;
			memcpy(&v, &gfxcard_fb[addr - gfxcard_fb_phys], sizeof(v));
			return v;
		}
		return podules_read32((addr >> 24) & 7, PODULE_IO_TYPE_EASI, addr & 0xffffff);

	case 0x10000000: /* SIMM 0 bank 0 */
	case 0x11000000:
	case 0x12000000:
	case 0x13000000:
		return ram00[(addr & mem_rammask) >> 2];

	case 0x14000000: /* SIMM 0 bank 1 */
	case 0x15000000:
	case 0x16000000:
	case 0x17000000:
		return ram01[(addr & mem_rammask) >> 2];

	case 0x18000000: /* SIMM 1 bank 0 */
	case 0x19000000:
	case 0x1a000000:
	case 0x1b000000:
	case 0x1c000000: /* SIMM 1 bank 1 */
	case 0x1d000000:
	case 0x1e000000:
	case 0x1f000000:
		if (ram1 != NULL) {
			return ram1[(addr & 0x7ffffff) >> 2];
		}
		break;

	case 0x20000000: /* Kinetic SDRAM bank 0 */
	case 0x21000000:
	case 0x22000000:
	case 0x23000000:
	case 0x24000000:
	case 0x25000000:
	case 0x26000000:
	case 0x27000000:
	case 0x28000000: /* 128MB bank aliases on undecoded A27 */
	case 0x29000000: /* 128MB bank aliases on undecoded A27 */
	case 0x2a000000: /* 128MB bank aliases on undecoded A27 */
	case 0x2b000000: /* 128MB bank aliases on undecoded A27 */
	case 0x2c000000: /* 128MB bank aliases on undecoded A27 */
	case 0x2d000000: /* 128MB bank aliases on undecoded A27 */
	case 0x2e000000: /* 128MB bank aliases on undecoded A27 */
	case 0x2f000000: /* 128MB bank aliases on undecoded A27 */
		if (sdram0 != NULL) {
			return sdram0[(addr & SDRAM_BANK_MASK) >> 2];
		}
		break;

	case 0x30000000: /* Kinetic SDRAM bank 1 */
	case 0x31000000:
	case 0x32000000:
	case 0x33000000:
	case 0x34000000:
	case 0x35000000:
	case 0x36000000:
	case 0x37000000:
	case 0x38000000: /* 128MB bank aliases on undecoded A27 */
	case 0x39000000: /* 128MB bank aliases on undecoded A27 */
	case 0x3a000000: /* 128MB bank aliases on undecoded A27 */
	case 0x3b000000: /* 128MB bank aliases on undecoded A27 */
	case 0x3c000000: /* 128MB bank aliases on undecoded A27 */
	case 0x3d000000: /* 128MB bank aliases on undecoded A27 */
	case 0x3e000000: /* 128MB bank aliases on undecoded A27 */
	case 0x3f000000: /* 128MB bank aliases on undecoded A27 */
		if (sdram1 != NULL) {
			return sdram1[(addr & SDRAM_BANK_MASK) >> 2];
		}
		break;
	}
	return 0;
}

/**
 * Read a byte from a physical address.
 *
 * @param addr Physical address
 * @return Byte read from given physical address
 */
static uint32_t
mem_phys_read8(uint32_t addr)
{
	addr &= phys_space_mask;

	switch (addr & (phys_space_mask & 0xff000000)) { /* Select in 16MB chunks */
	case 0x00000000: /* ROM */
#ifdef _RPCEMU_BIG_ENDIAN
		addr ^= 3;
#endif
		return romb[addr & 0x7fffff];

	case 0x02000000: /* VRAM */
		if (mem_vrammask == 0)
			return 0xff;
#ifdef _RPCEMU_BIG_ENDIAN
		addr ^= 3;
#endif
		return vramb[addr & mem_vrammask];

	case 0x03000000: /* IO */
		/* OPEN Bus second bus master registers - see the note in the word
		   read path above, and openbus.h. */
		if (openbus_present() && openbus_addr_in_window(addr)) {
			return openbus_reg_read(addr, OPENBUS_SIZE_8);
		}
		if ((addr & 0xc00000) == 0) {
			/* 03000000 - 033fffff */
			uint32_t bank = (addr >> 16) & 7;

			switch (bank) {
			case 0:
				/* 03000000-0300ffff is the expansion cards' MEMC space,
				   16KB a slot for slots 0-3; IOMD is at 03200000. */
				if ((addr & 0xff0000) == 0) {
					return podules_read8((addr >> 14) & 3, PODULE_IO_TYPE_MEMC, addr & 0x3fff);
				}
				/* IOMD Registers */
				return iomd_read(addr);
			case 1:
			case 2:
				if ((addr == 0x3310000) && (machine.iomd_type == IOMDType_IOMD))
					return iomd_mouse_buttons_read();
				if (addr >= 0x3012000 && addr <= 0x302a000)
					return fdc_dma_read(addr);
				if ((addr & 0xfff400) == 0x02b000) {
					/* Network podule */
					return 0xffffffff;
				}
				if (addr >= 0x3010000 && addr < 0x3012000) {
					/* SuperIO */
					return superio_read(addr);
				}
				break;
			case 4:
				/* Podule space 0, 1, 2, 3 */
				return podules_read8((addr >> 14) & 3, PODULE_IO_TYPE_IOC, addr & 0x3fff);
			case 7:
				/* Podule space 4, 5, 6, 7 */
				return podules_read8(((addr >> 14) & 3) + 4, PODULE_IO_TYPE_IOC, addr & 0x3fff);
			}
		}
		if ((machine.model == Model_Phoebe) && (addr & 0xcff000) == 0x800000) {
			return readide((addr >> 2) & 0x3ff);
		}
		break;

	case 0x08000000: /* EASI space */
	case 0x09000000:
	case 0x0a000000:
	case 0x0b000000:
	case 0x0c000000:
	case 0x0d000000:
	case 0x0e000000:
	case 0x0f000000:
		if (gfxcard_fb != NULL && (addr - gfxcard_fb_phys) < GFXCARD_FB_SIZE) {
			return gfxcard_fb[addr - gfxcard_fb_phys];
		}
		return podules_read8((addr >> 24) & 7, PODULE_IO_TYPE_EASI, addr & 0xffffff);

	case 0x10000000: /* SIMM 0 bank 0 */
	case 0x11000000:
	case 0x12000000:
	case 0x13000000:
#ifdef _RPCEMU_BIG_ENDIAN
		addr ^= 3;
#endif
		return ramb00[addr & mem_rammask];

	case 0x14000000: /* SIMM 0 bank 1 */
	case 0x15000000:
	case 0x16000000:
	case 0x17000000:
#ifdef _RPCEMU_BIG_ENDIAN
		addr ^= 3;
#endif
		return ramb01[addr & mem_rammask];

	case 0x18000000: /* SIMM 1 bank 0 */
	case 0x19000000:
	case 0x1a000000:
	case 0x1b000000:
	case 0x1c000000: /* SIMM 1 bank 1 */
	case 0x1d000000:
	case 0x1e000000:
	case 0x1f000000:
		if (ramb1 != NULL) {
#ifdef _RPCEMU_BIG_ENDIAN
			addr ^= 3;
#endif
			return ramb1[addr & 0x7ffffff];
		}
		break;

	case 0x20000000: /* Kinetic SDRAM bank 0 */
	case 0x21000000:
	case 0x22000000:
	case 0x23000000:
	case 0x24000000:
	case 0x25000000:
	case 0x26000000:
	case 0x27000000:
	case 0x28000000: /* 128MB bank aliases on undecoded A27 */
	case 0x29000000: /* 128MB bank aliases on undecoded A27 */
	case 0x2a000000: /* 128MB bank aliases on undecoded A27 */
	case 0x2b000000: /* 128MB bank aliases on undecoded A27 */
	case 0x2c000000: /* 128MB bank aliases on undecoded A27 */
	case 0x2d000000: /* 128MB bank aliases on undecoded A27 */
	case 0x2e000000: /* 128MB bank aliases on undecoded A27 */
	case 0x2f000000: /* 128MB bank aliases on undecoded A27 */
		if (sdramb0 != NULL) {
#ifdef _RPCEMU_BIG_ENDIAN
			addr ^= 3;
#endif
			return sdramb0[addr & SDRAM_BANK_MASK];
		}
		break;

	case 0x30000000: /* Kinetic SDRAM bank 1 */
	case 0x31000000:
	case 0x32000000:
	case 0x33000000:
	case 0x34000000:
	case 0x35000000:
	case 0x36000000:
	case 0x37000000:
	case 0x38000000: /* 128MB bank aliases on undecoded A27 */
	case 0x39000000: /* 128MB bank aliases on undecoded A27 */
	case 0x3a000000: /* 128MB bank aliases on undecoded A27 */
	case 0x3b000000: /* 128MB bank aliases on undecoded A27 */
	case 0x3c000000: /* 128MB bank aliases on undecoded A27 */
	case 0x3d000000: /* 128MB bank aliases on undecoded A27 */
	case 0x3e000000: /* 128MB bank aliases on undecoded A27 */
	case 0x3f000000: /* 128MB bank aliases on undecoded A27 */
		if (sdramb1 != NULL) {
#ifdef _RPCEMU_BIG_ENDIAN
			addr ^= 3;
#endif
			return sdramb1[addr & SDRAM_BANK_MASK];
		}
		break;
	}
	return 0xff;
}

/**
 * Read a byte from a physical address for debugging.
 *
 * This function is safe to call from the debugger - it only reads
 * RAM, ROM, and VRAM directly without triggering I/O side effects
 * or data aborts. IO space returns 0.
 *
 * @param addr Physical address
 * @return Byte read from given physical address, or 0 for unmapped/IO
 */
uint32_t
mem_phys_read8_debug(uint32_t addr)
{
	addr &= phys_space_mask;

	switch (addr & (phys_space_mask & 0xff000000)) {
	case 0x00000000: /* ROM */
#ifdef _RPCEMU_BIG_ENDIAN
		addr ^= 3;
#endif
		return romb[addr & 0x7fffff];

	case 0x02000000: /* VRAM */
		if (mem_vrammask == 0)
			return 0;
#ifdef _RPCEMU_BIG_ENDIAN
		addr ^= 3;
#endif
		return vramb[addr & mem_vrammask];

	case 0x10000000: /* SIMM 0 bank 0 */
	case 0x11000000:
	case 0x12000000:
	case 0x13000000:
#ifdef _RPCEMU_BIG_ENDIAN
		addr ^= 3;
#endif
		return ramb00[addr & mem_rammask];

	case 0x14000000: /* SIMM 0 bank 1 */
	case 0x15000000:
	case 0x16000000:
	case 0x17000000:
#ifdef _RPCEMU_BIG_ENDIAN
		addr ^= 3;
#endif
		return ramb01[addr & mem_rammask];

	case 0x18000000: /* SIMM 1 bank 0 */
	case 0x19000000:
	case 0x1a000000:
	case 0x1b000000:
	case 0x1c000000: /* SIMM 1 bank 1 */
	case 0x1d000000:
	case 0x1e000000:
	case 0x1f000000:
		if (ramb1 != NULL) {
#ifdef _RPCEMU_BIG_ENDIAN
			addr ^= 3;
#endif
			return ramb1[addr & 0x7ffffff];
		}
		break;

	case 0x20000000: /* Kinetic SDRAM bank 0 */
	case 0x21000000:
	case 0x22000000:
	case 0x23000000:
	case 0x24000000:
	case 0x25000000:
	case 0x26000000:
	case 0x27000000:
	case 0x28000000: /* 128MB bank aliases on undecoded A27 */
	case 0x29000000: /* 128MB bank aliases on undecoded A27 */
	case 0x2a000000: /* 128MB bank aliases on undecoded A27 */
	case 0x2b000000: /* 128MB bank aliases on undecoded A27 */
	case 0x2c000000: /* 128MB bank aliases on undecoded A27 */
	case 0x2d000000: /* 128MB bank aliases on undecoded A27 */
	case 0x2e000000: /* 128MB bank aliases on undecoded A27 */
	case 0x2f000000: /* 128MB bank aliases on undecoded A27 */
		if (sdramb0 != NULL) {
#ifdef _RPCEMU_BIG_ENDIAN
			addr ^= 3;
#endif
			return sdramb0[addr & SDRAM_BANK_MASK];
		}
		break;

	case 0x30000000: /* Kinetic SDRAM bank 1 */
	case 0x31000000:
	case 0x32000000:
	case 0x33000000:
	case 0x34000000:
	case 0x35000000:
	case 0x36000000:
	case 0x37000000:
	case 0x38000000: /* 128MB bank aliases on undecoded A27 */
	case 0x39000000: /* 128MB bank aliases on undecoded A27 */
	case 0x3a000000: /* 128MB bank aliases on undecoded A27 */
	case 0x3b000000: /* 128MB bank aliases on undecoded A27 */
	case 0x3c000000: /* 128MB bank aliases on undecoded A27 */
	case 0x3d000000: /* 128MB bank aliases on undecoded A27 */
	case 0x3e000000: /* 128MB bank aliases on undecoded A27 */
	case 0x3f000000: /* 128MB bank aliases on undecoded A27 */
		if (sdramb1 != NULL) {
#ifdef _RPCEMU_BIG_ENDIAN
			addr ^= 3;
#endif
			return sdramb1[addr & SDRAM_BANK_MASK];
		}
		break;

	default:
		/* IO space or unmapped - return 0 without side effects */
		break;
	}
	return 0;
}

/**
 * A host pointer to guest memory at a virtual address, for bulk reading.
 *
 * mem_debug_read() translates and switches once per byte, which is right for a
 * debugger reading a word and hopeless for anything reading a megapixel: the
 * accelerators need to walk rows of a sprite. This answers where the bytes
 * actually are, and how many of them can be read before the next page has to be
 * asked about, so a caller can memcpy a run and then ask again.
 *
 * Read-only, RAM and VRAM and ROM only, so no I/O side effect is possible and
 * nothing here can fault the guest. NULL on a big-endian host, where the byte
 * order in the backing store is not the guest's and a raw pointer would hand
 * back swapped bytes; callers fall back to mem_debug_read().
 *
 * @param vaddr Virtual address
 * @param avail Set to the bytes readable from the pointer, within this page
 * @return Host pointer, or NULL if the address is unmapped or not memory
 */
const void *
mem_debug_host_ptr(uint32_t vaddr, uint32_t *avail)
{
#ifdef _RPCEMU_BIG_ENDIAN
	NOT_USED(vaddr);
	if (avail != NULL) {
		*avail = 0;
	}
	return NULL;
#else
	uint32_t phys;
	const uint8_t *base = NULL;
	uint32_t offset = 0;

	if (avail != NULL) {
		*avail = 0;
	}
	if (!mem_debug_translate(vaddr, &phys)) {
		return NULL;
	}

	/* The graphics card's framestore is memory too, and a sprite could in
	   principle be read out of it. */
	if (gfxcard_fb != NULL && phys - gfxcard_fb_phys < GFXCARD_FB_SIZE) {
		base = gfxcard_fb;
		offset = phys - gfxcard_fb_phys;
	} else {
		const uint32_t masked = phys & phys_space_mask;

		switch (masked & (phys_space_mask & 0xff000000)) {
		case 0x00000000:
			base = romb;
			offset = masked & 0x7fffff;
			break;

		case 0x02000000:
			if (mem_vrammask != 0) {
				base = vramb;
				offset = masked & mem_vrammask;
			}
			break;

		case 0x10000000: case 0x11000000: case 0x12000000: case 0x13000000:
			base = ramb00;
			offset = masked & mem_rammask;
			break;

		case 0x14000000: case 0x15000000: case 0x16000000: case 0x17000000:
			base = ramb01;
			offset = masked & mem_rammask;
			break;

		case 0x18000000: case 0x19000000: case 0x1a000000: case 0x1b000000:
		case 0x1c000000: case 0x1d000000: case 0x1e000000: case 0x1f000000:
			base = ramb1;
			offset = masked & 0x7ffffff;
			break;

		case 0x20000000: case 0x21000000: case 0x22000000: case 0x23000000:
		case 0x24000000: case 0x25000000: case 0x26000000: case 0x27000000:
		case 0x28000000: case 0x29000000: case 0x2a000000: case 0x2b000000:
		case 0x2c000000: case 0x2d000000: case 0x2e000000: case 0x2f000000:
			base = sdramb0;
			offset = masked & SDRAM_BANK_MASK;
			break;

		case 0x30000000: case 0x31000000: case 0x32000000: case 0x33000000:
		case 0x34000000: case 0x35000000: case 0x36000000: case 0x37000000:
		case 0x38000000: case 0x39000000: case 0x3a000000: case 0x3b000000:
		case 0x3c000000: case 0x3d000000: case 0x3e000000: case 0x3f000000:
			base = sdramb1;
			offset = masked & SDRAM_BANK_MASK;
			break;

		default:
			/* I/O space or unmapped: not memory, and not ours to read. */
			break;
		}
	}

	if (base == NULL) {
		return NULL;
	}

	/*
	 * One page at a time, whatever the backing store could offer. Consecutive
	 * virtual pages are not consecutive physical ones, so a run that crossed a
	 * page boundary here would silently read the wrong memory.
	 */
	if (avail != NULL) {
		*avail = 0x1000u - (vaddr & 0xfffu);
	}
	return base + offset;
#endif
}

/**
 * Write a byte to a physical address for debugging.
 *
 * The counterpart of mem_phys_read8_debug(), and deliberately narrower: it
 * writes RAM and VRAM only, so it cannot trigger I/O side effects or data
 * aborts. ROM is refused rather than silently ignored, because a debugger that
 * appears to poke ROM and does nothing is worse than one that says it cannot.
 *
 * Writing RAM behind the emulator's back does not invalidate any recompiled
 * code, so poking an address the guest is executing from will keep running the
 * old instructions. That is a real limit, but the recompiler's own
 * invalidation is driven from guest writes and reaching it from here would
 * mean taking the write path this function exists to avoid.
 *
 * @param addr Physical address
 * @param val  Byte to write
 * @return 1 if it was written, 0 for ROM, I/O or unmapped
 */
int
mem_phys_write8_debug(uint32_t addr, uint8_t val)
{
	addr &= phys_space_mask;

	switch (addr & (phys_space_mask & 0xff000000)) {
	case 0x00000000: /* ROM: refused, it is not writable on real hardware either */
		return 0;

	case 0x02000000: /* VRAM */
		if (mem_vrammask == 0)
			return 0;
#ifdef _RPCEMU_BIG_ENDIAN
		addr ^= 3;
#endif
		vramb[addr & mem_vrammask] = val;
		return 1;

	case 0x10000000: /* SIMM 0 bank 0 */
	case 0x11000000:
	case 0x12000000:
	case 0x13000000:
#ifdef _RPCEMU_BIG_ENDIAN
		addr ^= 3;
#endif
		ramb00[addr & mem_rammask] = val;
		return 1;

	case 0x14000000: /* SIMM 0 bank 1 */
	case 0x15000000:
	case 0x16000000:
	case 0x17000000:
#ifdef _RPCEMU_BIG_ENDIAN
		addr ^= 3;
#endif
		ramb01[addr & mem_rammask] = val;
		return 1;

	case 0x18000000: /* SIMM 1 bank 0 */
	case 0x19000000:
	case 0x1a000000:
	case 0x1b000000:
	case 0x1c000000: /* SIMM 1 bank 1 */
	case 0x1d000000:
	case 0x1e000000:
	case 0x1f000000:
		if (ramb1 != NULL) {
#ifdef _RPCEMU_BIG_ENDIAN
			addr ^= 3;
#endif
			ramb1[addr & 0x7ffffff] = val;
			return 1;
		}
		break;

	case 0x20000000: /* Kinetic SDRAM bank 0 */
	case 0x21000000:
	case 0x22000000:
	case 0x23000000:
	case 0x24000000:
	case 0x25000000:
	case 0x26000000:
	case 0x27000000:
	case 0x28000000: /* 128MB bank aliases on undecoded A27 */
	case 0x29000000: /* 128MB bank aliases on undecoded A27 */
	case 0x2a000000: /* 128MB bank aliases on undecoded A27 */
	case 0x2b000000: /* 128MB bank aliases on undecoded A27 */
	case 0x2c000000: /* 128MB bank aliases on undecoded A27 */
	case 0x2d000000: /* 128MB bank aliases on undecoded A27 */
	case 0x2e000000: /* 128MB bank aliases on undecoded A27 */
	case 0x2f000000: /* 128MB bank aliases on undecoded A27 */
		if (sdramb0 != NULL) {
#ifdef _RPCEMU_BIG_ENDIAN
			addr ^= 3;
#endif
			sdramb0[addr & SDRAM_BANK_MASK] = val;
			return 1;
		}
		break;

	case 0x30000000: /* Kinetic SDRAM bank 1 */
	case 0x31000000:
	case 0x32000000:
	case 0x33000000:
	case 0x34000000:
	case 0x35000000:
	case 0x36000000:
	case 0x37000000:
	case 0x38000000: /* 128MB bank aliases on undecoded A27 */
	case 0x39000000: /* 128MB bank aliases on undecoded A27 */
	case 0x3a000000: /* 128MB bank aliases on undecoded A27 */
	case 0x3b000000: /* 128MB bank aliases on undecoded A27 */
	case 0x3c000000: /* 128MB bank aliases on undecoded A27 */
	case 0x3d000000: /* 128MB bank aliases on undecoded A27 */
	case 0x3e000000: /* 128MB bank aliases on undecoded A27 */
	case 0x3f000000: /* 128MB bank aliases on undecoded A27 */
		if (sdramb1 != NULL) {
#ifdef _RPCEMU_BIG_ENDIAN
			addr ^= 3;
#endif
			sdramb1[addr & SDRAM_BANK_MASK] = val;
			return 1;
		}
		break;

	default:
		/* IO space or unmapped: refused, deliberately */
		break;
	}
	return 0;
}

/**
 * Translate a virtual address for debugging, without disturbing the CPU.
 *
 * translateaddress2() reports a miss by setting the data-abort bit in
 * arm.event, which is right when the guest took the fault and disastrous when
 * the debugger merely looked: the abort would be injected into whatever the
 * guest was about to do next, and the machine would fault at an address nobody
 * touched. So the event is saved and restored around the call, and a miss is
 * reported by the return value instead.
 *
 * @param vaddr Virtual address to translate
 * @param[out] phys Physical address, untouched on failure
 * @return 1 if mapped, 0 if not
 */
int
mem_debug_translate(uint32_t vaddr, uint32_t *phys)
{
	uint32_t saved_event;
	uint32_t p;
	int fault;

	if (!mmu) {
		*phys = vaddr;
		return 1;
	}

	saved_event = arm.event;
	p = translateaddress2(vaddr, 0, 0);
	fault = (arm.event & 0x40) != 0;
	arm.event = saved_event;	/* undo any injected abort */

	if (fault) {
		return 0;
	}
	*phys = p;
	return 1;
}

/**
 * Read 1, 2 or 4 bytes from a virtual address for debugging.
 *
 * Little-endian, assembled from mem_phys_read8_debug() so it inherits that
 * function's guarantees: no I/O side effects, no aborts, and no watchpoint
 * hits. A read that spans an unmapped page fails as a whole rather than
 * returning a half-read value.
 *
 * @param vaddr Virtual address
 * @param size  1, 2 or 4
 * @param[out] out Value read, untouched on failure
 * @return 1 on success, 0 if unmapped or the size is not one of 1, 2 or 4
 */
int
mem_debug_read(uint32_t vaddr, uint32_t size, uint32_t *out)
{
	uint32_t value = 0;
	uint32_t i;

	if (size != 1 && size != 2 && size != 4) {
		return 0;
	}

	for (i = 0; i < size; i++) {
		uint32_t phys;

		if (!mem_debug_translate(vaddr + i, &phys)) {
			return 0;
		}
		value |= (mem_phys_read8_debug(phys) & 0xff) << (i * 8);
	}

	*out = value;
	return 1;
}

/**
 * Write a 32-bit word to a physical address.
 *
 * @param addr Physical address
 * @param val  32-bit word to write
 */
void
mem_phys_write32(uint32_t addr, uint32_t val)
{
	addr &= phys_space_mask;

	switch (addr & (phys_space_mask & 0xff000000)) { /* Select in 16MB chunks */
	case 0x02000000: /* VRAM */
		if (mem_vrammask == 0)
			return;
		vram[(addr & mem_vrammask) >> 2] = val;
		dirtybuffer[(addr & mem_vrammask) >> 12] = 1;
		break;

	case 0x03000000: /* IO */
		/* OPEN Bus second bus master registers - see the note in the word
		   read path above, and openbus.h. */
		if (openbus_present() && openbus_addr_in_window(addr)) {
			openbus_reg_write(addr, OPENBUS_SIZE_32, val);
			return;
		}
		if ((addr & 0xc00000) == 0) {
			uint32_t bank = (addr >> 16) & 7;

			switch (bank) {
			case 0:
				/* 03000000-0300ffff is the expansion cards' MEMC space,
				   16KB a slot for slots 0-3; IOMD is at 03200000. */
				if ((addr & 0xff0000) == 0) {
					podules_write16((addr >> 14) & 3, PODULE_IO_TYPE_MEMC, addr & 0x3fff, val >> 16);
					return;
				}
				iomd_write(addr, val);
				return;
			case 1:
			case 2:
				if (addr >= 0x3010000 && addr < 0x3012000) {
					/* SuperIO */
					if ((addr & 0xffc) == 0x7c0) {
						writeidew(val);
						return;
					}
					superio_write(addr, val);
					return;
				}
				if ((addr & 0xfff0000) == 0x33a0000) {
					/* Econet? */
					return;
				}
				break;
			case 4:
				/* Podule space 0, 1, 2, 3 */
				podules_write16((addr >> 14) & 3, PODULE_IO_TYPE_IOC, addr & 0x3fff, val >> 16);
				break;
			case 7:
				/* Podule space 4, 5, 6, 7 */
				podules_write16(((addr >> 14) & 3) + 4, PODULE_IO_TYPE_IOC, addr & 0x3fff, val >> 16);
				break;
			}
		}
		if ((addr & 0xc00000) == 0x400000) {
			/* VIDC20 */
			writevidc20(val);
			return;
		}
		if ((machine.model == Model_Phoebe) && (addr & 0xcffffc) == 0x8007c0) {
			writeidew(val);
			return;
		}
		break;

	case 0x08000000: /* EASI space */
	case 0x09000000:
	case 0x0a000000:
	case 0x0b000000:
	case 0x0c000000:
	case 0x0d000000:
	case 0x0e000000:
	case 0x0f000000:
		/* Framestore writes go straight to the buffer, as the reads above do,
		   noting the page so that scanning out converts only what changed. */
		if (gfxcard_fb != NULL && (addr - gfxcard_fb_phys) < GFXCARD_FB_SIZE) {
			memcpy(&gfxcard_fb[addr - gfxcard_fb_phys], &val, sizeof(val));
			gfxcard_mark_dirty(addr - gfxcard_fb_phys);
			return;
		}
		podules_write32((addr >> 24) & 7, PODULE_IO_TYPE_EASI, addr & 0xffffff, val);
		return;

	case 0x10000000: /* SIMM 0 bank 0 */
	case 0x11000000:
	case 0x12000000:
	case 0x13000000:
		ram00[(addr & mem_rammask) >> 2] = val;
		/* In 0MB VRAM modes allow up to 4MB of writes to DRAM video data to update the dirty buffer */
		if ((mem_vrammask == 0) && ((addr & 0xffc00000) == (iomd.vidstart & 0xffc00000))) {
			dirtybuffer[(addr & mem_rammask) >> 12] = 1;
		}
		return;

	case 0x14000000: /* SIMM 0 bank 1 */
	case 0x15000000:
	case 0x16000000:
	case 0x17000000:
		ram01[(addr & mem_rammask) >> 2] = val;
		return;

	case 0x18000000: /* SIMM 1 bank 0 */
	case 0x19000000:
	case 0x1a000000:
	case 0x1b000000:
	case 0x1c000000: /* SIMM 1 bank 1 */
	case 0x1d000000:
	case 0x1e000000:
	case 0x1f000000:
		if (ram1 != NULL) {
			ram1[(addr & 0x7ffffff) >> 2] = val;
		}
		return;

	case 0x20000000: /* Kinetic SDRAM bank 0 */
	case 0x21000000:
	case 0x22000000:
	case 0x23000000:
	case 0x24000000:
	case 0x25000000:
	case 0x26000000:
	case 0x27000000:
	case 0x28000000: /* 128MB bank aliases on undecoded A27 */
	case 0x29000000: /* 128MB bank aliases on undecoded A27 */
	case 0x2a000000: /* 128MB bank aliases on undecoded A27 */
	case 0x2b000000: /* 128MB bank aliases on undecoded A27 */
	case 0x2c000000: /* 128MB bank aliases on undecoded A27 */
	case 0x2d000000: /* 128MB bank aliases on undecoded A27 */
	case 0x2e000000: /* 128MB bank aliases on undecoded A27 */
	case 0x2f000000: /* 128MB bank aliases on undecoded A27 */
		if (sdram0 != NULL) {
			sdram0[(addr & SDRAM_BANK_MASK) >> 2] = val;
		}
		return;

	case 0x30000000: /* Kinetic SDRAM bank 1 */
	case 0x31000000:
	case 0x32000000:
	case 0x33000000:
	case 0x34000000:
	case 0x35000000:
	case 0x36000000:
	case 0x37000000:
	case 0x38000000: /* 128MB bank aliases on undecoded A27 */
	case 0x39000000: /* 128MB bank aliases on undecoded A27 */
	case 0x3a000000: /* 128MB bank aliases on undecoded A27 */
	case 0x3b000000: /* 128MB bank aliases on undecoded A27 */
	case 0x3c000000: /* 128MB bank aliases on undecoded A27 */
	case 0x3d000000: /* 128MB bank aliases on undecoded A27 */
	case 0x3e000000: /* 128MB bank aliases on undecoded A27 */
	case 0x3f000000: /* 128MB bank aliases on undecoded A27 */
		if (sdram1 != NULL) {
			sdram1[(addr & SDRAM_BANK_MASK) >> 2] = val;
		}
		return;
	}
}

/**
 * Write a byte to a physical address.
 *
 * @param addr Physical address
 * @param val  Byte to write
 */
static void
mem_phys_write8(uint32_t addr, uint8_t val)
{
	addr &= phys_space_mask;

	switch (addr & (phys_space_mask & 0xff000000)) { /* Select in 16MB chunks */
	case 0x02000000: /* VRAM */
		if (mem_vrammask == 0)
			return;
#ifdef _RPCEMU_BIG_ENDIAN
		addr ^= 3;
#endif
		vramb[addr & mem_vrammask] = val;
		dirtybuffer[(addr & mem_vrammask) >> 12] = 1;
		return;

	case 0x03000000: /* IO */
		/* OPEN Bus second bus master registers - see the note in the word
		   read path above, and openbus.h. */
		if (openbus_present() && openbus_addr_in_window(addr)) {
			openbus_reg_write(addr, OPENBUS_SIZE_8, val);
			return;
		}
		if ((addr & 0xc00000) == 0) {
			uint32_t bank = (addr >> 16) & 7;

			switch (bank) {
			case 0:
				/* 03000000-0300ffff is the expansion cards' MEMC space,
				   16KB a slot for slots 0-3; IOMD is at 03200000. */
				if ((addr & 0xff0000) == 0) {
					podules_write8((addr >> 14) & 3, PODULE_IO_TYPE_MEMC, addr & 0x3fff, val);
					return;
				}
				iomd_write(addr, val);
				return;
			case 1:
			case 2:
				if (addr == 0x3310000)
					return;
				if ((addr & 0xfc0000) == 0x240000)
					return;
				if (addr >= 0x3012000 && addr <= 0x302a000) {
					fdc_dma_write(addr, val);
					return;
				}
				if (addr >= 0x3010000 && addr < 0x3012000) {
					/* SuperIO */
					superio_write_byte(addr, val);
					return;
				}
				if ((addr & 0xfff0000) == 0x33a0000) {
					/* Econet? */
					return;
				}
				break;
			case 4:
				/* Podule space 0, 1, 2, 3 */
				podules_write8((addr >> 14) & 3, PODULE_IO_TYPE_IOC, addr & 0x3fff, val);
				break;
			case 7:
				/* Podule space 4, 5, 6, 7 */
				podules_write8(((addr >> 14) & 3) + 4, PODULE_IO_TYPE_IOC, addr & 0x3fff, val);
				break;
			}
		}
		if ((machine.model == Model_Phoebe) && (addr & 0xcff000) == 0x800000) {
			writeide((addr >> 2) & 0x3ff, val);
			return;
		}
		break;

	case 0x08000000: /* EASI space */
	case 0x09000000:
	case 0x0a000000:
	case 0x0b000000:
	case 0x0c000000:
	case 0x0d000000:
	case 0x0e000000:
	case 0x0f000000:
		if (gfxcard_fb != NULL && (addr - gfxcard_fb_phys) < GFXCARD_FB_SIZE) {
			gfxcard_fb[addr - gfxcard_fb_phys] = val;
			gfxcard_mark_dirty(addr - gfxcard_fb_phys);
			return;
		}
		podules_write8((addr >> 24) & 7, PODULE_IO_TYPE_EASI, addr & 0xffffff, val);
		return;

	case 0x10000000: /* SIMM 0 bank 0 */
	case 0x11000000:
	case 0x12000000:
	case 0x13000000:
#ifdef _RPCEMU_BIG_ENDIAN
		addr ^= 3;
#endif
		ramb00[addr & mem_rammask] = val;
		/* In 0MB VRAM modes allow up to 4MB of writes to DRAM video data to update the dirty buffer */
		if ((mem_vrammask == 0) && ((addr & 0xffc00000) == (iomd.vidstart & 0xffc00000))) {
			dirtybuffer[(addr & mem_rammask) >> 12] = 1;
		}
		return;

	case 0x14000000: /* SIMM 0 bank 1 */
	case 0x15000000:
	case 0x16000000:
	case 0x17000000:
#ifdef _RPCEMU_BIG_ENDIAN
		addr ^= 3;
#endif
		ramb01[addr & mem_rammask] = val;
		return;

	case 0x18000000: /* SIMM 1 bank 0 */
	case 0x19000000:
	case 0x1a000000:
	case 0x1b000000:
	case 0x1c000000: /* SIMM 1 bank 1 */
	case 0x1d000000:
	case 0x1e000000:
	case 0x1f000000:
		if (ramb1 != NULL) {
#ifdef _RPCEMU_BIG_ENDIAN
			addr ^= 3;
#endif
			ramb1[addr & 0x7ffffff] = val;
		}
		return;

	case 0x20000000: /* Kinetic SDRAM bank 0 */
	case 0x21000000:
	case 0x22000000:
	case 0x23000000:
	case 0x24000000:
	case 0x25000000:
	case 0x26000000:
	case 0x27000000:
	case 0x28000000: /* 128MB bank aliases on undecoded A27 */
	case 0x29000000: /* 128MB bank aliases on undecoded A27 */
	case 0x2a000000: /* 128MB bank aliases on undecoded A27 */
	case 0x2b000000: /* 128MB bank aliases on undecoded A27 */
	case 0x2c000000: /* 128MB bank aliases on undecoded A27 */
	case 0x2d000000: /* 128MB bank aliases on undecoded A27 */
	case 0x2e000000: /* 128MB bank aliases on undecoded A27 */
	case 0x2f000000: /* 128MB bank aliases on undecoded A27 */
		if (sdramb0 != NULL) {
#ifdef _RPCEMU_BIG_ENDIAN
			addr ^= 3;
#endif
			sdramb0[addr & SDRAM_BANK_MASK] = val;
		}
		return;

	case 0x30000000: /* Kinetic SDRAM bank 1 */
	case 0x31000000:
	case 0x32000000:
	case 0x33000000:
	case 0x34000000:
	case 0x35000000:
	case 0x36000000:
	case 0x37000000:
	case 0x38000000: /* 128MB bank aliases on undecoded A27 */
	case 0x39000000: /* 128MB bank aliases on undecoded A27 */
	case 0x3a000000: /* 128MB bank aliases on undecoded A27 */
	case 0x3b000000: /* 128MB bank aliases on undecoded A27 */
	case 0x3c000000: /* 128MB bank aliases on undecoded A27 */
	case 0x3d000000: /* 128MB bank aliases on undecoded A27 */
	case 0x3e000000: /* 128MB bank aliases on undecoded A27 */
	case 0x3f000000: /* 128MB bank aliases on undecoded A27 */
		if (sdramb1 != NULL) {
#ifdef _RPCEMU_BIG_ENDIAN
			addr ^= 3;
#endif
			sdramb1[addr & SDRAM_BANK_MASK] = val;
		}
		return;
	}
}

uint32_t
readmemfl(uint32_t addr)
{
	const uint32_t virt_addr = addr;
	uint32_t phys_addr = addr;
	uint32_t value = 0;

	if (mmu) {
		memcache_check_mode();
		if ((addr >> 12) == readmemcache) {
			phys_addr = readmemcache2 + (addr & 0xfff);
		} else {
			readmemcache = addr >> 12;
			phys_addr = translateaddress(addr, 0, 0);
			if (arm.event & 0x40) {
				vraddrl[addr >> 12] = readmemcache = 0xffffffff;
				value = 0;
				goto out;
			}
			readmemcache2 = phys_addr & 0xfffff000;
		}
		switch (readmemcache2 & (phys_space_mask & 0xff000000)) {
		case 0x00000000: /* ROM */
			{
				const uintptr_t hp = vradd(addr, &rom[((readmemcache2 & 0x7ff000) - (uintptr_t) (addr & ~0xfffu)) >> 2], 2, readmemcache2);

			value = *(const uint32_t *) ((hp & ~3) + (addr & ~3u));
			}
			goto out;

		case 0x02000000: /* VRAM */
			if (mem_vrammask != 0) {
				{
					const uintptr_t hp = vradd(addr, &vram[((readmemcache2 & mem_vrammask) - (uintptr_t) (addr & ~0xfffu)) >> 2], 0, readmemcache2);

				value = *(const uint32_t *) (hp + (addr & ~3u));
				}
				goto out;
			}
			break;

		case 0x08000000: /* EASI space: the graphics card's framestore */
		case 0x09000000:
		case 0x0a000000:
		case 0x0b000000:
		case 0x0c000000:
		case 0x0d000000:
		case 0x0e000000:
		case 0x0f000000:
			/*
			 * Give the card's framestore a host pointer, as RAM and VRAM get.
			 *
			 * Every pixel the VDU drivers read passes through here, and there
			 * was no case for it: the access fell out of this switch to the
			 * general expansion-card path below, so the page never entered the
			 * fast map and every single read was another call into this
			 * function. VRAM has had an entry all along, which is why the same
			 * mode drawn on the card cost more than on VIDC.
			 *
			 * The framestore starts a megabyte into the slot and is a whole
			 * number of pages long, so a page beginning inside it lies inside it
			 * entirely - which is what makes a page-granular entry safe. Any
			 * other expansion card in EASI space falls through to the handlers
			 * exactly as before.
			 */
			if (gfxcard_fb != NULL &&
			    (readmemcache2 - gfxcard_fb_phys) < GFXCARD_FB_SIZE) {
				const uintptr_t hp = vradd(addr,
				    (const void *) ((uintptr_t) gfxcard_fb +
				        (readmemcache2 - gfxcard_fb_phys) -
				        (uintptr_t) (addr & ~0xfffu)),
				    0, readmemcache2);

			value = *(const uint32_t *) (hp + (addr & ~3u));
				goto out;
			}
			break;

		case 0x10000000: /* SIMM 0 bank 0 */
		case 0x11000000:
		case 0x12000000:
		case 0x13000000:
			{
				const uintptr_t hp = vradd(addr, &ram00[((readmemcache2 & mem_rammask) - (uintptr_t) (addr & ~0xfffu)) >> 2], 0, readmemcache2);

			value = *(const uint32_t *) (hp + (addr & ~3u));
			}
			goto out;

		case 0x14000000: /* SIMM 0 bank 1 */
		case 0x15000000:
		case 0x16000000:
		case 0x17000000:
			{
				const uintptr_t hp = vradd(addr, &ram01[((readmemcache2 & mem_rammask) - (uintptr_t) (addr & ~0xfffu)) >> 2], 0, readmemcache2);

			value = *(const uint32_t *) (hp + (addr & ~3u));
			}
			goto out;

		case 0x18000000: /* SIMM 1 bank 0 */
		case 0x19000000:
		case 0x1a000000:
		case 0x1b000000:
		case 0x1c000000: /* SIMM 1 bank 1 */
		case 0x1d000000:
		case 0x1e000000:
		case 0x1f000000:
			if (ram1 != NULL) {
				{
					const uintptr_t hp = vradd(addr, &ram1[((readmemcache2 & 0x7ffffff) - (uintptr_t) (addr & ~0xfffu)) >> 2], 0, readmemcache2);

				value = *(const uint32_t *) (hp + (addr & ~3u));
				}
				goto out;
			}
			break;

		case 0x20000000: /* Kinetic SDRAM bank 0 */
		case 0x21000000:
		case 0x22000000:
		case 0x23000000:
		case 0x24000000:
		case 0x25000000:
		case 0x26000000:
		case 0x27000000:
		case 0x28000000: /* 128MB bank aliases on undecoded A27 */
		case 0x29000000: /* 128MB bank aliases on undecoded A27 */
		case 0x2a000000: /* 128MB bank aliases on undecoded A27 */
		case 0x2b000000: /* 128MB bank aliases on undecoded A27 */
		case 0x2c000000: /* 128MB bank aliases on undecoded A27 */
		case 0x2d000000: /* 128MB bank aliases on undecoded A27 */
		case 0x2e000000: /* 128MB bank aliases on undecoded A27 */
		case 0x2f000000: /* 128MB bank aliases on undecoded A27 */
			if (sdram0 != NULL) {
				{
					const uintptr_t hp = vradd(addr, &sdram0[((readmemcache2 & SDRAM_BANK_MASK) - (uintptr_t) (addr & ~0xfffu)) >> 2], 0, readmemcache2);

				value = *(const uint32_t *) (hp + (addr & ~3u));
				}
				goto out;
			}
			break;

		case 0x30000000: /* Kinetic SDRAM bank 1 */
		case 0x31000000:
		case 0x32000000:
		case 0x33000000:
		case 0x34000000:
		case 0x35000000:
		case 0x36000000:
		case 0x37000000:
		case 0x38000000: /* 128MB bank aliases on undecoded A27 */
		case 0x39000000: /* 128MB bank aliases on undecoded A27 */
		case 0x3a000000: /* 128MB bank aliases on undecoded A27 */
		case 0x3b000000: /* 128MB bank aliases on undecoded A27 */
		case 0x3c000000: /* 128MB bank aliases on undecoded A27 */
		case 0x3d000000: /* 128MB bank aliases on undecoded A27 */
		case 0x3e000000: /* 128MB bank aliases on undecoded A27 */
		case 0x3f000000: /* 128MB bank aliases on undecoded A27 */
			if (sdram1 != NULL) {
				{
					const uintptr_t hp = vradd(addr, &sdram1[((readmemcache2 & SDRAM_BANK_MASK) - (uintptr_t) (addr & ~0xfffu)) >> 2], 0, readmemcache2);

				value = *(const uint32_t *) (hp + (addr & ~3u));
				}
				goto out;
			}
			break;
		}
	} else {
		switch (addr & (phys_space_mask & 0xff000000)) {
		case 0x00000000: /* ROM */
			//vradd(addr, &rom[((addr & 0x7ff000) - (uintptr_t) (addr & ~0xfffu)) >> 2], 2, addr);
			break;
		case 0x02000000: /* VRAM */
			if (mem_vrammask != 0) {
				vradd(addr, &vram[((addr & mem_vrammask & ~0xfffu) - (uintptr_t) (addr & ~0xfffu)) >> 2], 0, addr);
			}
			break;
		case 0x10000000: /* SIMM 0 bank 0 */
		case 0x11000000:
		case 0x12000000:
		case 0x13000000:
			vradd(addr, &ram00[((addr & mem_rammask & ~0xfffu) - (uintptr_t) (addr & ~0xfffu)) >> 2], 0, addr);
			break;
		case 0x14000000: /* SIMM 0 bank 1 */
		case 0x15000000:
		case 0x16000000:
		case 0x17000000:
			vradd(addr, &ram01[((addr & mem_rammask & ~0xfffu) - (uintptr_t) (addr & ~0xfffu)) >> 2], 0, addr);
			break;
		case 0x18000000: /* SIMM 1 bank 0 */
		case 0x19000000:
		case 0x1a000000:
		case 0x1b000000:
		case 0x1c000000: /* SIMM 1 bank 1 */
		case 0x1d000000:
		case 0x1e000000:
		case 0x1f000000:
			if (ram1 != NULL) {
				vradd(addr, &ram1[((addr & 0x7ffffff & ~0xfffu) - (uintptr_t) (addr & ~0xfffu)) >> 2], 0, addr);
			}
			break;

		case 0x20000000: /* Kinetic SDRAM bank 0 */
		case 0x21000000:
		case 0x22000000:
		case 0x23000000:
		case 0x24000000:
		case 0x25000000:
		case 0x26000000:
		case 0x27000000:
		case 0x28000000: /* 128MB bank aliases on undecoded A27 */
		case 0x29000000: /* 128MB bank aliases on undecoded A27 */
		case 0x2a000000: /* 128MB bank aliases on undecoded A27 */
		case 0x2b000000: /* 128MB bank aliases on undecoded A27 */
		case 0x2c000000: /* 128MB bank aliases on undecoded A27 */
		case 0x2d000000: /* 128MB bank aliases on undecoded A27 */
		case 0x2e000000: /* 128MB bank aliases on undecoded A27 */
		case 0x2f000000: /* 128MB bank aliases on undecoded A27 */
			if (sdram0 != NULL) {
				vradd(addr, &sdram0[((addr & SDRAM_BANK_MASK & ~0xfffu) - (uintptr_t) (addr & ~0xfffu)) >> 2], 0, addr);
			}
			break;

		case 0x30000000: /* Kinetic SDRAM bank 1 */
		case 0x31000000:
		case 0x32000000:
		case 0x33000000:
		case 0x34000000:
		case 0x35000000:
		case 0x36000000:
		case 0x37000000:
		case 0x38000000: /* 128MB bank aliases on undecoded A27 */
		case 0x39000000: /* 128MB bank aliases on undecoded A27 */
		case 0x3a000000: /* 128MB bank aliases on undecoded A27 */
		case 0x3b000000: /* 128MB bank aliases on undecoded A27 */
		case 0x3c000000: /* 128MB bank aliases on undecoded A27 */
		case 0x3d000000: /* 128MB bank aliases on undecoded A27 */
		case 0x3e000000: /* 128MB bank aliases on undecoded A27 */
		case 0x3f000000: /* 128MB bank aliases on undecoded A27 */
			if (sdram1 != NULL) {
				vradd(addr, &sdram1[((addr & SDRAM_BANK_MASK & ~0xfffu) - (uintptr_t) (addr & ~0xfffu)) >> 2], 0, addr);
			}
			break;
		}
	}

	value = mem_phys_read32(phys_addr);


out:
	debugger_memory_access(virt_addr, 4, 0, value);
	return value;
}


uint32_t
readmemfb(uint32_t addr)
{
	const uint32_t virt_addr = addr;
	uint32_t phys_addr = addr;
	uint32_t value = 0;

	if (mmu) {
		memcache_check_mode();
		if ((addr >> 12) == readmemcache) {
			phys_addr = readmemcache2 + (addr & 0xfff);
		} else {
			readmemcache = addr >> 12;
			phys_addr = translateaddress(addr, 0, 0);
			if (arm.event & 0x40) {
				readmemcache = 0xffffffff;
				value = 0;
				goto out;
			}
			readmemcache2 = phys_addr & 0xfffff000;
		}
		switch (readmemcache2 & (phys_space_mask & 0xff000000)) {
		case 0x00000000: /* ROM */
			{
				const uintptr_t hp = vradd(addr, &rom[((readmemcache2 & 0x7ff000) - (uintptr_t) (addr & ~0xfffu)) >> 2], 2, readmemcache2);

#ifdef _RPCEMU_BIG_ENDIAN
			addr ^= 3;
#endif
			value = *(const uint8_t *) ((hp & ~3) + addr);
			}
			goto out;

		case 0x02000000: /* VRAM */
			if (mem_vrammask != 0) {
				{
					const uintptr_t hp = vradd(addr, &vram[((readmemcache2 & mem_vrammask) - (uintptr_t) (addr & ~0xfffu)) >> 2], 0, readmemcache2);

#ifdef _RPCEMU_BIG_ENDIAN
				addr ^= 3;
#endif
				value = *(const uint8_t *) (hp + addr);
				}
				goto out;
			}
			break;

		case 0x08000000: /* EASI space: the graphics card's framestore */
		case 0x09000000:
		case 0x0a000000:
		case 0x0b000000:
		case 0x0c000000:
		case 0x0d000000:
		case 0x0e000000:
		case 0x0f000000:
			/* As the word read above: give the framestore a host pointer so a
			   page is only slow once, rather than every byte being a call. */
			if (gfxcard_fb != NULL &&
			    (readmemcache2 - gfxcard_fb_phys) < GFXCARD_FB_SIZE) {
				const uintptr_t hp = vradd(addr,
				    (const void *) ((uintptr_t) gfxcard_fb +
				        (readmemcache2 - gfxcard_fb_phys) -
				        (uintptr_t) (addr & ~0xfffu)),
				    0, readmemcache2);

#ifdef _RPCEMU_BIG_ENDIAN
				addr ^= 3;
#endif
				value = *(const uint8_t *) (hp + addr);
				goto out;
			}
			break;

		case 0x10000000: /* SIMM 0 bank 0 */
		case 0x11000000:
		case 0x12000000:
		case 0x13000000:
			{
				const uintptr_t hp = vradd(addr, &ram00[((readmemcache2 & mem_rammask) - (uintptr_t) (addr & ~0xfffu)) >> 2], 0, readmemcache2);

#ifdef _RPCEMU_BIG_ENDIAN
			addr ^= 3;
#endif
			value = *(const uint8_t *) (hp + addr);
			}
			goto out;

		case 0x14000000: /* SIMM 0 bank 1 */
		case 0x15000000:
		case 0x16000000:
		case 0x17000000:
			{
				const uintptr_t hp = vradd(addr, &ram01[((readmemcache2 & mem_rammask) - (uintptr_t) (addr & ~0xfffu)) >> 2], 0, readmemcache2);

#ifdef _RPCEMU_BIG_ENDIAN
			addr ^= 3;
#endif
			value = *(const uint8_t *) (hp + addr);
			}
			goto out;

		case 0x18000000: /* SIMM 1 bank 0 */
		case 0x19000000:
		case 0x1a000000:
		case 0x1b000000:
		case 0x1c000000: /* SIMM 1 bank 1 */
		case 0x1d000000:
		case 0x1e000000:
		case 0x1f000000:
			if (ram1 != NULL) {
				{
					const uintptr_t hp = vradd(addr, &ram1[((readmemcache2 & 0x7ffffff) - (uintptr_t) (addr & ~0xfffu)) >> 2], 0, readmemcache2);

#ifdef _RPCEMU_BIG_ENDIAN
				addr ^= 3;
#endif
				value = *(const uint8_t *) (hp + addr);
				}
				goto out;
			}
			break;

		case 0x20000000: /* Kinetic SDRAM bank 0 */
		case 0x21000000:
		case 0x22000000:
		case 0x23000000:
		case 0x24000000:
		case 0x25000000:
		case 0x26000000:
		case 0x27000000:
		case 0x28000000: /* 128MB bank aliases on undecoded A27 */
		case 0x29000000: /* 128MB bank aliases on undecoded A27 */
		case 0x2a000000: /* 128MB bank aliases on undecoded A27 */
		case 0x2b000000: /* 128MB bank aliases on undecoded A27 */
		case 0x2c000000: /* 128MB bank aliases on undecoded A27 */
		case 0x2d000000: /* 128MB bank aliases on undecoded A27 */
		case 0x2e000000: /* 128MB bank aliases on undecoded A27 */
		case 0x2f000000: /* 128MB bank aliases on undecoded A27 */
			if (sdram0 != NULL) {
				{
					const uintptr_t hp = vradd(addr, &sdram0[((readmemcache2 & SDRAM_BANK_MASK) - (uintptr_t) (addr & ~0xfffu)) >> 2], 0, readmemcache2);

#ifdef _RPCEMU_BIG_ENDIAN
				addr ^= 3;
#endif
				value = *(const uint8_t *) (hp + addr);
				}
				goto out;
			}
			break;

		case 0x30000000: /* Kinetic SDRAM bank 1 */
		case 0x31000000:
		case 0x32000000:
		case 0x33000000:
		case 0x34000000:
		case 0x35000000:
		case 0x36000000:
		case 0x37000000:
		case 0x38000000: /* 128MB bank aliases on undecoded A27 */
		case 0x39000000: /* 128MB bank aliases on undecoded A27 */
		case 0x3a000000: /* 128MB bank aliases on undecoded A27 */
		case 0x3b000000: /* 128MB bank aliases on undecoded A27 */
		case 0x3c000000: /* 128MB bank aliases on undecoded A27 */
		case 0x3d000000: /* 128MB bank aliases on undecoded A27 */
		case 0x3e000000: /* 128MB bank aliases on undecoded A27 */
		case 0x3f000000: /* 128MB bank aliases on undecoded A27 */
			if (sdram1 != NULL) {
				{
					const uintptr_t hp = vradd(addr, &sdram1[((readmemcache2 & SDRAM_BANK_MASK) - (uintptr_t) (addr & ~0xfffu)) >> 2], 0, readmemcache2);

#ifdef _RPCEMU_BIG_ENDIAN
				addr ^= 3;
#endif
				value = *(const uint8_t *) (hp + addr);
				}
				goto out;
			}
			break;
		}
	}

	value = mem_phys_read8(phys_addr);

out:
	debugger_memory_access(virt_addr, 1, 0, value);
	return value;
}

void
writememfl(uint32_t addr, uint32_t val)
{
	const uint32_t virt_addr = addr;
	uint32_t phys_addr = addr;

	if (mmu) {
		memcache_check_mode();
		if ((addr >> 12) == writememcache) {
			phys_addr = writememcache2 + (addr & 0xfff);
		} else {
			writememcache = addr >> 12;
			phys_addr = translateaddress(addr, 1, 0);
			if (arm.event & 0x40) {
				writememcache = 0xffffffff;
				return;
			}
			writememcache2 = phys_addr & 0xfffff000;
		}
		switch (writememcache2 & (phys_space_mask & 0xff000000)) {
		case 0x08000000: /* EASI space: the graphics card's framestore */
		case 0x09000000:
		case 0x0a000000:
		case 0x0b000000:
		case 0x0c000000:
		case 0x0d000000:
		case 0x0e000000:
		case 0x0f000000:
			/*
			 * Give the framestore a host pointer for writes too, so a page is
			 * slow once a frame rather than once a pixel. At 2560x1440 in full
			 * colour a repaint is fourteen megabytes, and every word of it was
			 * arriving here.
			 *
			 * The card's dirty record stays honest because this only installs
			 * the entry - the write itself, and the gfxcard_mark_dirty() that
			 * goes with it, happen below on this first write. drawscr() then
			 * invalidates these entries once a frame, exactly as it does for
			 * VRAM, so the next write to each page comes back through here and
			 * marks it again. Granularity is unchanged: the card's record has
			 * always been per 4KB page.
			 *
			 * Safe to do in the frame's own thread order: drawscr() runs on this
			 * same thread, so no guest write can slip between the dirty record
			 * being taken and these entries being invalidated.
			 */
			if (gfxcard_fb != NULL &&
			    (writememcache2 - gfxcard_fb_phys) < GFXCARD_FB_SIZE) {
				vwadd(addr,
				    (const void *) ((uintptr_t) gfxcard_fb +
				        (writememcache2 - gfxcard_fb_phys) -
				        (uintptr_t) (addr & ~0xfffu)),
				    0, writememcache2);
			}
			break;

		case 0x02000000: /* VRAM */
			if (mem_vrammask != 0) {
				vwadd(addr, &vram[((writememcache2 & mem_vrammask) - (uintptr_t) (addr & ~0xfffu)) >> 2], 0, writememcache2);
			}
			break;

		case 0x10000000: /* SIMM 0 bank 0 */
		case 0x11000000:
		case 0x12000000:
		case 0x13000000:
			vwadd(addr, &ram00[((writememcache2 & mem_rammask) - (uintptr_t) (addr & ~0xfffu)) >> 2], 0, writememcache2);
			break;

		case 0x14000000: /* SIMM 0 bank 1 */
		case 0x15000000:
		case 0x16000000:
		case 0x17000000:
			vwadd(addr, &ram01[((writememcache2 & mem_rammask) - (uintptr_t) (addr & ~0xfffu)) >> 2], 0, writememcache2);
			break;

		case 0x18000000: /* SIMM 1 bank 0 */
		case 0x19000000:
		case 0x1a000000:
		case 0x1b000000:
		case 0x1c000000: /* SIMM 1 bank 1 */
		case 0x1d000000:
		case 0x1e000000:
		case 0x1f000000:
			if (ram1 != NULL) {
				vwadd(addr, &ram1[((writememcache2 & 0x7ffffff) - (uintptr_t) (addr & ~0xfffu)) >> 2], 0, writememcache2);
			}
			break;

		case 0x20000000: /* Kinetic SDRAM bank 0 */
		case 0x21000000:
		case 0x22000000:
		case 0x23000000:
		case 0x24000000:
		case 0x25000000:
		case 0x26000000:
		case 0x27000000:
		case 0x28000000: /* 128MB bank aliases on undecoded A27 */
		case 0x29000000: /* 128MB bank aliases on undecoded A27 */
		case 0x2a000000: /* 128MB bank aliases on undecoded A27 */
		case 0x2b000000: /* 128MB bank aliases on undecoded A27 */
		case 0x2c000000: /* 128MB bank aliases on undecoded A27 */
		case 0x2d000000: /* 128MB bank aliases on undecoded A27 */
		case 0x2e000000: /* 128MB bank aliases on undecoded A27 */
		case 0x2f000000: /* 128MB bank aliases on undecoded A27 */
			if (sdram0 != NULL) {
				vwadd(addr, &sdram0[((writememcache2 & SDRAM_BANK_MASK) - (uintptr_t) (addr & ~0xfffu)) >> 2], 0, writememcache2);
			}
			break;

		case 0x30000000: /* Kinetic SDRAM bank 1 */
		case 0x31000000:
		case 0x32000000:
		case 0x33000000:
		case 0x34000000:
		case 0x35000000:
		case 0x36000000:
		case 0x37000000:
		case 0x38000000: /* 128MB bank aliases on undecoded A27 */
		case 0x39000000: /* 128MB bank aliases on undecoded A27 */
		case 0x3a000000: /* 128MB bank aliases on undecoded A27 */
		case 0x3b000000: /* 128MB bank aliases on undecoded A27 */
		case 0x3c000000: /* 128MB bank aliases on undecoded A27 */
		case 0x3d000000: /* 128MB bank aliases on undecoded A27 */
		case 0x3e000000: /* 128MB bank aliases on undecoded A27 */
		case 0x3f000000: /* 128MB bank aliases on undecoded A27 */
			if (sdram1 != NULL) {
				vwadd(addr, &sdram1[((writememcache2 & SDRAM_BANK_MASK) - (uintptr_t) (addr & ~0xfffu)) >> 2], 0, writememcache2);
			}
			break;
		}
	}
	mem_phys_write32(phys_addr, val);
	debugger_memory_access(virt_addr, 4, 1, val);
}

void
writememfb(uint32_t addr, uint8_t val)
{
	const uint32_t virt_addr = addr;
	uint32_t phys_addr = addr;

	if (mmu) {
		memcache_check_mode();
		if ((addr >> 12) == writemembcache) {
			phys_addr = writemembcache2 + (addr & 0xfff);
		} else {
			writemembcache = addr >> 12;
			phys_addr = translateaddress(addr, 1, 0);
			if (arm.event & 0x40) {
				writemembcache = 0xffffffff;
				return;
			}
			writemembcache2 = phys_addr & 0xfffff000;
		}
		switch (writemembcache2 & (phys_space_mask & 0xff000000)) {
		case 0x08000000: /* EASI space: the graphics card's framestore */
		case 0x09000000:
		case 0x0a000000:
		case 0x0b000000:
		case 0x0c000000:
		case 0x0d000000:
		case 0x0e000000:
		case 0x0f000000:
			/*
			 * Give the framestore a host pointer for writes too, so a page is
			 * slow once a frame rather than once a pixel. At 2560x1440 in full
			 * colour a repaint is fourteen megabytes, and every word of it was
			 * arriving here.
			 *
			 * The card's dirty record stays honest because this only installs
			 * the entry - the write itself, and the gfxcard_mark_dirty() that
			 * goes with it, happen below on this first write. drawscr() then
			 * invalidates these entries once a frame, exactly as it does for
			 * VRAM, so the next write to each page comes back through here and
			 * marks it again. Granularity is unchanged: the card's record has
			 * always been per 4KB page.
			 *
			 * Safe to do in the frame's own thread order: drawscr() runs on this
			 * same thread, so no guest write can slip between the dirty record
			 * being taken and these entries being invalidated.
			 */
			if (gfxcard_fb != NULL &&
			    (writememcache2 - gfxcard_fb_phys) < GFXCARD_FB_SIZE) {
				vwadd(addr,
				    (const void *) ((uintptr_t) gfxcard_fb +
				        (writememcache2 - gfxcard_fb_phys) -
				        (uintptr_t) (addr & ~0xfffu)),
				    0, writememcache2);
			}
			break;

		case 0x02000000: /* VRAM */
			if (mem_vrammask != 0) {
				vwadd(addr, &vram[((writemembcache2 & mem_vrammask) - (uintptr_t) (addr & ~0xfffu)) >> 2], 0, writemembcache2);
			}
			break;

		case 0x10000000: /* SIMM 0 bank 0 */
		case 0x11000000:
		case 0x12000000:
		case 0x13000000:
			vwadd(addr, &ram00[((writemembcache2 & mem_rammask) - (uintptr_t) (addr & ~0xfffu)) >> 2], 0, writemembcache2);
			break;

		case 0x14000000: /* SIMM 0 bank 1 */
		case 0x15000000:
		case 0x16000000:
		case 0x17000000:
			vwadd(addr, &ram01[((writemembcache2 & mem_rammask) - (uintptr_t) (addr & ~0xfffu)) >> 2], 0, writemembcache2);
			break;

		case 0x18000000: /* SIMM 1 bank 0 */
		case 0x19000000:
		case 0x1a000000:
		case 0x1b000000:
		case 0x1c000000: /* SIMM 1 bank 1 */
		case 0x1d000000:
		case 0x1e000000:
		case 0x1f000000:
			if (ram1 != NULL) {
				vwadd(addr, &ram1[((writemembcache2 & 0x7ffffff) - (uintptr_t) (addr & ~0xfffu)) >> 2], 0, writemembcache2);
			}
			break;

		case 0x20000000: /* Kinetic SDRAM bank 0 */
		case 0x21000000:
		case 0x22000000:
		case 0x23000000:
		case 0x24000000:
		case 0x25000000:
		case 0x26000000:
		case 0x27000000:
		case 0x28000000: /* 128MB bank aliases on undecoded A27 */
		case 0x29000000: /* 128MB bank aliases on undecoded A27 */
		case 0x2a000000: /* 128MB bank aliases on undecoded A27 */
		case 0x2b000000: /* 128MB bank aliases on undecoded A27 */
		case 0x2c000000: /* 128MB bank aliases on undecoded A27 */
		case 0x2d000000: /* 128MB bank aliases on undecoded A27 */
		case 0x2e000000: /* 128MB bank aliases on undecoded A27 */
		case 0x2f000000: /* 128MB bank aliases on undecoded A27 */
			if (sdram0 != NULL) {
				vwadd(addr, &sdram0[((writemembcache2 & SDRAM_BANK_MASK) - (uintptr_t) (addr & ~0xfffu)) >> 2], 0, writemembcache2);
			}
			break;

		case 0x30000000: /* Kinetic SDRAM bank 1 */
		case 0x31000000:
		case 0x32000000:
		case 0x33000000:
		case 0x34000000:
		case 0x35000000:
		case 0x36000000:
		case 0x37000000:
		case 0x38000000: /* 128MB bank aliases on undecoded A27 */
		case 0x39000000: /* 128MB bank aliases on undecoded A27 */
		case 0x3a000000: /* 128MB bank aliases on undecoded A27 */
		case 0x3b000000: /* 128MB bank aliases on undecoded A27 */
		case 0x3c000000: /* 128MB bank aliases on undecoded A27 */
		case 0x3d000000: /* 128MB bank aliases on undecoded A27 */
		case 0x3e000000: /* 128MB bank aliases on undecoded A27 */
		case 0x3f000000: /* 128MB bank aliases on undecoded A27 */
			if (sdram1 != NULL) {
				vwadd(addr, &sdram1[((writemembcache2 & SDRAM_BANK_MASK) - (uintptr_t) (addr & ~0xfffu)) >> 2], 0, writemembcache2);
			}
			break;
		}
	}
	mem_phys_write8(phys_addr, val);
	debugger_memory_access(virt_addr, 1, 1, val);
}

/**
 * Write the RAM and VRAM contents to a suspend snapshot.
 *
 * The ROM is not stored; the resume path reloads it from disk and the
 * snapshot header carries a checksum to ensure it is the same image.
 *
 * Up to five RAM regions can be present: SIMM 0 banks 0 and 1 (always),
 * the second 128MB SIMM (256MB configs), and the two 128MB Kinetic on-card
 * SDRAM banks (Kinetic configs above 256MB). Each region is stored with a
 * size word so it can be validated on resume, then RLE-compressed (guest
 * RAM is mostly zero). The 16MB VRAM buffer is stored at its active size
 * (mem_vrammask + 1).
 */
void
mem_savestate(FILE *f)
{
	uint32_t bank_size = mem_rammask + 1;
	uint32_t ram1_size = (ram1 != NULL) ? (128 * 1024 * 1024) : 0;
	uint32_t sdram_size = (sdram0 != NULL) ? SDRAM_BANK_SIZE : 0;
	uint32_t vram_size = (mem_vrammask != 0) ? (mem_vrammask + 1) : 0;

	savestate_write_u32(f, bank_size);
	savestate_write_rle(f, ram00, bank_size);
	savestate_write_rle(f, ram01, bank_size);

	savestate_write_u32(f, ram1_size);
	if (ram1_size != 0) {
		savestate_write_rle(f, ram1, ram1_size);
	}

	savestate_write_u32(f, sdram_size);
	if (sdram_size != 0) {
		savestate_write_rle(f, sdram0, sdram_size);
		savestate_write_rle(f, sdram1, sdram_size);
	}

	savestate_write_u32(f, vram_size);
	if (vram_size != 0) {
		savestate_write_rle(f, vram, vram_size);
	}
}

/**
 * Restore the RAM and VRAM contents from a suspend snapshot.
 *
 * The arrays have already been allocated at their configured sizes by
 * mem_reset(); the snapshot header guarantees the machine model and RAM/VRAM
 * configuration match, so the bank presence and sizes must agree.
 */
void
mem_loadstate(FILE *f)
{
	uint32_t bank_size = savestate_read_u32(f);
	uint32_t ram1_size, sdram_size, vram_size;

	if (bank_size != mem_rammask + 1) {
		rpclog("mem_loadstate: RAM bank size mismatch\n");
		savestate_error = 1;
		return;
	}
	savestate_read_rle(f, ram00, bank_size);
	savestate_read_rle(f, ram01, bank_size);

	ram1_size = savestate_read_u32(f);
	if (ram1_size != ((ram1 != NULL) ? (128 * 1024 * 1024) : 0)) {
		rpclog("mem_loadstate: SIMM 1 size mismatch\n");
		savestate_error = 1;
		return;
	}
	if (ram1_size != 0) {
		savestate_read_rle(f, ram1, ram1_size);
	}

	sdram_size = savestate_read_u32(f);
	if (sdram_size != ((sdram0 != NULL) ? SDRAM_BANK_SIZE : 0)) {
		rpclog("mem_loadstate: Kinetic SDRAM size mismatch\n");
		savestate_error = 1;
		return;
	}
	if (sdram_size != 0) {
		savestate_read_rle(f, sdram0, sdram_size);
		savestate_read_rle(f, sdram1, sdram_size);
	}

	vram_size = savestate_read_u32(f);
	if (vram_size != ((mem_vrammask != 0) ? (mem_vrammask + 1) : 0)) {
		rpclog("mem_loadstate: VRAM size mismatch\n");
		savestate_error = 1;
		return;
	}
	if (vram_size != 0) {
		savestate_read_rle(f, vram, vram_size);
	}

	clearmemcache();
}
