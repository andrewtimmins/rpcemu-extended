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

/* IDE emulation */

void callbackide(void);

#define _LARGEFILE_SOURCE
#define _LARGEFILE64_SOURCE
#define _GNU_SOURCE
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <string.h>

#include <sys/types.h>

#include "lfs-compat.h"
#include "rpcemu.h"
#include "vidc20.h"
#include "mem.h"
#include "iomd.h"
#include "ide.h"
#include "cmos.h"
#include "arm.h"
#include "savestate.h"

/* Bits of 'atastat' */
#define ERR_STAT		0x01
#define DRQ_STAT		0x08 /* Data request */
#define SEEK_STAT		0x10 /* Device seek complete (DSC) */
#define READY_STAT		0x40
#define BUSY_STAT		0x80
#define DRQ_READY_STAT		(DRQ_STAT | READY_STAT)

/* Bits of 'error' */
#define ABRT_ERR		0x04 /* Command aborted */
#define MCR_ERR			0x08 /* Media change request */
#define IDNF_ERR		0x10 /* ID not found / invalid sector */

/* ATA Commands */
#define WIN_SRST			0x08 /* ATAPI Device Reset */
#define WIN_RECAL			0x10
#define WIN_RESTORE			WIN_RECAL
#define WIN_READ			0x20 /* 28-Bit Read */
#define WIN_WRITE			0x30 /* 28-Bit Write */
#define WIN_VERIFY			0x40 /* 28-Bit Verify */
#define WIN_FORMAT			0x50
#define WIN_SEEK			0x70
#define WIN_SPECIFY			0x91 /* Initialize Drive Parameters */
#define WIN_PACKETCMD			0xA0 /* Send a packet command. */
#define WIN_PIDENTIFY			0xA1 /* Identify ATAPI device */
#define WIN_SETIDLE1			0xE3
#define WIN_IDENTIFY			0xEC /* Ask drive to identify itself */
#define WIN_SETMULT			0xC6 /* Set multiple mode */
#define WIN_SETFEATURES			0xEF /* Set features */
#define WIN_STANDBY			0xE0 /* Standby immediate */
#define WIN_IDLEIMMEDIATE		0xE1 /* Idle immediate */
#define WIN_CHECKPOWER			0xE5 /* Check power mode */
#define WIN_READ_NATIVE_MAX		0xF8 /* Read native max address */

/* ATAPI Commands */
#define GPCMD_INQUIRY			0x12
#define GPCMD_MODE_SELECT_10		0x55
#define GPCMD_MODE_SENSE_10		0x5a
#define GPCMD_PAUSE_RESUME		0x4b
#define GPCMD_PLAY_AUDIO_12		0xa5
#define GPCMD_READ_CD			0xbe
#define GPCMD_READ_10			0x28
#define GPCMD_READ_CDVD_CAPACITY	0x25
#define GPCMD_PREVENT_ALLOW_MEDIUM_REMOVAL 0x1e
#define GPCMD_READ_HEADER		0x44
#define GPCMD_READ_SUBCHANNEL		0x42
#define GPCMD_READ_TOC_PMA_ATIP		0x43
#define GPCMD_REQUEST_SENSE		0x03
#define GPCMD_SEEK			0x2b
#define GPCMD_SEND_DVD_STRUCTURE	0xad
#define GPCMD_SET_SPEED			0xbb
#define GPCMD_START_STOP_UNIT		0x1b
#define GPCMD_TEST_UNIT_READY		0x00

/* Mode page codes for mode sense/set */
#define GPMODE_R_W_ERROR_PAGE		0x01
#define GPMODE_CDROM_PAGE		0x0d
#define GPMODE_CAPABILITIES_PAGE	0x2a
#define GPMODE_ALL_PAGES		0x3f
#define GPMODE_AUDIO_CTL_PAGE		0x0e

/* ATAPI Sense Keys */
#define SENSE_NONE		0
#define SENSE_NOT_READY		2
#define SENSE_ILLEGAL_REQUEST	5
#define SENSE_UNIT_ATTENTION	6

/* ATAPI Additional Sense Codes */
#define ASC_ILLEGAL_OPCODE		0x20
#define ASC_INVALID_FIELD_IN_CDB	0x24
#define ASC_MEDIUM_MAY_HAVE_CHANGED	0x28
#define ASC_MEDIUM_NOT_PRESENT		0x3a

/* Tell RISC OS that we have a 4x CD-ROM drive (600kb/sec data, 706kb/sec raw).
   Not that it means anything */
#define CDROM_SPEED	706

/** Evaluate to non-zero if the currently selected drive is an ATAPI device */
#define IDE_DRIVE_IS_CDROM(ide) \
	(config.cdromenabled && (ide.drive == 1))

/**
 * Is there anything at all on the currently selected drive?
 *
 * Each drive has its own register file, so an empty drive returns its own
 * (zeroed or signature) values rather than borrowing its neighbour's.
 * When the CD-ROM is enabled the IDE bus is always active — on real
 * hardware the controller (IOMD) is always present — so both drives
 * respond, even when drive 0 has no hard disc image.
 */
#define IDE_DRIVE_PRESENT(ide) \
	(ide_drive_is_hdd((ide).drive) || IDE_DRIVE_IS_CDROM(ide) || \
	 config.cdromenabled)

/** The register file of the drive currently selected by the guest. */
#define IDE_R	(ide.regs[ide.drive])

ATAPI *atapi;
int idecallback = 0;

static void callreadcd(void);
static inline int ide_drive_is_hdd(int drive);
static void atapicommand(void);
static int atapi_allocation_length(void);
static void ide_next_sector(void);

/*
 * The programmed register file, one set per device.
 *
 * Real hardware gives each drive its own, and guest software depends on that:
 * after a reset it reads the signature registers to tell an ATA disc (01 01 00
 * 00) from an ATAPI device (01 01 14 EB), and an absent drive from either. One
 * shared set could only ever hold one identity, so whichever drive answered
 * last spoke for both.
 */
typedef struct {
        uint8_t atastat;
        unsigned char error;
        int secount, sector, cylinder, head, cylprecomp;
} IDEDriveRegs;

static struct
{
        IDEDriveRegs regs[2];
        int drive;
        unsigned char command;
        unsigned char fdisk;
        int pos;
        int packlen;
        int spt[2], hpc[2];
        int packetstatus;
        int cdpos,cdlen;
        unsigned char sense_key;
        unsigned char asc;
        int discchanged;
        int reset;
        FILE *hdfile[2];
        off64_t hd_filesize[2];
        int skip512[2];
        int lba_cmd[2];
        uint16_t buffer[65536];
} ide;

static void
ide_run_callback(void)
{
	idecallback = 0;
	callbackide();
}

static inline void
ide_read_complete(void)
{
	ide.pos = 0;
	IDE_R.atastat = READY_STAT;
	if (ide.command == WIN_READ) {
		IDE_R.secount--;
		if (IDE_R.secount) {
			ide_next_sector();
			IDE_R.atastat = BUSY_STAT;
			ide_run_callback();
		}
	}
}

static inline void
ide_write_complete(void)
{
	ide.pos = 0;
	IDE_R.atastat = BUSY_STAT;
	ide_run_callback();
}

/** ATA post-reset task-file values expected by RISC OS after SRST. */
static void
ide_apply_post_reset_signature(int d)
{
	IDEDriveRegs *r = &ide.regs[d];

	memset(r, 0, sizeof(*r));

	if (ide_drive_is_hdd(d)) {
		/* ATA: sector count 1, sector 1, cylinder 0. */
		r->atastat = READY_STAT;
		r->error = 0x01; /* Diagnostic code: device passed */
		r->secount = 1;
		r->sector = 1;
		r->cylinder = 0;
	} else if (config.cdromenabled && d == 1) {
		/* ATAPI: the same, but cylinder 0xEB14. This is the whole
		   difference software has to go on, so a packet device must
		   report it or it is taken for a hard disc. */
		r->atastat = READY_STAT;
		r->error = 0x01;
		r->secount = 1;
		r->sector = 1;
		r->cylinder = 0xeb14;
	} else if (config.cdromenabled && d == 0) {
		/* No hard disc image, but the CD-ROM on drive 1 means the
		   IDE bus is active.  Present an ATAPI signature so ADFS
		   recognises a live device and initialises the IDE layer,
		   but does not register a phantom hard disc on :4.
		   IDENTIFY PACKET DEVICE will abort (drive 0 is not really
		   ATAPI), so CDFSSoftATAPI moves on to drive 1 where the
		   real CD-ROM is. */
		r->atastat = READY_STAT;
		r->error = 0x01;
		r->secount = 1;
		r->sector = 1;
		r->cylinder = 0xeb14;
	}

	/* A truly empty bus (no HDD, no CD-ROM) keeps zeroed registers
	   so the controller reads as absent. */
}

/** Controller state that is not per-drive, plus both drives' signatures. */
static void
ide_reset_shared_state(void)
{
	ide.command = 0;
	ide.pos = 0;
	ide.reset = 0;
	ide.packetstatus = 0;
	ide.packlen = 0;
	ide.cdlen = ide.cdpos = 0;
	memset(ide.buffer, 0, 512);

	ide_apply_post_reset_signature(0);
	ide_apply_post_reset_signature(1);
}

