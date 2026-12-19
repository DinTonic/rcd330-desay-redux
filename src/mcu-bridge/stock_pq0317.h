/* SPDX-License-Identifier: GPL-3.0-or-later */
/* stock_pq0317.h: what the extension uses of the stock SW0317 (PQ, md5 2167757e...) MCU app.
   Every address comes from reading the stock app and was seen working in tools/radio-bin/mcu_emu.py. */
#ifndef STOCK_PQ0317_H
#define STOCK_PQ0317_H
#include <stdint.h>

/* functions (Thumb bit set) */
#define STOCK_SOC_SEND      0x0042E9E9u  /* int send(int x, int cmd, int n, const void *data): to the SoC, channel 1 (no ACK) */
#define STOCK_BAP_FRAME     0x004404D5u  /* void frame(uint8_t *entry): BAP frame layer, called by the RX consumer */
#define STOCK_BAP_CYCLE     0x0043F9B9u  /* void: BAP RX consumer, run every 10 ms by the BAP main (CAN task) */
#define STOCK_BAP_START     0x00440C7Du  /* void: starts the BAP stack (on the first 0x655 frame) */
#define STOCK_CMD7266_BODY  0x004208D9u  /* the 0x7266 handler after its 4-byte prologue (push {r4,lr}; mov r4,r0) */

/* tables */
#define STOCK_RX_IDS        ((const uint32_t *)0x0044F3C8u)  /* 34 words: standard id << 18 */
#define STOCK_RX_HANDLES    ((const uint16_t *)0x0044F450u)  /* 34 halfwords: RX index -> handle */
#define STOCK_RX_COUNT      34
#define STOCK_RX_BUFFERS    ((uint8_t *const *)0x0044F4B8u)  /* per handle: the frame's RAM copy (signal frames only) */

/* Receive: 0x409bf2 loads precopy[handle] (table 0x44F540, one word per handle) and calls it with r0 = the receive
   record: [0] channel, [4] -> descriptor (byte 6, low nibble: DLC), [8] -> data, [12] u16 handle. A precopy that
   returns 0 (the BAP one does) stops there: the frame is not copied into its buffer. */
#define STOCK_PRECOPY_TABLE 0x0044F540u
#define STOCK_PRECOPY_BAP   0x0040907Du  /* -> 0x41e98c: queue put, or another consumer for some handles */
/* Handles whose precopy is the BAP one but whose frames never reach the BAP queue or a buffer (seen in the
   emulator): the trip computer and 0x555. M2 hooks their table entries. */
#define STOCK_H_62D         5
#define STOCK_H_62B         6
#define STOCK_H_629         7
#define STOCK_H_555         14

/* RDS (the tuner task): the poll 0x434eac (called from 0x435ee8 only while the tuner state 0x20404F11 is playing and
   the RDS flag 0x20404F6C bit 3 is set) calls bl 0x42abb0 at 0x434ec0: read(buf) -> TEF668x FM Get_RDS_Data (module
   0x20, cmd 0x83, I2C 0x64), 6 bytes = status (u16 BE) + 32 raw RDS bits, MSB first; non-zero on success. The poll
   then feeds the 32 bits one by one to the MCU's own block decoder (0x434f7c). */
#define STOCK_RDS_READ      0x0042ABB1u
#define STOCK_RDS_SERVICE   0x00435EE9u  /* test harness only (TEST_RDS_PUMP) */
#define STOCK_TUNER_STATE   0x20404F11u  /* test harness only: 4 = playing */
#define STOCK_RDS_FLAGS     0x20404F6Cu  /* test harness only: bit 3 = RDS decoding on */

/* BAP RX queue: 9 entries of 11 bytes: [0] channel, [1] RX handle, [2..9] data, [10] length (always 8:
   the precopy path forces it, 0x41e9c8; the frame's real DLC is in r7 at the put call, 0x41e9ce) */
#define STOCK_BAPQ_BASE     0x2041A890u
#define STOCK_BAPQ_PUT_IDX  0x204060A9u  /* u8 write index */
#define STOCK_BAPQ_SLOTS    9
#define STOCK_BAPQ_PUT      0x00447EC1u  /* void put(chan, handle, data, len) */
/* router command record: [2] u16 command, [4] length + 1, [8] u8 *data */

/* hardware */
#define MCAN0               0x40030000u
#define MCAN_TXBRP          0xCCu
#define MCAN_TXBAR          0xD0u
/* The extension's RAM. 0x204010C0-0x20404000 is unused (no references, untouched in emulation). */
#define EXT_RDS_ADDR        0x20403B00u  /* 256 bytes: M3's RDS state (independent of BAP starts) */
#define EXT_CAR_ADDR        0x20403C00u  /* 512 bytes: M2's car-frame state (subscriptions, hook slots) */
#define EXT_STATE_ADDR      0x20403E00u  /* 256 bytes */
#define EXT_DLC_ADDR        0x20403F00u  /* 16 bytes: the real DLC per BAP queue slot, written by ext_put_entry */
#define EXT_TXBUF_ADDR      0x20403FF0u  /* MCAN0 TX buffer 1, once the TX buffers move to 0x20403FE0 */
#endif
