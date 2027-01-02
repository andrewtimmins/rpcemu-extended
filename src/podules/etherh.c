/*
  RPCEmu - An Acorn system emulator

  i-Cubed EtherH 600 network card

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

/*
 * An EtherH 600: a National DP8390 with 32KB of packet RAM, on an expansion
 * card with an Acorn-conformant identity.
 *
 * Address map, as offsets into the card's spaces:
 *
 *   IOC and EASI   0000+  identity and chunk directory, one byte per word.
 *                         Byte 0 bit 0 is the interrupt status.
 *   MEMC           0800   DP8390 registers 0-15, one per word
 *                  0840   remote DMA data port, 8 or 16 bits wide (DCR.WTS)
 *                  0a00   control: bit 0 interrupt enable, bit 1 media
 *                         select (reads back set: the link is always up)
 *
 * Packet RAM is pages 0x00-0x7f. The MAC address is in the description chunk,
 * "i-Cubed EtherLan 600 (xx:xx:xx:xx:xx:xx)", which is where the card's
 * drivers read it.
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "podule_api.h"
#include "../network.h"

#define ETHERH_MANUFACTURER	0x0046	/* i-Cubed */
#define ETHERH_PRODUCT		0x00ec	/* EtherH 600 */

/* Read one byte per word, so the 16KB of the card's IOC space holds 4KB */
#define ROM_SIZE		4096

/* The start-up module the card carries, as the real card carries its driver */
#define ROM_MODULE		"podules/etherh/rpcemuetherh,ffa"
#define RAM_SIZE		0x8000

#define MEMC_REGS		0x0800
#define MEMC_DATA		0x0840
#define MEMC_CTRL		0x0a00

#define CTRL_IRQ_ENABLE		0x01
#define CTRL_MEDIA		0x02

/* Command register */
#define CR_STP		0x01
#define CR_STA		0x02
#define CR_TXP		0x04
#define CR_RD_MASK	0x38
#define CR_RD_READ	0x08
#define CR_RD_WRITE	0x10
#define CR_RD_SEND	0x18
#define CR_PS_SHIFT	6

/* AT/LANTIC Mode Configuration Register B */
#define MCRB_PHYS			0x03
#define MCRB_PHYS_TPI			0x00
#define MCRB_PHYS_TPI_LOW_SQUELCH	0x03
#define MCRB_GDLINK			0x04
#define MCRB_BE				0x20

/* Interrupt status */
#define ISR_PRX		0x01
#define ISR_PTX		0x02
#define ISR_OVW		0x10
#define ISR_RDC		0x40
#define ISR_RST		0x80

/* Receive configuration */
#define RCR_AB		0x04
#define RCR_AM		0x08
#define RCR_PRO		0x10

/* Transmit configuration: loopback mode */
#define TCR_LB_MASK	0x06

#define DCR_WTS		0x01

/* Receive status */
#define RSR_PRX		0x01
#define RSR_PHY		0x20

#define TSR_PTX		0x01

#define MIN_FRAME	60

static const podule_callbacks_t *podule_callbacks;
static char podule_path[512];

typedef struct etherh_t {
	podule_t *podule;

	uint8_t rom[ROM_SIZE];
	uint8_t ram[RAM_SIZE];
	uint8_t mac[6];
	uint8_t ctrl;

	/* DP8390 registers */
	uint8_t cr;
	uint8_t pstart, pstop, bnry, curr;
	uint8_t tpsr;
	uint16_t tbcr;
	uint8_t isr, imr;
	uint16_t rsar, rbcr;
	uint8_t rcr, tcr, dcr;
	uint8_t tsr, rsr;
	uint8_t par[6];
	uint8_t mar[8];

	/* DP83905 AT/LANTIC configuration registers, hidden behind page 0's
	   0x0a and 0x0b: a read there returns them, and a write straight after
	   that read sets them. cfg_armed holds the register so armed, or 0. */
	uint8_t mcra, mcrb;
	unsigned cfg_armed;

	int irq;
} etherh_t;

