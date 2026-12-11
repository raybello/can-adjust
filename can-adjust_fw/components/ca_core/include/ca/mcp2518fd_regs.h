/*
 * MCP2518FD register map (Microchip DS20006027). Addresses are SPI addresses.
 * Shared by the driver and by the register-level emulator.
 */
#pragma once

/* SPI instructions (upper 4 bits of the 16-bit command word) */
#define MCP_INS_RESET 0x0
#define MCP_INS_WRITE 0x2
#define MCP_INS_READ 0x3
#define MCP_INS_WRITE_CRC 0xA
#define MCP_INS_READ_CRC 0xB
#define MCP_INS_WRITE_SAFE 0xC

/* CAN FD controller module */
#define MCP_C1CON 0x000
#define MCP_C1NBTCFG 0x004
#define MCP_C1DBTCFG 0x008
#define MCP_C1TDC 0x00C
#define MCP_C1TBC 0x010
#define MCP_C1TSCON 0x014
#define MCP_C1VEC 0x018
#define MCP_C1INT 0x01C
#define MCP_C1RXIF 0x020
#define MCP_C1TXIF 0x024
#define MCP_C1RXOVIF 0x028
#define MCP_C1TXATIF 0x02C
#define MCP_C1TXREQ 0x030
#define MCP_C1TREC 0x034
#define MCP_C1BDIAG0 0x038
#define MCP_C1BDIAG1 0x03C
#define MCP_C1TEFCON 0x040
#define MCP_C1TEFSTA 0x044
#define MCP_C1TEFUA 0x048
#define MCP_C1TXQCON 0x050
#define MCP_C1TXQSTA 0x054
#define MCP_C1TXQUA 0x058
#define MCP_C1FIFOCON(n) (0x050 + 0x0C * (n)) /* n = 1..31 (n = 0 is TXQ) */
#define MCP_C1FIFOSTA(n) (0x054 + 0x0C * (n))
#define MCP_C1FIFOUA(n) (0x058 + 0x0C * (n))
#define MCP_C1FLTCON(k) (0x1D0 + 4 * (k)) /* k = 0..7, one byte per filter */
#define MCP_C1FLTOBJ(n) (0x1F0 + 8 * (n)) /* n = 0..31 */
#define MCP_C1MASK(n) (0x1F4 + 8 * (n))
#define MCP_CTRL_END 0x2F0

/* Message RAM */
#define MCP_RAM_START 0x400
#define MCP_RAM_SIZE 2048

/* MCP25xxFD-specific SFRs */
#define MCP_OSC 0xE00
#define MCP_IOCON 0xE04
#define MCP_CRC 0xE08
#define MCP_ECCCON 0xE0C
#define MCP_ECCSTAT 0xE10
#define MCP_DEVID 0xE14
#define MCP_SFR_START 0xE00
#define MCP_SFR_END 0xE18

/* C1CON */
#define MCP_CON_ISOCRCEN (1u << 5)
#define MCP_CON_PXEDIS (1u << 6)
#define MCP_CON_BUSY (1u << 11)
#define MCP_CON_BRSDIS (1u << 12)
#define MCP_CON_RTXAT (1u << 16)
#define MCP_CON_ESIGM (1u << 17)
#define MCP_CON_SERR2LOM (1u << 18)
#define MCP_CON_STEF (1u << 19)
#define MCP_CON_TXQEN (1u << 20)
#define MCP_CON_OPMOD_SHIFT 21
#define MCP_CON_REQOP_SHIFT 24
#define MCP_CON_ABAT (1u << 27)
#define MCP_CON_RESET 0x04980760u

enum {
    MCP_MODE_NORMAL_FD = 0,
    MCP_MODE_SLEEP = 1,
    MCP_MODE_INT_LOOPBACK = 2,
    MCP_MODE_LISTEN_ONLY = 3,
    MCP_MODE_CONFIG = 4,
    MCP_MODE_EXT_LOOPBACK = 5,
    MCP_MODE_NORMAL_20 = 6,
    MCP_MODE_RESTRICTED = 7,
};

/* NBTCFG: BRP[31:24] TSEG1[23:16] TSEG2[14:8] SJW[6:0]; DBTCFG: BRP[31:24] TSEG1[20:16] TSEG2[11:8] SJW[3:0] */
#define MCP_NBTCFG(brp, ts1, ts2, sjw) \
    (((uint32_t)(brp) << 24) | ((uint32_t)(ts1) << 16) | ((uint32_t)(ts2) << 8) | (uint32_t)(sjw))
#define MCP_DBTCFG(brp, ts1, ts2, sjw) \
    (((uint32_t)(brp) << 24) | ((uint32_t)((ts1)&0x1F) << 16) | ((uint32_t)((ts2)&0xF) << 8) | (uint32_t)((sjw)&0xF))
/* TDC */
#define MCP_TDC_TDCO_SHIFT 8
#define MCP_TDC_MODE_SHIFT 16
#define MCP_TDC_MODE_AUTO 2u
#define MCP_TDC_EDGFLTEN (1u << 25)
/* TSCON */
#define MCP_TSCON_TBCEN (1u << 16)