static void
ide_reset_controller_state(void)
{
	ide.drive = 0;
	ide.fdisk = 0;
	ide.lba_cmd[0] = ide.lba_cmd[1] = 0;
	ide.discchanged = 0;
	ide.sense_key = SENSE_NONE;
	ide.asc = 0;
	ide_reset_shared_state();
}

static inline void
ide_irq_raise(void)
{
	iomd.irqb.status |= IOMD_IRQB_IDE;
	updateirqs();
}

static inline void
ide_irq_lower(void)
{
	iomd.irqb.status &= ~IOMD_IRQB_IDE;
	updateirqs();
}

static inline int
ide_drive_is_hdd(int drive)
{
	return ide.hdfile[drive] != NULL && !(config.cdromenabled && drive == 1);
}

static off64_t
ide_hd_logical_sectors(int drive)
{
	if (!ide_drive_is_hdd(drive)) {
		return 0;
	}
	return (ide.hd_filesize[drive] / 512) - ide.skip512[drive];
}

static void
ide_media_error_idnf(void)
{
	IDE_R.atastat = READY_STAT | ERR_STAT;
	IDE_R.error = IDNF_ERR;
	ide_irq_raise();
}

void
ide_get_snapshot(IDEStateSnapshot *snapshot)
{
        if (snapshot == NULL) {
                return;
        }

        memset(snapshot, 0, sizeof(*snapshot));
        snapshot->atastat = IDE_R.atastat;
        snapshot->error = IDE_R.error;
        snapshot->secount = IDE_R.secount;
        snapshot->sector = IDE_R.sector;
        snapshot->cylinder = IDE_R.cylinder;
        snapshot->head = IDE_R.head;
        snapshot->drive = (uint8_t) ide.drive;
        snapshot->cylprecomp = IDE_R.cylprecomp;
        snapshot->command = ide.command;
        snapshot->fdisk = ide.fdisk;
        snapshot->pos = ide.pos;
        snapshot->packlen = ide.packlen;
        snapshot->packet_status = (uint8_t) ide.packetstatus;
        snapshot->cdpos = ide.cdpos;
        snapshot->cdlen = ide.cdlen;
        snapshot->asc = ide.asc;
        snapshot->disc_changed = (uint8_t) (ide.discchanged != 0);
        snapshot->reset_in_progress = (uint8_t) (ide.reset != 0);
        snapshot->command = ide.command;
        snapshot->fdisk = ide.fdisk;
        snapshot->pos = ide.pos;
        snapshot->packlen = ide.packlen;
        snapshot->packet_status = (uint8_t) ide.packetstatus;
        snapshot->cdpos = ide.cdpos;
        snapshot->cdlen = ide.cdlen;
        snapshot->asc = ide.asc;
        snapshot->disc_changed = (uint8_t) (ide.discchanged != 0);
        snapshot->reset_in_progress = (uint8_t) (ide.reset != 0);
        for (int d = 0; d < 2; d++) {
                snapshot->spt[d] = ide.spt[d];
                snapshot->hpc[d] = ide.hpc[d];
                snapshot->drive_skip512[d] = (uint8_t) (ide.skip512[d] != 0);
                snapshot->drive_lba[d] = (uint8_t) (ide.lba_cmd[d] != 0);
                snapshot->drive_present[d] = (uint8_t) (ide.hdfile[d] != NULL);
                snapshot->drive_is_cdrom[d] = (uint8_t) (config.cdromenabled && (d == 1));
        }
}

/**
 * Copy a string into a buffer, padding with spaces, and placing characters as
 * if they were packed into 16-bit values, stored little-endian.
 *
 * @param str Destination buffer
 * @param src Source string
 * @param len Length of destination buffer to fill in. Strings shorter than
 *            this length will be padded with spaces.
 */
static void
ide_padstr(char *str, const char *src, int len)
{
	int i, v;

	for (i = 0; i < len; i++) {
		if (*src != '\0') {
			v = *src++;
		} else {
			v = ' ';
		}
		str[i ^ 1] = v;
	}
}

/**
 * Copy a string into a buffer, padding with spaces. Does not add string
 * terminator.
 *
 * @param buf      Destination buffer
 * @param buf_size Size of destination buffer to fill in. Strings shorter than
 *                 this length will be padded with spaces.
 * @param src      Source string
 */
static void
ide_padstr8(uint8_t *buf, int buf_size, const char *src)
{
	int i;

	for (i = 0; i < buf_size; i++) {
		if (*src != '\0') {
			buf[i] = *src++;
		} else {
			buf[i] = ' ';
		}
	}
}

/**
 * Fill in ide.buffer with the output of the "IDENTIFY DEVICE" command
 */
static void
ide_identify(int drive)
{
	uint32_t sectors;
	const int spt = ide.spt[drive];
	const int hpc = ide.hpc[drive];

	memset(ide.buffer, 0, 512);

	sectors = (uint32_t) ide_hd_logical_sectors(drive);
	if (sectors > 0x0FFFFFFFU) {
		sectors = 0x0FFFFFFFU;
	}

	/* The cylinders that fit the image, as a real drive reports. A host that
	   trusts CHS over the LBA count otherwise sees 65535 cylinders - 32GB -
	   whatever the image holds. */
	uint32_t cylinders = sectors / (uint32_t) (hpc * spt);
	if (cylinders > 65535) {
		cylinders = 65535;
	}
	if (cylinders == 0) {
		cylinders = 1;
	}
	const uint32_t chs_sectors = cylinders * (uint32_t) (hpc * spt);

	/* Word 0: fixed ATA device */
	ide.buffer[0] = 0x0040;
	/* Legacy CHS translation geometry */
	ide.buffer[1] = (uint16_t) cylinders;
	ide.buffer[3] = hpc;   /* Heads */
	ide.buffer[6] = spt;   /* Sectors per track */
	ide_padstr((char *) (ide.buffer + 10), "", 20); /* Serial Number */
	ide_padstr((char *) (ide.buffer + 23), "v1.0", 8); /* Firmware */
	ide_padstr((char *) (ide.buffer + 27), "RPCEmuHD", 40); /* Model */
	/* Capabilities: LBA supported (bit 9) */
	ide.buffer[49] = 0x2f00;
	ide.buffer[50] = 0x4000; /* Capabilities (bit 14 set per ATA spec) */
	/* Validity bits for words 54-70 and 88 */
	ide.buffer[53] = 0x0007;
	ide.buffer[54] = hpc;
	ide.buffer[55] = (uint16_t) cylinders; /* Current cylinders */
	ide.buffer[56] = spt;
	ide.buffer[57] = (uint16_t) (chs_sectors & 0xFFFF); /* Current CHS capacity */
	ide.buffer[58] = (uint16_t) ((chs_sectors >> 16) & 0xFFFF);
	/* Current and total addressable sectors in LBA mode (28-bit) */
	ide.buffer[60] = (uint16_t) (sectors & 0xFFFF);
	ide.buffer[61] = (uint16_t) ((sectors >> 16) & 0xFFFF);
	/* ATA version and command-set support (expected by RISC OS 5 ADFS) */
	ide.buffer[80] = 0x007E;
	ide.buffer[81] = 0x0026;
	ide.buffer[83] = 0x7400;
	ide.buffer[84] = 0x7400;
	ide.buffer[85] = 0x7400;
	ide.buffer[86] = 0x7400;
	ide.buffer[88] = 0x0020;
	/* 48-bit capacity (low 32 bits; sufficient for images under 128 GiB) */
	ide.buffer[100] = (uint16_t) (sectors & 0xFFFF);
	ide.buffer[101] = (uint16_t) ((sectors >> 16) & 0xFFFF);
	ide.buffer[102] = 0;
	ide.buffer[103] = 0;
}

/**
 * Fill in ide.buffer with the output of the "IDENTIFY PACKET DEVICE" command
 */
static void
ide_atapi_identify(void)
{
	memset(ide.buffer, 0, 512);

	ide.buffer[0] = 0x8000 | (5<<8) | 0x80; /* ATAPI device, CD-ROM drive, removable media */
	ide_padstr((char *) (ide.buffer + 10), "", 20); /* Serial Number */
	ide_padstr((char *) (ide.buffer + 23), "v1.0", 8); /* Firmware */
	ide_padstr((char *) (ide.buffer + 27), "RPCEmuCD", 40); /* Model */
	ide.buffer[49] = 0x200; /* LBA supported */
}

/**
 * Fill in ide.buffer with the output of the ATAPI "MODE SENSE" command
 *
 * @param pos Offset within the buffer to start filling in data
 *
 * @return Offset within the buffer after the end of the data
 */