/* The one card: the network layer has room for one emulated NIC */
static etherh_t *the_card;

static void
etherh_update_irq(etherh_t *e)
{
	const int irq = (e->isr & e->imr & 0x7f) != 0 && (e->ctrl & CTRL_IRQ_ENABLE);

	if (irq != e->irq) {
		e->irq = irq;
		podule_callbacks->set_irq(e->podule, irq);
	}
}

static void
etherh_chip_reset(etherh_t *e)
{
	e->cr = CR_STP | 0x20;	/* stopped, remote DMA complete */
	e->isr = ISR_RST;
	e->imr = 0;
	e->rbcr = 0;
	e->dcr = 0;
	e->tcr = 0;
	e->rcr = 0;
	etherh_update_irq(e);
}

/* Remote DMA wraps in the receive ring, as the chip's does */
static uint16_t
etherh_dma_next(const etherh_t *e, uint16_t addr)
{
	addr++;
	if (e->pstop != 0 && addr == ((uint16_t) e->pstop << 8)) {
		addr = (uint16_t) e->pstart << 8;
	}
	return addr;
}

static void
etherh_dma_step(etherh_t *e)
{
	e->rsar = etherh_dma_next(e, e->rsar);
	if (e->rbcr != 0) {
		e->rbcr--;
	}
	if (e->rbcr == 0) {
		e->isr |= ISR_RDC;
		etherh_update_irq(e);
	}
}

static uint8_t
etherh_dma_read(etherh_t *e)
{
	const uint8_t val = e->ram[e->rsar & (RAM_SIZE - 1)];

	e->cfg_armed = 0;
	if (e->rbcr != 0) {
		etherh_dma_step(e);
	}
	return val;
}

static void
etherh_dma_write(etherh_t *e, uint8_t val)
{
	e->cfg_armed = 0;
	if (e->rbcr != 0) {
		e->ram[e->rsar & (RAM_SIZE - 1)] = val;
		etherh_dma_step(e);
	}
}

static void
etherh_transmit(etherh_t *e)
{
	const uint32_t start = (uint32_t) e->tpsr << 8;
	uint32_t len = e->tbcr;

	if (start + len > RAM_SIZE) {
		len = RAM_SIZE - start;
	}
	/* In loopback the frame never reaches the wire */
	if ((e->tcr & TCR_LB_MASK) == 0) {
		network_device_tx(&e->ram[start], len);
	}
	e->tsr = TSR_PTX;
	e->cr &= (uint8_t) ~CR_TXP;
	e->isr |= ISR_PTX;
	etherh_update_irq(e);
}

static void
etherh_write_cr(etherh_t *e, uint8_t val)
{
	if (val & CR_STP) {
		e->isr |= ISR_RST;
		e->cr = (uint8_t) ((val & ~CR_STA & ~CR_TXP) | CR_STP);
		etherh_update_irq(e);
		return;
	}
	e->cr = (uint8_t) ((e->cr & CR_TXP) | (val & ~CR_TXP));
	if (val & CR_STA) {
		e->cr &= (uint8_t) ~CR_STP;
		e->isr &= (uint8_t) ~ISR_RST;
	}

	switch (val & CR_RD_MASK) {
	case CR_RD_READ:
	case CR_RD_WRITE:
		/* A transfer of nothing completes as soon as it starts */
		if (e->rbcr == 0) {
			e->isr |= ISR_RDC;
		}
		break;
	case CR_RD_SEND:
		/* Send Packet: the next frame in the ring, by remote read */
		e->rsar = (uint16_t) e->bnry << 8;
		e->rbcr = (uint16_t) (e->ram[(e->rsar + 2) & (RAM_SIZE - 1)] |
		                      (e->ram[(e->rsar + 3) & (RAM_SIZE - 1)] << 8));
		break;
	}

	if ((val & CR_TXP) && (e->cr & CR_STA)) {
		etherh_transmit(e);
	}
	etherh_update_irq(e);
}

/* MCRB as read: GDLINK reads 1 in a twisted-pair mode, where the emulated
   link is always good, and 0 in the AUI modes; no bus error is recorded */