/* C1INT flags (low half) / enables (high half) */
#define MCP_INT_TXIF (1u << 0)
#define MCP_INT_RXIF (1u << 1)
#define MCP_INT_TBCIF (1u << 2)
#define MCP_INT_MODIF (1u << 3)
#define MCP_INT_TEFIF (1u << 4)
#define MCP_INT_ECCIF (1u << 8)
#define MCP_INT_SPICRCIF (1u << 9)
#define MCP_INT_TXATIF (1u << 10)
#define MCP_INT_RXOVIF (1u << 11)
#define MCP_INT_SERRIF (1u << 12)
#define MCP_INT_CERRIF (1u << 13)
#define MCP_INT_WAKIF (1u << 14)
#define MCP_INT_IVMIF (1u << 15)
#define MCP_INT_IE_SHIFT 16
/* flags cleared by writing 0 (others are read-only summaries) */
#define MCP_INT_CLEARABLE (MCP_INT_TBCIF | MCP_INT_MODIF | MCP_INT_SERRIF | MCP_INT_CERRIF | MCP_INT_WAKIF | MCP_INT_IVMIF)

/* C1TREC */
#define MCP_TREC_EWARN (1u << 16)
#define MCP_TREC_RXWARN (1u << 17)
#define MCP_TREC_TXWARN (1u << 18)
#define MCP_TREC_RXBP (1u << 19)
#define MCP_TREC_TXBP (1u << 20)
#define MCP_TREC_TXBO (1u << 21)

/* FIFOCON / TXQCON / TEFCON */
#define MCP_FIFO_TFNRFNIE (1u << 0)
#define MCP_FIFO_TFHRFHIE (1u << 1)
#define MCP_FIFO_TFERFFIE (1u << 2)
#define MCP_FIFO_RXOVIE (1u << 3)
#define MCP_FIFO_TXATIE (1u << 4)
#define MCP_FIFO_RXTSEN (1u << 5) /* TEFCON: TEFTSEN */
#define MCP_FIFO_RTREN (1u << 6)
#define MCP_FIFO_TXEN (1u << 7)
#define MCP_FIFO_UINC (1u << 8)
#define MCP_FIFO_TXREQ (1u << 9)
#define MCP_FIFO_FRESET (1u << 10)
#define MCP_FIFO_TXPRI_SHIFT 16
#define MCP_FIFO_TXAT_SHIFT 21
#define MCP_FIFO_FSIZE_SHIFT 24
#define MCP_FIFO_PLSIZE_SHIFT 29
/* FIFOSTA / TXQSTA / TEFSTA */
#define MCP_STA_TFNRFNIF (1u << 0) /* TX: not full; RX: not empty; TEF: not empty */
#define MCP_STA_TFHRFHIF (1u << 1)
#define MCP_STA_TFERFFIF (1u << 2) /* TX: empty; RX: full; TEF: full */
#define MCP_STA_RXOVIF (1u << 3)
#define MCP_STA_TXATIF (1u << 4)
#define MCP_STA_TXERR (1u << 5)
#define MCP_STA_TXLARB (1u << 6)
#define MCP_STA_TXABT (1u << 7)
#define MCP_STA_FIFOCI_SHIFT 8

/* Filters */
#define MCP_FLT_EN 0x80u
#define MCP_FLTOBJ_EXIDE (1u << 30)
#define MCP_MASK_MIDE (1u << 30)

/* OSC */
#define MCP_OSC_PLLEN (1u << 0)
#define MCP_OSC_OSCDIS (1u << 2)
#define MCP_OSC_PLLRDY (1u << 8)
#define MCP_OSC_OSCRDY (1u << 10)
#define MCP_OSC_SCLKRDY (1u << 12)
/* IOCON */
#define MCP_IOCON_TRIS0 (1u << 0)
#define MCP_IOCON_TRIS1 (1u << 1)
#define MCP_IOCON_XSTBYEN (1u << 6)
#define MCP_IOCON_PM0 (1u << 24)
#define MCP_IOCON_PM1 (1u << 25)
#define MCP_IOCON_TXCANOD (1u << 28)
#define MCP_IOCON_INTOD (1u << 30)
/* CRC */
#define MCP_CRC_CRCERRIF (1u << 16)
#define MCP_CRC_FERRIF (1u << 17)
/* ECC */
#define MCP_ECCCON_ECCEN (1u << 0)
#define MCP_ECCSTAT_SECIF (1u << 1)
#define MCP_ECCSTAT_DEDIF (1u << 2)
#define MCP_ECCSTAT_ERRADDR_SHIFT 16

/* Message object header fields */
#define MCP_OBJ_ID_SID_MASK 0x7FFu
#define MCP_OBJ_ID_EID_SHIFT 11
#define MCP_OBJ_FLG_IDE (1u << 4)
#define MCP_OBJ_FLG_RTR (1u << 5)
#define MCP_OBJ_FLG_BRS (1u << 6)
#define MCP_OBJ_FLG_FDF (1u << 7)
#define MCP_OBJ_FLG_ESI (1u << 8)
#define MCP_OBJ_TX_SEQ_SHIFT 9
#define MCP_OBJ_RX_FILHIT_SHIFT 11

/* PLSIZE encoding */
static inline unsigned mcp_plsize_bytes(unsigned pl) {
    static const unsigned char k[8] = {8, 12, 16, 20, 24, 32, 48, 64};
    return k[pl & 7];
}