static uint32_t
ide_atapi_mode_sense(uint32_t pos)
{
	uint8_t *buf = (uint8_t *) ide.buffer;

	/* &01 - Read error recovery */
	buf[pos++] = GPMODE_R_W_ERROR_PAGE;
	buf[pos++] = 6; /* Page length */
	buf[pos++] = 0; /* Error recovery parameters */
	buf[pos++] = 3; /* Read retry count */
	buf[pos++] = 0; /* Reserved */
	buf[pos++] = 0; /* Reserved */
	buf[pos++] = 0; /* Reserved */
	buf[pos++] = 0; /* Reserved */

	/* &0D - CD-ROM Parameters */
	buf[pos++] = GPMODE_CDROM_PAGE;
	buf[pos++] = 6; /* Page length */
	buf[pos++] = 0; /* Reserved */
	buf[pos++] = 1; /* Inactivity time multiplier *NEEDED BY RISCOS* value is a guess */
	buf[pos++] = 0; buf[pos++] = 60; /* MSF settings */
	buf[pos++] = 0; buf[pos++] = 75; /* MSF settings */

	/* &2A - CD-ROM capabilities and mechanical status */
	buf[pos++] = GPMODE_CAPABILITIES_PAGE;
	buf[pos++] = 0x12; /* Page length */
	buf[pos++] = 0; buf[pos++] = 0; /* CD-R methods */
	buf[pos++] = 1; /* Supports audio play, not multisession */
	buf[pos++] = 0; /* Some other stuff not supported */
	buf[pos++] = 0; /* Some other stuff not supported (lock state + eject) */
	buf[pos++] = 0; /* Some other stuff not supported */
	buf[pos++] = (uint8_t) (CDROM_SPEED >> 8);
	buf[pos++] = (uint8_t) CDROM_SPEED; /* Maximum speed */
	buf[pos++] = 0; buf[pos++] = 2; /* Number of audio levels - on and off only */
	buf[pos++] = 0; buf[pos++] = 0; /* Buffer size - none */
	buf[pos++] = (uint8_t) (CDROM_SPEED >> 8);
	buf[pos++] = (uint8_t) CDROM_SPEED; /* Current speed */
	buf[pos++] = 0; /* Reserved */
	buf[pos++] = 0; /* Drive digital format */
	buf[pos++] = 0; /* Reserved */
	buf[pos++] = 0; /* Reserved */

	return pos;
}

/**
 * Write the CD Audio Control mode page (&0E) into the ATAPI buffer: audio
 * channel 0 to port 0 and channel 1 to port 1, both at full volume, which is
 * what a drive reports before anyone has set it. Kept out of the "all pages"
 * reply so that reply stays as RISC OS has always seen it.
 *
 * @param pos Offset in the buffer to write the page
 * @return Offset after the page
 */
static uint32_t
ide_atapi_mode_sense_audio(uint32_t pos)
{
	uint8_t *buf = (uint8_t *) ide.buffer;

	buf[pos++] = GPMODE_AUDIO_CTL_PAGE;
	buf[pos++] = 0x0e;	/* Page length */
	buf[pos++] = 0x04;	/* IMMED */
	buf[pos++] = 0; buf[pos++] = 0; buf[pos++] = 0;	/* Reserved */
	buf[pos++] = 0; buf[pos++] = 0;	/* Obsolete */
	buf[pos++] = 1; buf[pos++] = 0xff;	/* Port 0: channel 0, full volume */
	buf[pos++] = 2; buf[pos++] = 0xff;	/* Port 1: channel 1, full volume */
	buf[pos++] = 0; buf[pos++] = 0;	/* Port 2: muted */
	buf[pos++] = 0; buf[pos++] = 0;	/* Port 3: muted */

	return pos;
}

/**
 * Return the logical block address from the current register values
 * (CHS or 28-bit LBA, without any image boot-block offset).
 */
static uint32_t
ide_get_lba_address(void)
{
	if (ide.lba_cmd[ide.drive]) {
		/* ATA-3: head bits 27:24, cylinder bits 23:8, sector bits 7:0 */
		return (uint32_t) ((IDE_R.head << 24) | (IDE_R.cylinder << 8) | IDE_R.sector);
	}

	const int heads = ide.hpc[ide.drive];
	const int sectors = ide.spt[ide.drive];

	return (uint32_t) ((((off64_t) IDE_R.cylinder * heads) + IDE_R.head) *
	    sectors) + (IDE_R.sector - 1);
}

/**
 * Return the sector index used to locate data in the host image file.
 * Images with a 512-byte RISC OS boot block at offset 0 skip one sector.
 */
static off64_t
ide_get_sector(void)
{
	return (off64_t) ide_get_lba_address() + ide.skip512[ide.drive];
}

static int
ide_sector_byte_offset_valid(off64_t byte_offset)
{
	if (!ide_drive_is_hdd(ide.drive)) {
		return 0;
	}
	return byte_offset >= 0 && byte_offset + 512 <= ide.hd_filesize[ide.drive];
}

/**
 * Move to the next sector using CHS addressing
 */
static void
ide_next_sector(void)
{
	if (ide.lba_cmd[ide.drive]) {
		uint32_t lba = ide_get_lba_address() + 1;
		IDE_R.head = (lba >> 24) & 0xf;
		IDE_R.cylinder = (lba >> 8) & 0xffff;
		IDE_R.sector = lba & 0xff;
	} else {
		IDE_R.sector++;
		if (IDE_R.sector == (ide.spt[ide.drive] + 1)) {
			IDE_R.sector = 1;
			IDE_R.head++;
			if (IDE_R.head == ide.hpc[ide.drive]) {
				IDE_R.head = 0;
				IDE_R.cylinder++;
			}
		}
	}
}

/**
 * Given an open harddisc image, attempt to use a heuristic to determine
 * if the image is one of the 'bugged' (offset by 512 bytes/1 sector)
 * and also fill in the sectors per track and heads per cylinder values from
 * the image file (or use defaults if not valid)
 *
 * @param fh Open file handle
 * @param d drive number
 */
/**
 * Read a FileCore boot block from an image and return its disc record's
 * geometry, if the block is genuine: its check byte must match and the sector
 * size be one FileCore uses. Anything else at that offset - another
 * filesystem's data, say - is not a disc record and must not set the geometry.
 *
 * @param fh   Open file handle
 * @param base Image offset of the 512-byte boot block
 * @param spt  Set to the sectors per track
 * @param hpc  Set to the heads
 * @param log2_sec_size Set to log2 of the sector size
 * @return Non-zero if a valid boot block was found
 */
static int
ide_image_read_boot_block(FILE *fh, off64_t base, int *spt, int *hpc, int *log2_sec_size)
{
	uint8_t bb[512];
	unsigned check = 0;
	int i;

	if (fseeko64(fh, base, SEEK_SET) != 0 || fread(bb, sizeof(bb), 1, fh) != 1) {
		return 0;
	}

	/* FileCore's boot block check: a sum with end-around carry, from the
	   last data byte down to the first */
	for (i = 510; i >= 0; i--) {
		check = (check & 0xff) + (check >> 8) + bb[i];
	}
	if ((check & 0xff) != bb[511]) {
		return 0;
	}

	/* The disc record is at &1C0 in the boot block */
	*log2_sec_size = bb[0x1c0];
	*spt = bb[0x1c1];
	*hpc = bb[0x1c2];
	return *log2_sec_size >= 8 && *log2_sec_size <= 10 && *spt != 0 && *hpc != 0;
}

/**
 * Given an open harddisc image, attempt to use a heuristic to determine
 * if the image is one of the 'bugged' (offset by 512 bytes/1 sector)
 * and also fill in the sectors per track and heads per cylinder values from
 * the image file (or use defaults if not valid)
 *
 * @param fh Open file handle
 * @param d drive number
 */
static void
ide_image_set_spt_hpc_skip512(FILE *fh, int d)
{
	int log2_sec_size = 0;

	ide.skip512[d] = 0;

	if (ide_image_read_boot_block(fh, 0xe00, &ide.spt[d], &ide.hpc[d], &log2_sec_size)) {
		/* Boot block one sector late: a 'bugged' image */
		ide.skip512[d] = 1;
	} else if (!ide_image_read_boot_block(fh, 0xc00, &ide.spt[d], &ide.hpc[d], &log2_sec_size)) {
		/* No FileCore disc here: sensible defaults */
		ide.spt[d] = 63;
		ide.hpc[d] = 16;
	}
	rpclog("IDE: drive %d: log2_sec_size %d, spt %d, hpc %d%s\n",
	    d, log2_sec_size, ide.spt[d], ide.hpc[d],
	    ide.skip512[d] ? " (image offset by one sector)" : "");
}

static int
path_is_absolute(const char *path)
{
	if (path == NULL || path[0] == '\0') {
		return 0;
	}
	if (path[0] == '/' || path[0] == '\\') {
		return 1;
	}
	if (strncmp(path, "./", 2) == 0) {
		return 1;
	}
	/* Drive letter path (harmless on Linux; useful for imported configs) */
	if (((path[0] >= 'A' && path[0] <= 'Z') || (path[0] >= 'a' && path[0] <= 'z'))
	    && path[1] == ':') {
		return 1;
	}
	return 0;
}

static void
resolve_hd_path(const char *filename, char *pathname, size_t pathname_size)
{
	if (path_is_absolute(filename)) {
		snprintf(pathname, pathname_size, "%s", filename);
		return;
	}

	snprintf(pathname, pathname_size, "%s%s", rpcemu_get_datadir(), filename);
}

/**
 * Prepare a hard disc image, open the file and attach it to the IDE device
 *
 * @param d drive number 0 or 1
 * @param filename path to HD image (absolute, or relative to datadir)
 */