static uint8_t
etherh_mcrb_read(const etherh_t *e)
{
	const unsigned phys = e->mcrb & MCRB_PHYS;
	const int tpi = phys == MCRB_PHYS_TPI || phys == MCRB_PHYS_TPI_LOW_SQUELCH;

	return (uint8_t) ((e->mcrb & ~(MCRB_GDLINK | MCRB_BE)) | (tpi ? MCRB_GDLINK : 0));
}

static uint8_t
etherh_reg_read(etherh_t *e, unsigned reg)
{
	const unsigned page = e->cr >> CR_PS_SHIFT;

	e->cfg_armed = 0;
	if (page == 0 && (reg == 0x0a || reg == 0x0b)) {
		e->cfg_armed = reg;
		return reg == 0x0a ? e->mcra : etherh_mcrb_read(e);
	}
	if (reg == 0) {
		return e->cr;
	}
	switch (page) {
	case 0:
		switch (reg) {
		case 0x03: return e->bnry;
		case 0x04: return e->tsr;
		case 0x07: return e->isr;
		case 0x08: return (uint8_t) e->rsar;
		case 0x09: return (uint8_t) (e->rsar >> 8);
		case 0x0c: return e->rsr;
		default:   return 0;	/* tally counters read zero, and clear */
		}
	case 1:
		if (reg <= 6) {
			return e->par[reg - 1];
		}
		if (reg == 7) {
			return e->curr;
		}
		return e->mar[reg - 8];
	case 2:
		switch (reg) {
		case 0x01: return e->pstart;
		case 0x02: return e->pstop;
		case 0x04: return e->tpsr;
		case 0x0c: return e->rcr;
		case 0x0d: return e->tcr;
		case 0x0e: return e->dcr;
		case 0x0f: return e->imr;
		default:   return 0;
		}
	default:
		return 0;
	}
}

static void
etherh_reg_write(etherh_t *e, unsigned reg, uint8_t val)
{
	const unsigned page = e->cr >> CR_PS_SHIFT;
	const unsigned armed = e->cfg_armed;

	e->cfg_armed = 0;
	if (armed != 0 && page == 0 && reg == armed) {
		if (reg == 0x0a) {
			e->mcra = val;
		} else {
			/* GDLINK and BE read back status, not what was written */
			e->mcrb = (uint8_t) (val & ~(MCRB_GDLINK | MCRB_BE));
		}
		return;
	}
	if (reg == 0) {
		etherh_write_cr(e, val);
		return;
	}
	if (page == 1) {
		if (reg <= 6) {
			e->par[reg - 1] = val;
		} else if (reg == 7) {
			e->curr = val;
		} else {
			e->mar[reg - 8] = val;
		}
		return;
	}
	if (page != 0) {
		return;
	}
	switch (reg) {
	case 0x01: e->pstart = val; break;
	case 0x02: e->pstop = val; break;
	case 0x03: e->bnry = val; break;
	case 0x04: e->tpsr = val; break;
	case 0x05: e->tbcr = (uint16_t) ((e->tbcr & 0xff00) | val); break;
	case 0x06: e->tbcr = (uint16_t) ((e->tbcr & 0x00ff) | (val << 8)); break;
	case 0x07:
		/* Written ones clear; the reset bit follows the chip's state */
		e->isr &= (uint8_t) ~(val & 0x7f);
		etherh_update_irq(e);
		break;
	case 0x08: e->rsar = (uint16_t) ((e->rsar & 0xff00) | val); break;
	case 0x09: e->rsar = (uint16_t) ((e->rsar & 0x00ff) | (val << 8)); break;
	case 0x0a: e->rbcr = (uint16_t) ((e->rbcr & 0xff00) | val); break;
	case 0x0b: e->rbcr = (uint16_t) ((e->rbcr & 0x00ff) | (val << 8)); break;
	case 0x0c: e->rcr = val; break;
	case 0x0d: e->tcr = val; break;
	case 0x0e: e->dcr = val; break;
	case 0x0f:
		e->imr = val;
		etherh_update_irq(e);
		break;
	}
}

