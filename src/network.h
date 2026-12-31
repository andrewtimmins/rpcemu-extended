/*
  RPCEmu - An Acorn system emulator

  Copyright (C) 2005-2010 Sarah Walker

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

#ifndef NETWORK_H
#define NETWORK_H

#include "rpcemu.h"
#include "podules.h"

#ifdef __cplusplus
extern "C" {
#endif /* __cplusplus */

/* RPCemu networking */

// r0: Reason code in r0
// r1: Pointer to buffer for any error string
// r2-r5: Reason code dependent
// Returns 0 in r0 on success, non 0 otherwise and error buffer filled in
void network_swi(uint32_t r0, uint32_t r1, uint32_t r2, uint32_t r3,
                 uint32_t r4, uint32_t r5, uint32_t *retr0, uint32_t *retr1);

void network_init(void);

/* The card's description chunk, as *Podules prints it. */
extern const char network_description[];
void network_reset(void);
void network_savestate(FILE *f);
void network_loadstate(FILE *f);

/* Functions shared between each platform, in network.c */
void network_irq_raise(void);
void network_irq_lower(void);

void memcpytohost(void *dest, uint32_t src, uint32_t len);
void memcpyfromhost(uint32_t dest, const void *source, uint32_t len);
void strcpyfromhost(uint32_t dest, const char *source);

int network_config_changed(NetworkType networktype);
int network_macaddress_parse(const char *macaddress, uint8_t hwaddr[6]);

/* Functions provided by each host platform's network code */

/* Structures and variables shared between each host platform's network code */
extern podule *network_poduleinfo;
extern unsigned char network_hwaddr[6];

/* A NIC emulated in the machine, with a MAC of its own: frames for that MAC
   (and every group frame) are handed to rx as they arrive, on the emulator
   thread, and network_device_tx() puts a complete frame on the wire. One
   device at a time. */
typedef void (*network_device_rx_fn)(void *opaque, const uint8_t *frame, size_t len);
void network_device_attach(const uint8_t mac[6], network_device_rx_fn rx, void *opaque);
void network_device_detach(void);
void network_device_tx(const uint8_t *frame, size_t len);
int network_device_frame_is_for_us(const uint8_t *frame, int len);

/// The subset of a RISC OS Mbuf that we're interested in
struct ro_mbuf_part {
	uint32_t	m_next;
	uint32_t	m_list;
	uint32_t	m_off;
	uint32_t	m_len;
	uint32_t	m_inioff;
	uint32_t	m_inilen;
};

struct rx_hdr {
    uint32_t rx_ptr;
    uint32_t rx_tag;
    uint8_t rx_src_addr[6];
    uint8_t _spad[2];
    uint8_t rx_dst_addr[6];
    uint8_t _dpad[2];
    uint32_t rx_frame_type;
    uint32_t rx_error_level;
    uint32_t rx_cksum;
};

#ifdef __cplusplus
} /* extern "C" */
#endif /* __cplusplus */

#endif /* NETWORK_H */