static void
loadhd(int d, const char *filename)
{
	char pathname[512];

	if (filename == NULL || filename[0] == '\0') {
		return;
	}

	resolve_hd_path(filename, pathname, sizeof(pathname));

	if (ide.hdfile[d] == NULL) {
		ide.hdfile[d] = fopen64(pathname, "rb+");
		if (ide.hdfile[d] == NULL) {
			if (errno == ENOENT) {
				rpclog("IDE: No hard disc image '%s' (drive %d) - skipping\n",
				       pathname, d);
				return;
			}
			error("Cannot open hard disc image '%s': %s",
			      pathname, strerror(errno));
			return;
		}
	}

	fseeko64(ide.hdfile[d], 0, SEEK_END);
	const off64_t filesize = ftello64(ide.hdfile[d]);

	if (filesize == 0) {
		fclose(ide.hdfile[d]);
		ide.hdfile[d] = NULL;
		rpclog("IDE: Skipping empty hard disc image '%s' (drive %d) - "
		       "create or copy a disc image and reset\n",
		       pathname, d);
		return;
	}

	ide.hd_filesize[d] = filesize;
	ide_image_set_spt_hpc_skip512(ide.hdfile[d], d);

	rpclog("IDE: Loaded file '%s' as IDE disc %d, size %" PRId64 " MB (%" PRId64
	       "), %" PRId64 " logical sectors%s\n",
		filename,
		d,
		(int64_t) filesize / 1024 / 1024,
		(int64_t) filesize,
		(int64_t) ide_hd_logical_sectors(d),
		ide.skip512[d] ? ", 512-byte boot block at start" : "");
}

static void
ide_log_drive_summary(void)
{
	for (int d = 0; d < 2; d++) {
		if (ide_drive_is_hdd(d)) {
			rpclog("IDE: Drive %d attached, %" PRId64 " logical sectors (%" PRId64 " bytes)\n",
			       d,
			       (int64_t) ide_hd_logical_sectors(d),
			       (int64_t) ide.hd_filesize[d]);
		} else if (config.cdromenabled && d == 1) {
			rpclog("IDE: Drive %d CD-ROM (HD5 unavailable)\n", d);
		} else {
			rpclog("IDE: Drive %d not present\n", d);
		}
	}
}

int
ide_attached_hdd_count(void)
{
	int count = 0;

	for (int d = 0; d < 2; d++) {
		if (ide_drive_is_hdd(d)) {
			count++;
		}
	}
	return count;
}

void
ide_reload_images(void)
{
	resetide();
	cmos_sync_ide_drive_count();
}

void resetide(void)
{
        int d;
        char hd_path[1024];

        /* Close hard disk image files (if previously open) */
        for (d = 0; d < 2; d++) {
                if (ide.hdfile[d] != NULL) {
                        fclose(ide.hdfile[d]);
                        ide.hdfile[d] = NULL;
                }
                ide.hd_filesize[d] = 0;
        }

	ide_reset_controller_state();
        idecallback = 0;

	/* Load HD4: optional override in config, otherwise machine directory */
	if (config.hd4_path[0] != '\0') {
		if (path_is_absolute(config.hd4_path)) {
			loadhd(0, config.hd4_path);
		} else {
			snprintf(hd_path, sizeof(hd_path), "%s%s",
			         rpcemu_get_machine_datadir(), config.hd4_path);
			loadhd(0, hd_path);
		}
	} else {
		snprintf(hd_path, sizeof(hd_path), "%shd4.hdf", rpcemu_get_machine_datadir());
		loadhd(0, hd_path);
	}

	/* Load HD5: only when CD-ROM is disabled */
	if (!config.cdromenabled) {
		snprintf(hd_path, sizeof(hd_path), "%shd5.hdf", rpcemu_get_machine_datadir());
		loadhd(1, hd_path);
	}

	/* The signatures depend on what each drive turned out to be, and the
	   reset above ran before the images were opened. */
	ide_apply_post_reset_signature(0);
	ide_apply_post_reset_signature(1);

	ide_log_drive_summary();
}

void writeidew(uint16_t val)
{
#ifdef _RPCEMU_BIG_ENDIAN
		val=(val>>8)|(val<<8);
#endif
        ide.buffer[ide.pos >> 1] = val;
        ide.pos+=2;

        if (ide.packetstatus==4)
        {
                if (ide.pos>=(ide.packlen+2))
                {
                        ide.packetstatus=5;
                        idecallback=6;
//                        rpclog("Packet over!\n");
                        ide_irq_lower();
                }
                return;
        }
        else if (ide.packetstatus==5) return;
        else if (ide.command == WIN_PACKETCMD && ide.pos>=0xC)
        {
                ide.pos=0;
                IDE_R.atastat = BUSY_STAT;
                ide.packetstatus=1;
                idecallback=60;
//                rpclog("Packet now waiting!\n");
        }
        else if (ide.pos>=512)
        {
                ide_write_complete();
        }
}

void writeide(uint16_t addr, uint8_t val)
{
        uint8_t *idebufferb = (uint8_t *) ide.buffer;

        switch (addr)
        {
        case 0x1F0: /* Data */
                idebufferb[ide.pos++]=val;
                if (ide.pos>=512)
                {
                        ide_write_complete();
                }
                return;

        case 0x1F1: /* Features */
                IDE_R.cylprecomp=val;
                return;

        case 0x1F2: /* Sector count */
                IDE_R.secount=val;
                return;

        case 0x1F3: /* Sector */
                IDE_R.sector=val;
                return;

        case 0x1F4: /* Cylinder low */
                IDE_R.cylinder=(IDE_R.cylinder&0xFF00)|val;
                return;

        case 0x1F5: /* Cylinder high */
                IDE_R.cylinder=(IDE_R.cylinder&0xFF)|(val<<8);
                return;

        case 0x1F6: /* Drive/Head */
                IDE_R.head=val&0xF;
                if (((val>>4)&1)!=ide.drive)
                {
                        idecallback=0;
                        IDE_R.atastat = READY_STAT;
                        IDE_R.error=0;
                        IDE_R.secount=1;
                        IDE_R.sector=1;
                        IDE_R.head=0;
                        IDE_R.cylinder=0;
                        IDE_R.cylprecomp=0;
                        ide.reset = 0;
                        ide.command=0;
                        ide.packetstatus=0;
                        ide.packlen=0;
                        ide.cdlen=ide.cdpos=ide.pos=0;
                        memset(ide.buffer, 0, 512);
                        ide_irq_lower();
                }
                ide.drive=(val>>4)&1;
		if (ide.lba_cmd[ide.drive] != (val & 0x40)) {
			// prm bit 6 is LBA addressing flag, per command
			ide.lba_cmd[ide.drive] = val & 0x40;
			rpclog("IDE: Drive %d command using %s\n", ide.drive, ide.lba_cmd[ide.drive] ? "LBA Mode" : "CHS Mode");
		}
                ide.pos=0;
                IDE_R.atastat = READY_STAT;
                return;

        case 0x1F7: /* Command register */
                ide.command=val;
                IDE_R.error=0;
                rpclog("IDE: command %02X drive %d%s\n",
                       val, ide.drive,
                       ide_drive_is_hdd(ide.drive) ? "" : " (no HDD image)");
                switch (val)
                {
                case WIN_SRST: /* ATAPI Device Reset */
                        IDE_R.atastat = READY_STAT;
                        idecallback=100;
                        return;

                case WIN_RESTORE:
                case WIN_SEEK:
                        IDE_R.atastat = READY_STAT;
                        idecallback=100;
                        return;

                case WIN_READ:
                case WIN_VERIFY:
                case WIN_FORMAT:
                case WIN_SPECIFY: /* Initialize Drive Parameters */
                case WIN_PIDENTIFY: /* Identify Packet Device */
                case WIN_SETIDLE1: /* Idle */
                case WIN_IDENTIFY: /* Identify Device */
                case WIN_SETFEATURES:
                case WIN_STANDBY:
                case WIN_IDLEIMMEDIATE:
                case WIN_CHECKPOWER:
                case WIN_SETMULT:
                case WIN_READ_NATIVE_MAX:
                        IDE_R.atastat = BUSY_STAT;
                        ide_run_callback();
                        return;

                case WIN_WRITE:
                        IDE_R.atastat = DRQ_READY_STAT;
                        ide.pos=0;
                        return;

                case WIN_PACKETCMD: /* ATAPI Packet */
                        ide.packetstatus=0;
                        IDE_R.atastat = BUSY_STAT;
                        idecallback=30;
                        ide.pos=0;
                        return;
                }
                rpclog("IDE: unimplemented command %02X\n", val);
                IDE_R.atastat = READY_STAT | ERR_STAT;
                IDE_R.error = ABRT_ERR;
                ide_irq_raise();
                return;

        case 0x3F6: /* Device control */
                if ((ide.fdisk&4) && !(val&4))
                {
                        idecallback=500;
                        ide.reset = 1;
                        IDE_R.atastat = BUSY_STAT;
//                        rpclog("IDE Reset\n");
                }
                ide.fdisk=val;
                return;
        }
        //fatal("Bad IDE write %04X %02X\n", addr, val);
}

/**
 * The status register as the selected drive reports it.
 *
 * A hard disc sets DSC (seek complete) whenever it is not busy: its heads are
 * on track, and hosts may check for it alongside DRDY. ATAPI gives bit 4
 * another meaning (SERV), so the CD-ROM's status is left as it is.
 */