/* The DP8390's multicast filter: the top six bits of the address's CRC-32 */
static int
etherh_multicast_match(const etherh_t *e, const uint8_t *addr)
{
	uint32_t crc = 0xffffffff;
	int i, bit;

	for (i = 0; i < 6; i++) {
		uint8_t b = addr[i];

		for (bit = 0; bit < 8; bit++) {
			const uint32_t carry = ((crc >> 31) ^ b) & 1;

			crc <<= 1;
			b >>= 1;
			if (carry) {
				crc ^= 0x04c11db7;
			}
		}
	}
	crc >>= 26;
	return (e->mar[crc >> 3] >> (crc & 7)) & 1;
}

/**
 * A frame from the wire: filter it as the chip would and put it in the ring.
 */
static void
etherh_receive(void *opaque, const uint8_t *frame, size_t len)
{
	etherh_t *e = opaque;
	const int group = frame[0] & 1;
	const int broadcast = memcmp(frame, "\xff\xff\xff\xff\xff\xff", 6) == 0;
	uint8_t padded[MIN_FRAME];
	unsigned count, pages, avail, next, i;
	uint32_t addr;

	if ((e->cr & (CR_STA | CR_STP)) != CR_STA || (e->tcr & TCR_LB_MASK) != 0) {
		return;
	}
	if (e->pstart >= e->pstop || e->curr < e->pstart || e->curr >= e->pstop) {
		return;
	}

	if (!(e->rcr & RCR_PRO)) {
		if (broadcast) {
			if (!(e->rcr & RCR_AB)) {
				return;
			}
		} else if (group) {
			if (!(e->rcr & RCR_AM) || !etherh_multicast_match(e, frame)) {
				return;
			}
		} else if (memcmp(frame, e->par, 6) != 0) {
			return;
		}
	}

	if (len < MIN_FRAME) {
		memcpy(padded, frame, len);
		memset(padded + len, 0, MIN_FRAME - len);
		frame = padded;
		len = MIN_FRAME;
	}

	/* The four-byte header the chip writes before each frame */
	count = (unsigned) len + 4;
	pages = (count + 255) / 256;
	if (e->curr < e->bnry) {
		avail = e->bnry - e->curr;
	} else {
		avail = (unsigned) (e->pstop - e->pstart) - (e->curr - e->bnry);
	}
	if (pages >= avail) {
		/* No room: the chip drops it and says so */
		e->isr |= ISR_OVW;
		etherh_update_irq(e);
		return;
	}

	next = e->curr + pages;
	if (next >= e->pstop) {
		next -= (unsigned) (e->pstop - e->pstart);
	}

	e->rsr = RSR_PRX | (group ? RSR_PHY : 0);

	addr = (uint32_t) e->curr << 8;
	e->ram[addr] = e->rsr;
	e->ram[addr + 1] = (uint8_t) next;
	e->ram[addr + 2] = (uint8_t) count;
	e->ram[addr + 3] = (uint8_t) (count >> 8);
	addr += 4;
	for (i = 0; i < len; i++) {
		if (addr == ((uint32_t) e->pstop << 8)) {
			addr = (uint32_t) e->pstart << 8;
		}
		e->ram[addr++ & (RAM_SIZE - 1)] = frame[i];
	}

	e->curr = (uint8_t) next;
	e->isr |= ISR_PRX;
	etherh_update_irq(e);
}

static uint8_t
etherh_rom_read(const etherh_t *e, uint32_t addr)
{
	addr >>= 2;
	if (addr == 0) {
		return e->rom[0] | (e->irq ? 1 : 0);
	}
	return addr < ROM_SIZE ? e->rom[addr] : 0;
}