static uint8_t
ide_status(void)
{
        uint8_t stat = IDE_R.atastat;

        if (ide_drive_is_hdd(ide.drive) && !(stat & BUSY_STAT)) {
                stat |= SEEK_STAT;
        }
        return stat;
}

uint8_t readide(uint16_t addr)
{
        const uint8_t *idebufferb = (const uint8_t *) ide.buffer;
        uint8_t temp;

        switch (addr)
        {
        case 0x1F0: /* Data */
//                rpclog("Read data %08X ",ide.pos);
                temp=idebufferb[ide.pos++];
//                rpclog("%04X\n",temp);
                if (ide.pos>=512)
                {
                        ide_read_complete();
                }
                return temp;

        /* The error and signature registers. An absent drive must not answer
           from the shared register file: ADFS reads the signature here to tell
           an ATA disc from an ATAPI one, so leaking the CD-ROM's signature to
           the empty drive beside it made RISC OS show a hard disc that is not
           there (an ADFS ":4" on the icon bar, failing on first access). */
        case 0x1F1: /* Error */
                return IDE_DRIVE_PRESENT(ide) ? IDE_R.error : 0x00;

        case 0x1F2: /* Sector count */
                return IDE_DRIVE_PRESENT(ide) ? (uint8_t) IDE_R.secount : 0x00;

        case 0x1F3: /* Sector */
                return IDE_DRIVE_PRESENT(ide) ? (uint8_t) IDE_R.sector : 0x00;

        case 0x1F4: /* Cylinder low */
                return IDE_DRIVE_PRESENT(ide) ? (uint8_t) (IDE_R.cylinder & 0xFF) : 0x00;

        case 0x1F5: /* Cylinder high */
                return IDE_DRIVE_PRESENT(ide) ? (uint8_t) (IDE_R.cylinder >> 8) : 0x00;

        case 0x1F6: /* Drive/Head */
                return (uint8_t) (0xA0 | (ide.drive << 4) |
                    (ide.lba_cmd[ide.drive] ? 0x40 : 0) | (IDE_R.head & 0x0F));

        case 0x1F7: /* Status */
                ide_irq_lower();
                if (!IDE_DRIVE_PRESENT(ide)) {
                        return 0x00; /* No device selected / not present */
                }
                return ide_status();

        case 0x3F6: /* Alternate Status */
                if (!IDE_DRIVE_PRESENT(ide)) {
                        return 0x00;
                }
                return ide_status();
        }
	//fatal("Bad IDE read %04X\n", addr);
	return 0;
}

uint16_t readidew(void)
{
        uint16_t temp;

        temp = ide.buffer[ide.pos >> 1];
	#ifdef _RPCEMU_BIG_ENDIAN
		temp=(temp>>8)|(temp<<8);
	#endif
        ide.pos+=2;
        if ((ide.pos>=512 && ide.command != WIN_PACKETCMD) || (ide.command == WIN_PACKETCMD && ide.pos>=ide.packlen))
        {
//                rpclog("Over! packlen %i %i\n",ide.packlen,ide.pos);
                ide.pos=0;
                if (ide.command == WIN_PACKETCMD && ide.packetstatus==6)
                {
                        callreadcd();
                }
                else if (ide.command == WIN_PACKETCMD)
                {
                        /* Data phase over: the drive moves to the status
                           phase and interrupts, as READ CD's last block
                           does through callreadcd(). */
                        IDE_R.atastat = BUSY_STAT;
                        ide.packetstatus=2;
                        idecallback=20;
                }
                else
                {
                        IDE_R.atastat = READY_STAT;
                        ide.packetstatus=0;
                        if (ide.command == WIN_READ)
                        {
                                IDE_R.secount--;
                                if (IDE_R.secount)
                                {
                                        ide_next_sector();
                                        IDE_R.atastat = BUSY_STAT;
                                        ide_run_callback();
                                }
                        }
                }
        }
        return temp;
}

void callbackide(void)
{
        off64_t addr;
        int c;
        if (ide.reset)
        {
                ide_reset_shared_state();
                ide_irq_raise();
                return;
        }
        switch (ide.command)
        {
        case WIN_SRST: /*ATAPI Device Reset */
                IDE_R.atastat = READY_STAT;
                IDE_R.error=1; /*Device passed*/
                IDE_R.secount = IDE_R.sector = 1;
                if (IDE_DRIVE_IS_CDROM(ide)) {
                        IDE_R.cylinder = 0xeb14;
                } else {
                        IDE_R.cylinder = 0;
                }
                ide_irq_raise();
                return;

        case WIN_RESTORE:
        case WIN_SEEK:
                if (IDE_DRIVE_IS_CDROM(ide)) {
                        goto abort_cmd;
                }
                IDE_R.atastat = READY_STAT;
                ide_irq_raise();
                return;

        case WIN_SETFEATURES:
        case WIN_STANDBY:
        case WIN_IDLEIMMEDIATE:
                if (!IDE_DRIVE_PRESENT(ide)) {
                        goto abort_cmd;
                }
                IDE_R.atastat = READY_STAT;
                ide_irq_raise();
                return;

        case WIN_CHECKPOWER:
        case WIN_SETMULT:
                if (IDE_DRIVE_IS_CDROM(ide)) {
                        goto abort_cmd;
                }
                if (!ide_drive_is_hdd(ide.drive)) {
                        goto abort_cmd;
                }
                IDE_R.atastat = READY_STAT;
                ide_irq_raise();
                return;

        case WIN_READ_NATIVE_MAX:
                if (IDE_DRIVE_IS_CDROM(ide)) {
                        goto abort_cmd;
                }
                if (!ide_drive_is_hdd(ide.drive)) {
                        goto abort_cmd;
                }
                {
                        uint32_t max_lba = (uint32_t) ide_hd_logical_sectors(ide.drive);
                        if (max_lba > 0) {
                                max_lba--;
                        }
                        IDE_R.sector = max_lba & 0xff;
                        IDE_R.cylinder = (max_lba >> 8) & 0xffff;
                        IDE_R.head = (max_lba >> 24) & 0x0f;
                }
                IDE_R.atastat = READY_STAT;
                ide_irq_raise();
                return;

        case WIN_READ:
                if (IDE_DRIVE_IS_CDROM(ide)) {
                        goto abort_cmd;
                }
                ide_activity_increment();
                addr = ide_get_sector() * 512;
                if (!ide_sector_byte_offset_valid(addr)) {
                        ide_media_error_idnf();
                        return;
                }
                fseeko64(ide.hdfile[ide.drive], addr, SEEK_SET);
                if (fread(ide.buffer, 1, 512, ide.hdfile[ide.drive]) != 512) {
                        ide_media_error_idnf();
                        return;
                }
                ide.pos=0;
                IDE_R.atastat = DRQ_READY_STAT;
                ide_irq_raise();
                return;

        case WIN_WRITE:
                if (IDE_DRIVE_IS_CDROM(ide)) {
                        goto abort_cmd;
                }
                ide_activity_increment();
                addr = ide_get_sector() * 512;
                if (!ide_sector_byte_offset_valid(addr)) {
                        ide_media_error_idnf();
                        return;
                }
                fseeko64(ide.hdfile[ide.drive], addr, SEEK_SET);
                if (fwrite(ide.buffer, 512, 1, ide.hdfile[ide.drive]) != 1) {
                        rpclog("IDE: sector write failed at offset %llu: %s\n",
                               (unsigned long long) addr, strerror(errno));
                }
                /* Hand the sector to the host now rather than leaving it in
                   stdio's buffer. The guest believes a sector is on the disc as
                   soon as this command completes, and if the emulator is killed
                   - which is how an emulator is usually stopped - anything still
                   buffered is lost. ADFS keeps its map and directories in the
                   same medium as the data, so a lost buffer is not one lost file
                   but a corrupt filesystem. This costs a write syscall per
                   sector, which is a fair price for not eating discs. It is not
                   fsync(): a host power failure can still lose the data, but a
                   killed process no longer can. */
                fflush(ide.hdfile[ide.drive]);
                ide_irq_raise();
                IDE_R.secount--;
                if (IDE_R.secount != 0) {
                        IDE_R.atastat = DRQ_READY_STAT;
                        ide.pos=0;
                        ide_next_sector();
                } else {
                        IDE_R.atastat = READY_STAT;
                }
                return;

        case WIN_VERIFY:
                if (IDE_DRIVE_IS_CDROM(ide)) {
                        goto abort_cmd;
                }
                addr = ide_get_sector() * 512;
                if (!ide_sector_byte_offset_valid(addr)) {
                        ide_media_error_idnf();
                        return;
                }
                fseeko64(ide.hdfile[ide.drive], addr, SEEK_SET);
                if (fread(ide.buffer, 1, 512, ide.hdfile[ide.drive]) != 512) {
                        ide_media_error_idnf();
                        return;
                }
                IDE_R.secount--;
                if (IDE_R.secount != 0) {
                        ide_next_sector();
                        IDE_R.atastat = BUSY_STAT;
                        idecallback = 200;
                        return;
                }
                ide.pos = 0;
                IDE_R.atastat = READY_STAT;
                ide_irq_raise();
                return;

        case WIN_FORMAT:
                if (IDE_DRIVE_IS_CDROM(ide)) {
                        goto abort_cmd;
                }
                addr = ide_get_sector() * 512;
                if (!ide_sector_byte_offset_valid(addr)) {
                        ide_media_error_idnf();
                        return;
                }
                fseeko64(ide.hdfile[ide.drive], addr, SEEK_SET);
                memset(ide.buffer, 0, 512);
                for (c=0;c<IDE_R.secount;c++)
                {
                        if (fwrite(ide.buffer, 512, 1, ide.hdfile[ide.drive]) != 1) {
                                rpclog("IDE: format write failed: %s\n",
                                       strerror(errno));
                                break;
                        }
                }
                /* As for WIN_WRITE above, but once for the whole run of sectors
                   rather than per sector: a format writes many in one command and
                   the guest is not told any of them are done until the end. */
                fflush(ide.hdfile[ide.drive]);
                IDE_R.atastat = READY_STAT;
                ide_irq_raise();
                return;

        case WIN_SPECIFY: /* Initialize Drive Parameters */
                if (IDE_DRIVE_IS_CDROM(ide)) {
                        goto abort_cmd;
                }
                ide.spt[ide.drive] = IDE_R.secount;
                ide.hpc[ide.drive] = IDE_R.head + 1;
                IDE_R.atastat = READY_STAT;
                ide_irq_raise();
                return;

        case WIN_PIDENTIFY: /* Identify Packet Device */
                if (IDE_DRIVE_IS_CDROM(ide)) {
                        ide_atapi_identify();
                        ide.pos=0;
                        IDE_R.error=0;
                        IDE_R.atastat = DRQ_READY_STAT;
                        ide_irq_raise();
                        return;
                }
                goto abort_cmd;

        case WIN_SETIDLE1: /* Idle */
                goto abort_cmd;

        case WIN_IDENTIFY: /* Identify Device */
                if (IDE_DRIVE_IS_CDROM(ide)) {
                        IDE_R.secount=1;
                        IDE_R.sector=1;
                        IDE_R.cylinder=0xEB14;
                        IDE_R.head=0;
                        goto abort_cmd;
                }
                if (!ide_drive_is_hdd(ide.drive)) {
                        goto abort_cmd;
                }
                ide_identify(ide.drive);
                ide.pos=0;
                IDE_R.atastat = DRQ_READY_STAT;
                ide_irq_raise();
                return;

        case WIN_PACKETCMD: /* ATAPI Packet */
//                rpclog("Packet callback! %i\n",ide.packetstatus);
                if (!ide.packetstatus)
                {
                        ide.pos=0;
                        IDE_R.error=(uint8_t)((IDE_R.secount&0xF8)|1);
                        IDE_R.atastat = DRQ_READY_STAT;
                        ide_irq_raise();
//                        rpclog("Preparing to recieve packet max DRQ count %04X\n",IDE_R.cylinder);
                }
                else if (ide.packetstatus==1)
                {
                        IDE_R.atastat = BUSY_STAT;
                        atapicommand();
//                        exit(-1);
                }
                else if (ide.packetstatus==2)
                {
                        IDE_R.atastat = READY_STAT;
                        IDE_R.secount = 3; /* Interrupt reason: CoD | IO, status phase */
                        ide_irq_raise();
                }
                else if (ide.packetstatus==3)
                {
                        const int alloc = atapi_allocation_length();

                        if (alloc >= 0 && ide.packlen > alloc) {
                                ide.packlen = alloc;
                                IDE_R.cylinder = (uint16_t) alloc;
                        }
                        if (ide.packlen == 0) {
                                /* Nothing wanted: straight to status */
                                IDE_R.atastat = READY_STAT;
                                IDE_R.secount = 3;
                                ide.packetstatus = 0xFF;
                                ide_irq_raise();
                                return;
                        }
                        IDE_R.atastat = DRQ_READY_STAT;
//                        rpclog("Recieve data packet!\n");
                        ide_irq_raise();
                        ide.packetstatus=0xFF;
                }
                else if (ide.packetstatus==4)
                {
                        IDE_R.atastat = DRQ_READY_STAT;
//                        rpclog("Send data packet!\n");
                        ide_irq_raise();
//                        ide.packetstatus=5;
                        ide.pos=2;
                }
                else if (ide.packetstatus==5)
                {
//                        rpclog("Packetstatus 5 !\n");
                        atapicommand();
                }
                else if (ide.packetstatus==6) /*READ CD callback*/
                {
                        IDE_R.atastat = DRQ_READY_STAT;
//                        rpclog("Recieve data packet 6!\n");
                        ide_irq_raise();
//                        ide.packetstatus=0xFF;
                }
                else if (ide.packetstatus==0x80) /*Error callback*/
                {
                        IDE_R.atastat = READY_STAT | ERR_STAT;
                        ide_irq_raise();
                }
                return;
        }

abort_cmd:
	IDE_R.atastat = READY_STAT | ERR_STAT;
	IDE_R.error = ABRT_ERR;
	ide_irq_raise();
}

/*ATAPI CD-ROM emulation
  Depends on driver files — cdrom-iso.c for ISO images and cdrom-ioctl.c
  for host drive access. There is an ATAPI interface defined in ide.h.
  There are a couple of bugs in the CD audio handling.
  */

/**
 * Fail the current packet command with CHECK CONDITION, sense ILLEGAL REQUEST.
 *
 * @param asc Additional Sense Code saying what was wrong
 */
static void atapi_illegal_request(uint8_t asc)
{
        IDE_R.atastat = READY_STAT | ERR_STAT;    /*CHECK CONDITION*/
        IDE_R.error = (SENSE_ILLEGAL_REQUEST << 4) | ABRT_ERR;
        if (ide.discchanged) {
                IDE_R.error |= MCR_ERR;
        }
        ide.discchanged=0;
        ide.sense_key = SENSE_ILLEGAL_REQUEST;
        ide.asc = asc;
        ide.packetstatus=0x80;
        idecallback=50;
}

static void atapi_notready(void)
{
        /*SENSE/ASC/ASCQ*/
        IDE_R.atastat = READY_STAT | ERR_STAT;    /*CHECK CONDITION*/
        if (ide.discchanged) {
                IDE_R.error = (SENSE_UNIT_ATTENTION << 4) | ABRT_ERR | MCR_ERR;
                ide.sense_key = SENSE_UNIT_ATTENTION;
                ide.asc = ASC_MEDIUM_MAY_HAVE_CHANGED;
        } else {
                IDE_R.error = (SENSE_NOT_READY << 4) | ABRT_ERR;
                ide.sense_key = SENSE_NOT_READY;
                ide.asc = ASC_MEDIUM_NOT_PRESENT;
        }
        ide.discchanged=0;
        ide.packetstatus=0x80;
        idecallback=50;
}

void atapi_discchanged(void)
{
        ide.discchanged=1;
}

/* The command packet being executed: the reply overwrites it in ide.buffer,
   but the allocation length is still needed when the data phase starts. */
static uint8_t atapi_cdb[12];

/**
 * The most data the host will accept for the current command, from the
 * allocation length in its packet; -1 for a command without one. A drive never
 * sends more than this - the host's buffer is that size, and a host that drains
 * the surplus in word reads can be left a fragment it was never written for.
 */
static int
atapi_allocation_length(void)
{
	switch (atapi_cdb[0]) {
	case GPCMD_REQUEST_SENSE:
	case GPCMD_INQUIRY:
		return atapi_cdb[4];
	case GPCMD_READ_SUBCHANNEL:
	case GPCMD_READ_TOC_PMA_ATIP:
	case GPCMD_READ_HEADER:
	case GPCMD_MODE_SENSE_10:
		return (atapi_cdb[7] << 8) | atapi_cdb[8];
	default:
		return -1;
	}
}

/**
 * Start a data read of 2048-byte blocks: the first block now, the rest one per
 * data phase through callreadcd().
 *
 * @param lba   First block
 * @param count Number of blocks
 */
static void
atapi_start_read(uint32_t lba, int count)
{
        ide.cdlen = count;
        ide.cdpos = (int) lba;
        atapi->readsector((uint8_t *) ide.buffer, ide.cdpos);

        ide.cdpos++;
        ide.cdlen--;
        if (ide.cdlen>=0) ide.packetstatus=6;
        else              ide.packetstatus=3;
        IDE_R.cylinder=2048;
        IDE_R.secount=2;
        ide.pos=0;
        idecallback=60;
        ide.packlen=2048;
}