static uint8_t
etherh_read_b(podule_t *podule, podule_io_type type, uint32_t addr)
{
	etherh_t *e = podule->p;

	if (type == PODULE_IO_TYPE_IOC || type == PODULE_IO_TYPE_EASI) {
		return etherh_rom_read(e, addr);
	}
	addr &= 0x3ffc;
	if (addr >= MEMC_REGS && addr < MEMC_DATA) {
		return etherh_reg_read(e, (addr - MEMC_REGS) >> 2);
	}
	if (addr == MEMC_DATA) {
		return etherh_dma_read(e);
	}
	if (addr == MEMC_CTRL) {
		return e->ctrl | CTRL_MEDIA;
	}
	return 0xff;
}

static uint16_t
etherh_read_w(podule_t *podule, podule_io_type type, uint32_t addr)
{
	etherh_t *e = podule->p;

	if (type == PODULE_IO_TYPE_MEMC && (addr & 0x3ffc) == MEMC_DATA && (e->dcr & DCR_WTS)) {
		const uint8_t lo = etherh_dma_read(e);

		return (uint16_t) (lo | (etherh_dma_read(e) << 8));
	}
	return etherh_read_b(podule, type, addr);
}

static void
etherh_write_b(podule_t *podule, podule_io_type type, uint32_t addr, uint8_t val)
{
	etherh_t *e = podule->p;

	if (type != PODULE_IO_TYPE_MEMC) {
		return;
	}
	addr &= 0x3ffc;
	if (addr >= MEMC_REGS && addr < MEMC_DATA) {
		etherh_reg_write(e, (addr - MEMC_REGS) >> 2, val);
	} else if (addr == MEMC_DATA) {
		etherh_dma_write(e, val);
	} else if (addr == MEMC_CTRL) {
		e->ctrl = val;
		etherh_update_irq(e);
	}
}

static void
etherh_write_w(podule_t *podule, podule_io_type type, uint32_t addr, uint16_t val)
{
	etherh_t *e = podule->p;

	if (type == PODULE_IO_TYPE_MEMC && (addr & 0x3ffc) == MEMC_DATA && (e->dcr & DCR_WTS)) {
		etherh_dma_write(e, (uint8_t) val);
		etherh_dma_write(e, (uint8_t) (val >> 8));
		return;
	}
	etherh_write_b(podule, type, addr, (uint8_t) val);
}

/* A chunk directory entry: type, 24-bit size, 32-bit offset into the ROM */
static void
etherh_rom_chunk(etherh_t *e, uint32_t entry, uint8_t type, uint32_t size, uint32_t offset)
{
	e->rom[entry] = type;
	e->rom[entry + 1] = (uint8_t) size;
	e->rom[entry + 2] = (uint8_t) (size >> 8);
	e->rom[entry + 3] = (uint8_t) (size >> 16);
	e->rom[entry + 4] = (uint8_t) offset;
	e->rom[entry + 5] = (uint8_t) (offset >> 8);
	e->rom[entry + 6] = (uint8_t) (offset >> 16);
	e->rom[entry + 7] = (uint8_t) (offset >> 24);
}

/* Load the start-up module at offset, returning its word-aligned size, or 0 */
static uint32_t
etherh_load_module(etherh_t *e, uint32_t offset)
{
	char fn[sizeof(podule_path) + sizeof(ROM_MODULE)];
	FILE *f;
	long len;
	size_t got;

	snprintf(fn, sizeof(fn), "%s%s", podule_path, ROM_MODULE);
	f = fopen(fn, "rb");
	if (f == NULL) {
		return 0;
	}
	if (fseek(f, 0, SEEK_END) != 0 || (len = ftell(f)) <= 0 ||
	    (unsigned long) len > ROM_SIZE - offset || fseek(f, 0, SEEK_SET) != 0) {
		fclose(f);
		return 0;
	}
	got = fread(e->rom + offset, 1, (size_t) len, f);
	fclose(f);
	if (got != (size_t) len) {
		memset(e->rom + offset, 0, (size_t) len);
		return 0;
	}
	return ((uint32_t) len + 3) & ~3u;
}

/*
 * The identity: Acorn-conformant, chunk directory present, 8 bits wide. The
 * directory has the description and, when it can be loaded, the start-up
 * module, and ends with a zero entry.
 */