static void atapicommand(void)
{
        uint8_t *idebufferb = (uint8_t *) ide.buffer;
        int c;
        int len;
        int msf;
        int pos=0;
        ide_activity_increment();
        memcpy(atapi_cdb, idebufferb, sizeof(atapi_cdb));
//        rpclog("New ATAPI command %02X\n",idebufferb[0]);
                msf=idebufferb[1]&2;

        switch (idebufferb[0])
        {
        case GPCMD_TEST_UNIT_READY:
                if (!atapi->ready()) { atapi_notready(); return; }
//                if (atapi->ready())
//                {
                        ide.packetstatus=2;
                        idecallback=50;
//                }
//                else
//                {
//                        rpclog("Medium not present!\n");
//                }
                break;

        case GPCMD_REQUEST_SENSE: /* Used by ROS 4+ */
                memset(idebufferb,0,512);
                idebufferb[0] = 0x70;          /* Current errors */
                idebufferb[2] = ide.sense_key;
                idebufferb[7] = 10;            /* Additional sense length */
                idebufferb[12] = ide.asc;      /* ASC */
                idebufferb[13] = 0;            /* ASCQ */
                ide.sense_key = SENSE_NONE;
                ide.asc = 0;
                ide.packetstatus=3;
                IDE_R.cylinder=18;
                IDE_R.secount=2;
                ide.pos=0;
                idecallback=60;
                ide.packlen=18;
                break;

        case GPCMD_SET_SPEED:
                ide.packetstatus=2;
                idecallback=50;
                break;

        case GPCMD_READ_TOC_PMA_ATIP:
                if (!atapi->ready()) { atapi_notready(); return; }
                if (idebufferb[9]>>7)
                {
                        rpclog("Bad read TOC format\n");
                        rpclog("Packet data :\n");
                        for (c=0;c<12;c++)
                            rpclog("%02X ",idebufferb[c]);
                        rpclog("\n");
                        fatal("IDE: bad read TOC format (unhandled ATAPI request)");
                }
                len=atapi->readtoc(idebufferb,idebufferb[6],msf);
  /*      rpclog("ATAPI buffer len %i\n",len);
        for (c=0;c<len;c++) rpclog("%02X ",idebufferb[c]);
        rpclog("\n");*/
        ide.packetstatus=3;
        IDE_R.cylinder=len;
        IDE_R.secount=2;
//        IDE_R.atastat = DRQ_READY_STAT;
        ide.pos=0;
                idecallback=60;
                ide.packlen=len;
//        rpclog("Sending packet\n");
        return;
        
                switch (idebufferb[6])
                {
                        case 0xAA: /*Start address of lead-out*/
                        break;
                }
                rpclog("Read bad track %02X in read TOC\n",idebufferb[6]);
                rpclog("Packet data :\n");
                for (c=0;c<12;c++)
                    rpclog("%02X\n",idebufferb[c]);
                fatal("IDE: unhandled track in READ TOC (see log)");
                
        case GPCMD_READ_CD:
                if (!atapi->ready()) { atapi_notready(); return; }
//                rpclog("Read CD : start LBA %02X%02X%02X%02X Length %02X%02X%02X Flags %02X\n",idebufferb[2],idebufferb[3],idebufferb[4],idebufferb[5],idebufferb[6],idebufferb[7],idebufferb[8],idebufferb[9]);
                if (idebufferb[9]!=0x10)
                {
                        rpclog("Bad flags bits %02X\n",idebufferb[9]);
                        fatal("IDE: unhandled READ CD flags (see log)");
                }
/*                if (idebufferb[6] || idebufferb[7] || (idebufferb[8]!=1))
                {
                        rpclog("More than 1 sector!\n");
                        fatal("IDE: unhandled READ HEADER in MSF mode");
                }*/
                atapi_start_read((idebufferb[2]<<24)|(idebufferb[3]<<16)|(idebufferb[4]<<8)|idebufferb[5],
                                 (idebufferb[6]<<16)|(idebufferb[7]<<8)|idebufferb[8]);
                return;

        case GPCMD_READ_10:
                if (!atapi->ready()) { atapi_notready(); return; }
                if (idebufferb[7] == 0 && idebufferb[8] == 0) {
                        ide.packetstatus=2; /* Nothing to transfer */
                        idecallback=50;
                        return;
                }
                atapi_start_read((idebufferb[2]<<24)|(idebufferb[3]<<16)|(idebufferb[4]<<8)|idebufferb[5],
                                 (idebufferb[7]<<8)|idebufferb[8]);
                return;

        case GPCMD_READ_CDVD_CAPACITY: {
                /* Last block and block size, from the lead-out in the TOC */
                uint8_t toc[512];
                uint32_t leadout = 0;
                const int toclen = atapi->readtoc(toc, 0, 0);

                if (!atapi->ready()) { atapi_notready(); return; }
                for (c = 4; c + 8 <= toclen; c += 8) {
                        if (toc[c + 2] == 0xaa) {
                                leadout = ((uint32_t) toc[c + 4] << 24) | ((uint32_t) toc[c + 5] << 16) |
                                          ((uint32_t) toc[c + 6] << 8) | toc[c + 7];
                        }
                }
                if (leadout == 0) {
                        atapi_notready();
                        return;
                }
                leadout--;
                idebufferb[0] = (uint8_t) (leadout >> 24);
                idebufferb[1] = (uint8_t) (leadout >> 16);
                idebufferb[2] = (uint8_t) (leadout >> 8);
                idebufferb[3] = (uint8_t) leadout;
                idebufferb[4] = 0; idebufferb[5] = 0;
                idebufferb[6] = 2048 >> 8; idebufferb[7] = 2048 & 0xff;
                ide.packetstatus=3;
                IDE_R.cylinder=8;
                IDE_R.secount=2;
                ide.pos=0;
                idecallback=60;
                ide.packlen=8;
                return;
        }

        case GPCMD_PREVENT_ALLOW_MEDIUM_REMOVAL:
                /* Nothing to lock: accept it */
                ide.packetstatus=2;
                idecallback=50;
                return;
                
        case GPCMD_READ_HEADER:
                if (!atapi->ready()) { atapi_notready(); return; }
                if (msf)
                {
                        rpclog("Read Header MSF!\n");
                        fatal("IDE: unhandled READ HEADER in MSF mode");
                }
                for (c=0;c<4;c++) idebufferb[c+4]=idebufferb[c+2];
                idebufferb[0]=1; /*2048 bytes user data*/
                idebufferb[1]=idebufferb[2]=idebufferb[3]=0;
                
                ide.packetstatus=3;
                IDE_R.cylinder=8;
                IDE_R.secount=2;
                ide.pos=0;
                idecallback=60;
                ide.packlen=8;
                return;
                
        case GPCMD_MODE_SENSE_10: {
                /* Page code only: bits 7:6 select current/changeable/
                   default/saved values, which this drive reports alike. */
                const uint8_t page = idebufferb[2] & 0x3f;

                if (!atapi->ready()) { atapi_notready(); return; }
                if (page != GPMODE_ALL_PAGES && page != GPMODE_AUDIO_CTL_PAGE &&
                    page != GPMODE_R_W_ERROR_PAGE && page != GPMODE_CDROM_PAGE &&
                    page != GPMODE_CAPABILITIES_PAGE)
                {
                        atapi_illegal_request(ASC_INVALID_FIELD_IN_CDB);
                        return;
                }
                memset(idebufferb, 0, 512);
                /*Set mode parameter header - bytes 0 & 1 are data length (filled out later),
                  byte 2 is media type*/
                idebufferb[2]=1; /*120mm data CD-ROM*/

                if (page == GPMODE_ALL_PAGES) {
                        len = ide_atapi_mode_sense(8);
                } else if (page == GPMODE_AUDIO_CTL_PAGE) {
                        len = ide_atapi_mode_sense_audio(8);
                } else {
                        /* One page: build them all after the header, then
                           keep only the one asked for */
                        const int end = (int) ide_atapi_mode_sense(8);
                        int p = 8;

                        while (p < end && (idebufferb[p] & 0x3f) != page) {
                                p += 2 + idebufferb[p + 1];
                        }
                        len = 2 + idebufferb[p + 1];
                        memmove(&idebufferb[8], &idebufferb[p], (size_t) len);
                        len += 8;
                }

                idebufferb[0]=len>>8;
                idebufferb[1]=len&255;
/*        rpclog("ATAPI buffer len %i\n",len);
        for (c=0;c<len;c++) rpclog("%02X ",idebufferb[c]);
        rpclog("\n");*/
        ide.packetstatus=3;
        IDE_R.cylinder=len;
        IDE_R.secount=2;
//        IDE_R.atastat = DRQ_READY_STAT;
        ide.pos=0;
                idecallback=60;
                ide.packlen=len;
//        rpclog("Sending packet\n");
        return;
        }

        case GPCMD_MODE_SELECT_10:
                if (!atapi->ready()) { atapi_notready(); return; }
                if (ide.packetstatus==5)
                {
                        IDE_R.atastat = 0;
//                        rpclog("Recieve data packet!\n");
                        ide_irq_raise();
                        ide.packetstatus=0xFF;
                        ide.pos=0;
                }
                else
                {
                        len=(idebufferb[7]<<8)|idebufferb[8];
                        ide.packetstatus=4;
                        IDE_R.cylinder=len;
                        IDE_R.secount=2;
                        ide.pos=0;
                        idecallback=6;
                        ide.packlen=len;
/*                        rpclog("Waiting for ARM to send packet %i\n",len);
                rpclog("Packet data :\n");
                for (c=0;c<12;c++)
                    rpclog("%02X ",idebufferb[c]);
                    rpclog("\n");*/
                }
                return;

        case GPCMD_PLAY_AUDIO_12:
                if (!atapi->ready()) { atapi_notready(); return; }
                /*This is apparently deprecated in the ATAPI spec, and apparently
                  has been since 1995 (!). Hence I'm having to guess most of it*/
                pos=(idebufferb[3]<<16)|(idebufferb[4]<<8)|idebufferb[5];
                len=(idebufferb[7]<<16)|(idebufferb[8]<<8)|idebufferb[9];
                atapi->playaudio(pos,len);
                ide.packetstatus=2;
                idecallback=50;
                break;

        case GPCMD_READ_SUBCHANNEL:
                if (!atapi->ready()) { atapi_notready(); return; }
                if (idebufferb[3]!=1)
                {
                        rpclog("Bad read subchannel!\n");
                        rpclog("Packet data :\n");
                        for (c=0;c<12;c++)
                            rpclog("%02X\n",idebufferb[c]);
                        arm_dump();
                        fatal("IDE: unhandled READ SUBCHANNEL format (see log)");
                }
                pos=0;
                idebufferb[pos++]=0;
                idebufferb[pos++]=0; /*Audio status*/
                idebufferb[pos++]=0; idebufferb[pos++]=0; /*Subchannel length*/
                idebufferb[pos++]=1; /*Format code*/
                idebufferb[1]=atapi->getcurrentsubchannel(&idebufferb[5],msf);
                len=11+5;
                ide.packetstatus=3;
                IDE_R.cylinder=len;
                IDE_R.secount=2;
                ide.pos=0;
                idecallback=60;
                ide.packlen=len;
                break;

        case GPCMD_START_STOP_UNIT:
                if (idebufferb[4]!=2 && idebufferb[4]!=3 && idebufferb[4])
                {
                        rpclog("Bad start/stop unit command\n");
                        rpclog("Packet data :\n");
                        for (c=0;c<12;c++)
                            rpclog("%02X\n",idebufferb[c]);
                        fatal("IDE: bad START/STOP UNIT command (see log)");
                }
                if (!idebufferb[4])        atapi->stop();
                else if (idebufferb[4]==2) atapi->eject();
                else                       atapi->load();
                ide.packetstatus=2;
                idecallback=50;
                break;
                
        case GPCMD_INQUIRY:
                idebufferb[0] = 5; /*CD-ROM*/
                idebufferb[1] = 0;
                idebufferb[2] = 0;
                idebufferb[3] = 0;
                idebufferb[4] = 31;
                idebufferb[5] = 0;
                idebufferb[6] = 0;
                idebufferb[7] = 0;
                ide_padstr8(idebufferb + 8, 8, "RPCEmu"); /* Vendor */
                ide_padstr8(idebufferb + 16, 16, "RPCEmuCD"); /* Product */
                ide_padstr8(idebufferb + 32, 4, "v1.0"); /* Revision */

                len=36;
                ide.packetstatus=3;
                IDE_R.cylinder=len;
                IDE_R.secount=2;
                ide.pos=0;
                idecallback=60;
                ide.packlen=len;
                break;
                
        case GPCMD_PAUSE_RESUME:
                if (!atapi->ready()) { atapi_notready(); return; }
                if (idebufferb[8]&1) atapi->resume();
                else                 atapi->pause();
                ide.packetstatus=2;
                idecallback=50;
                break;

        case GPCMD_SEEK:
                if (!atapi->ready()) { atapi_notready(); return; }
                pos=(idebufferb[3]<<16)|(idebufferb[4]<<8)|idebufferb[5];
                atapi->seek(pos);
                ide.packetstatus=2;
                idecallback=50;
                break;

        case GPCMD_SEND_DVD_STRUCTURE:
        default:
                IDE_R.atastat = READY_STAT | ERR_STAT;    /*CHECK CONDITION*/
                IDE_R.error = (SENSE_ILLEGAL_REQUEST << 4) | ABRT_ERR;
                if (ide.discchanged) {
                        IDE_R.error |= MCR_ERR;
                }
                ide.discchanged=0;
                ide.sense_key = SENSE_ILLEGAL_REQUEST;
                ide.asc = ASC_ILLEGAL_OPCODE;
                ide.packetstatus=0x80;
                idecallback=50;
                break;
                
/*                default:
                rpclog("Bad ATAPI command %02X\n",idebufferb[0]);
                rpclog("Packet data :\n");
                for (c=0;c<12;c++)
                    rpclog("%02X\n",idebufferb[c]);
                exit(-1);*/
        }
}

static void callreadcd(void)
{
        ide_irq_lower();
        if (ide.cdlen<=0)
        {
                ide.packetstatus=2;
                idecallback=20;
                return;
        }
//        rpclog("Continue readcd! %i blocks left\n",ide.cdlen);
        IDE_R.atastat = BUSY_STAT;
        
        atapi->readsector((uint8_t *) ide.buffer, ide.cdpos);

                ide.cdpos++;
                ide.cdlen--;
                ide.packetstatus=6;
                IDE_R.cylinder=2048;
                IDE_R.secount=2;
                ide.pos=0;
                idecallback=60;
                ide.packlen=2048;
}

/**
 * Write the IDE controller state to a suspend snapshot.
 *
 * The disc image file handles are not stored: resume re-opens the images
 * from the data directory, and every transfer seeks before accessing.
 * The sector buffer is stored so an in-flight transfer carries across.
 */
void
ide_savestate(FILE *f)
{
	int d;

	/* The selected drive first, then a register file for each: see
	   SNAPSHOT_VERSION_IDE_PER_DRIVE. */
	savestate_write_i32(f, ide.drive);
	for (d = 0; d < 2; d++) {
		savestate_write_u8(f, ide.regs[d].atastat);
		savestate_write_u8(f, ide.regs[d].error);
		savestate_write_i32(f, ide.regs[d].secount);
		savestate_write_i32(f, ide.regs[d].sector);
		savestate_write_i32(f, ide.regs[d].cylinder);
		savestate_write_i32(f, ide.regs[d].head);
		savestate_write_i32(f, ide.regs[d].cylprecomp);
	}
	savestate_write_u8(f, ide.command);
	savestate_write_u8(f, ide.fdisk);
	savestate_write_i32(f, ide.pos);
	savestate_write_i32(f, ide.packlen);
	for (d = 0; d < 2; d++) {
		savestate_write_i32(f, ide.spt[d]);
		savestate_write_i32(f, ide.hpc[d]);
		savestate_write_i32(f, ide.skip512[d]);
		savestate_write_i32(f, ide.lba_cmd[d]);
	}
	savestate_write_i32(f, ide.packetstatus);
	savestate_write_i32(f, ide.cdpos);
	savestate_write_i32(f, ide.cdlen);
	savestate_write_u8(f, ide.asc);
	savestate_write_i32(f, ide.discchanged);
	savestate_write_i32(f, ide.reset);
	savestate_write_rle(f, ide.buffer, sizeof(ide.buffer));

	savestate_write_i32(f, idecallback);
}

/**
 * Restore the IDE controller state from a suspend snapshot.
 */
void
ide_loadstate(FILE *f)
{
	int d;

	if (savestate_version_being_loaded() >= SNAPSHOT_VERSION_IDE_PER_DRIVE) {
		ide.drive = savestate_read_i32(f);
		for (d = 0; d < 2; d++) {
			ide.regs[d].atastat = savestate_read_u8(f);
			ide.regs[d].error = savestate_read_u8(f);
			ide.regs[d].secount = savestate_read_i32(f);
			ide.regs[d].sector = savestate_read_i32(f);
			ide.regs[d].cylinder = savestate_read_i32(f);
			ide.regs[d].head = savestate_read_i32(f);
			ide.regs[d].cylprecomp = savestate_read_i32(f);
		}
	} else {
		/* One shared set, in its original order with "drive" in the
		   middle of it. It described whichever drive was selected, so it
		   is restored there and the other drive is given the signature
		   it would have after a reset. */
		IDEDriveRegs shared;

		memset(&shared, 0, sizeof(shared));
		shared.atastat = savestate_read_u8(f);
		shared.error = savestate_read_u8(f);
		shared.secount = savestate_read_i32(f);
		shared.sector = savestate_read_i32(f);
		shared.cylinder = savestate_read_i32(f);
		shared.head = savestate_read_i32(f);
		ide.drive = savestate_read_i32(f);
		shared.cylprecomp = savestate_read_i32(f);

		if (ide.drive < 0 || ide.drive > 1) {
			ide.drive = 0;
		}
		ide_apply_post_reset_signature(1 - ide.drive);
		ide.regs[ide.drive] = shared;
	}
	ide.command = savestate_read_u8(f);
	ide.fdisk = savestate_read_u8(f);
	ide.pos = savestate_read_i32(f);
	ide.packlen = savestate_read_i32(f);
	for (d = 0; d < 2; d++) {
		ide.spt[d] = savestate_read_i32(f);
		ide.hpc[d] = savestate_read_i32(f);
		ide.skip512[d] = savestate_read_i32(f);
		ide.lba_cmd[d] = savestate_read_i32(f);
	}
	ide.packetstatus = savestate_read_i32(f);
	ide.cdpos = savestate_read_i32(f);
	ide.cdlen = savestate_read_i32(f);
	ide.asc = savestate_read_u8(f);
	ide.discchanged = savestate_read_i32(f);
	ide.reset = savestate_read_i32(f);
	savestate_read_rle(f, ide.buffer, sizeof(ide.buffer));

	idecallback = savestate_read_i32(f);
}