static void
etherh_build_rom(etherh_t *e)
{
	const uint32_t dir = 16;
	uint32_t base = dir + 3 * 8;
	uint32_t entry = dir;
	char desc[64];
	uint32_t len;

	memset(e->rom, 0, sizeof(e->rom));
	e->rom[1] = 0x01;			/* chunk directories present */
	e->rom[3] = ETHERH_PRODUCT & 0xff;
	e->rom[4] = ETHERH_PRODUCT >> 8;
	e->rom[5] = ETHERH_MANUFACTURER & 0xff;
	e->rom[6] = ETHERH_MANUFACTURER >> 8;

	/* The drivers take the MAC from after the '('. RISC OS's looks for it no
	   earlier than the 17th character, so the name in front is long enough
	   to put it there. */
	snprintf(desc, sizeof(desc), "i-Cubed EtherLan 600 (%02x:%02x:%02x:%02x:%02x:%02x)",
	         e->mac[0], e->mac[1], e->mac[2], e->mac[3], e->mac[4], e->mac[5]);
	len = (uint32_t) strlen(desc) + 1;
	memcpy(e->rom + base, desc, len);
	etherh_rom_chunk(e, entry, 0xf5, len, base);	/* device data: description */
	entry += 8;
	base += (len + 3) & ~3u;

	len = etherh_load_module(e, base);
	if (len != 0) {
		etherh_rom_chunk(e, entry, 0x81, len, base);	/* RISC OS module */
	}
}

/* The card's own MAC: the machine's, with bit 6 of the fourth byte flipped,
   so it differs from the paravirtual card's */
static void
etherh_choose_mac(etherh_t *e)
{
	const char *configured = podule_callbacks->config_get_string(e->podule, "macaddress", NULL);

	if (configured != NULL && network_macaddress_parse(configured, e->mac)) {
		return;
	}
	memcpy(e->mac, network_hwaddr, 6);
	if ((e->mac[0] | e->mac[1] | e->mac[2] | e->mac[3] | e->mac[4] | e->mac[5]) == 0) {
		/* No machine address to derive from: a fixed locally administered one */
		static const uint8_t fallback[6] = { 0x02, 0x00, 0xa4, 0x00, 0x00, 0x01 };

		memcpy(e->mac, fallback, 6);
		return;
	}
	e->mac[3] ^= 0x40;
}

static int
etherh_init(podule_t *podule)
{
	etherh_t *e;

	if (the_card != NULL) {
		return -1;
	}
	e = calloc(1, sizeof(*e));
	if (e == NULL) {
		return -1;
	}
	e->podule = podule;
	podule->p = e;

	etherh_choose_mac(e);
	etherh_build_rom(e);
	etherh_chip_reset(e);

	the_card = e;
	network_device_attach(e->mac, etherh_receive, e);
	return 0;
}

static void
etherh_close(podule_t *podule)
{
	etherh_t *e = podule->p;

	if (e == NULL) {
		return;
	}
	network_device_detach();
	the_card = NULL;
	free(e);
	podule->p = NULL;
}

static void
etherh_reset(podule_t *podule)
{
	etherh_t *e = podule->p;

	e->ctrl = 0;
	etherh_chip_reset(e);
}

static const podule_header_t etherh_podule_header = {
	.version = PODULE_API_VERSION,
	.flags = PODULE_FLAGS_UNIQUE | PODULE_FLAGS_NET,
	.short_name = "etherh",
	.name = "i-Cubed EtherH 600 network card",
	.functions = {
		.init = etherh_init,
		.close = etherh_close,
		.reset = etherh_reset,
		.read_b = etherh_read_b,
		.read_w = etherh_read_w,
		.write_b = etherh_write_b,
		.write_w = etherh_write_w,
	},
	.config = NULL
};

const podule_header_t *
etherh_probe(const podule_callbacks_t *callbacks, char *path)
{
	snprintf(podule_path, sizeof(podule_path), "%s", path != NULL ? path : "");
	podule_callbacks = callbacks;
	return &etherh_podule_header;
}
