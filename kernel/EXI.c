/*

Nintendont (Kernel) - Playing Gamecubes in Wii mode on a Wii U

Copyright (C) 2013  crediar

This program is free software; you can redistribute it and/or
modify it under the terms of the GNU General Public License
as published by the Free Software Foundation version 2.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with this program; if not, write to the Free Software
Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301, USA.

*/

#include "global.h"
#include "EXI.h"
#include "DI.h"
#include "GCNCard.h"
#include "common.h"
#include "vsprintf.h"
#include "alloc.h"
#include "Patch.h"
#include "Config.h"
#include "debug.h"
#include "SRAM.h"

#include "ff_utf8.h"

#define EXI_IRQ_INSTANT		0		// as soon as possible
#define EXI_IRQ_DEFAULT		1900	// about 1000 times a second
#define EXI_IRQ_SLOW		3800	// about 500 times a second

static u32 CurrentTiming = EXI_IRQ_DEFAULT;

extern vu32 useipl;
static bool exi_inited = false;

// EXI device selection. (per channel)
// idx 3 provided to prevent overflows.
static u8 EXIDeviceSelect[4] = {0, 0, 0, 0};

// Current EXI command. (per channel)
// idx 3 provided to prevent overflows.
static u8 EXICommand[4] = {0, 0, 0, 0};

// IRQ causes. (per channel)
// idx 3 is provided to prevent overflows.
static u32 IRQ_Cause[4] = {0, 0, 0, 0};

static u32 SRAMWriteCount = 0;
static u8 *const FontBuf = (u8*)(0x13100000);
static u32 IPLReadOffset;
bool EXI_IRQ = false;
static u32 IRQ_Timer = 0;

// EXI devices.
// Low 2 bits: Device number. (0-2)
// High 2 bits: Channel number. (0-2)
// Reference: http://hitmen.c02.at/files/yagcd/yagcd/chap10.html
#define EXI_DEVICE_NUMBER(chn, dev) (((chn)<<2)|((dev)&0x3))
enum EXIDevice
{
	EXI_DEV_NONE			= -1,
	EXI_DEV_MEMCARD_A		= EXI_DEVICE_NUMBER(0, 0),
	EXI_DEV_MASK_ROM_RTC_SRAM_UART	= EXI_DEVICE_NUMBER(0, 1),
	EXI_DEV_SP1			= EXI_DEVICE_NUMBER(0, 2),
	EXI_DEV_ETH			= EXI_DEV_SP1,
	EXI_DEV_BASEBOARD		= EXI_DEV_SP1,
	EXI_DEV_MEMCARD_B		= EXI_DEVICE_NUMBER(1, 0),
	EXI_DEV_AD16			= EXI_DEVICE_NUMBER(2, 0),
};

// EXI commands.
enum EXICommands
{
	MEM_READ_ID		= 1,
	MEM_READ_ID_NINTENDO,
	MEM_READ_STATUS,
	MEM_BLOCK_READ,
	MEM_BLOCK_WRITE,
	MEM_BLOCK_ERASE,
	MEM_FORMAT,

	AMBB_BACKUP_OFFSET,
	AMBB_BACKUP_READ,
	AMBB_BACKUP_WRITE,
  
	AMBB_UNKNOWN,				// 
	AMBB_ISR_READ,			// 0x82
	AMBB_IMR_READ,			// 0x86
	AMBB_IMR_WRITE,			// 0x87
	AMBB_LANCNT_WRITE,	// 0xFF

	RTC_READ,
	SRAM_READ,
	UART_READ,

	SRAM_WRITE,

	IPL_READ_FONT,
};

extern vu32 TRIGame;
static u32 TRIBackupOffset= 0;
static u32 EXI2IRQ			= 0;
static u32 EXI2IRQStatus	= 0;

static u8 *ambbBackupMem;

/* Memory card hot swapping. Each slot is either on its real card (the game's own EXI routines
   drive the channel) or on its virtual card (emulated); EXI channel 2 is always emulated.
   A switch looks to the game like a card being swapped on a GameCube:
   - The slot's virtual card is hidden and the game gets a virtual "card removed" (EXT)
     interrupt, so it lets go of the card it had mounted (a real card coming out also raises
     the real card's own EXT interrupt; the virtual one covers a game that missed it).
   - A moment later the slot shows its new card, which the game finds as a newly inserted card:
     the virtual card is shown again, or the slot goes to the real card.
   A switch to the real card waits until the card has been in for a while and the virtual card
   is idle; a switch back waits until the slot has been empty for a while and the game's
   routines have left the channel. */

// The hardware EXI registers of channel 0 and 1, as the ARM sees them.
#define EXI_HW_CSR(chan)	(0x0D806800 + (chan) * 0x14)	// parameter (status) register
#define EXI_HW_CR(chan)		(0x0D80680C + (chan) * 0x14)	// control register
#define EXI_CSR_EXT		0x1000	// a device is connected
#define EXI_CSR_CS		0x0380	// a device is selected
#define EXI_CSR_CLK		0x0070
#define EXI_CSR_ACK		0x080A	// EXTINT, TCINT and EXIINT (write 1 to clear)
#define EXI_STATUS_EXT		0x0800	// the EXT interrupt bit in a (virtual) status word

#define HOTSWAP_MS(ms)		((ms) * 1898)	// HW_TIMER ticks
#define HOTSWAP_POLL		HOTSWAP_MS(10)
#define HOTSWAP_SETTLE		HOTSWAP_MS(500)	// a card must be in (or out) this long
#define HOTSWAP_IDLE		HOTSWAP_MS(100)	// no virtual card command for this long
#define HOTSWAP_EXT_WINDOW	HOTSWAP_MS(300)	// time for the game to take the EXT interrupt

typedef struct _HotSwapSlot {
	bool changed;		// the real card's presence differs from the slot's card since changedAt
	u32 changedAt;
	bool switching;		// switching since switchAt, to the real card (toReal) or the virtual one
	bool toReal;
	u32 switchAt;
} HotSwapSlot;

static HotSwapSlot HotSwap[2];
static u32 HotSwapWord = 0;	// EXI_HOTSWAP
static bool HotSwapStarted = false;
static bool HotSwapLocked = false;
static bool HotSwapPaused = false;	// the memory card menu is open (the game is frozen)
static u32 HotSwapPollAt = 0;
static u32 ExtPending = 0;	// virtual EXT interrupts to deliver, a bit per slot
static u32 LastCommand[3] = {0, 0, 0};	// HW_TIMER of each channel's last emulated command
static u32 LastInterrupt = 0;	// HW_TIMER of the last virtual EXI interrupt

bool EXIHybridEnabled(void)
{
	return NIN_CFG_CARD_HOTSWAP_ACTIVE(ncfg->Config, IsWiiU(), TRIGame);
}

u32 EXIHotSwapInitial(void)
{
	u32 real = 0;
	if (ConfigGetConfig(NIN_CFG_HYBRID_EXI_A))
		real |= EXI_HOTSWAP_REAL(0);
	if (ConfigGetConfig(NIN_CFG_HYBRID_EXI))
		real |= EXI_HOTSWAP_REAL(1);
	return real;
}

static void HotSwapPublish(void)
{
	write32(EXI_HOTSWAP, HotSwapWord);
	sync_after_write((void*)EXI_HOTSWAP, 0x20);
}

void EXIHotSwapReady(void)
{
	if (!HotSwapStarted && !HotSwapLocked)
		dbgprintf("EXI: Memory card hot swapping is on.\r\n");
	HotSwapStarted = true;
}

void EXIHotSwapLock(void)
{
	if (!HotSwapLocked)
		dbgprintf("EXI: Memory card hot swapping is off for this game.\r\n");
	HotSwapLocked = true;
}

/* A slot's virtual status word: 0x10 (Slot A) or 0x14 (Slot B). */
static void HotSwapClearStatus(int slot)
{
	sync_before_read((void*)0, 0x20);
	write32(0x10 + slot * 4, 0);
	sync_after_write((void*)0, 0x20);
}

/* Hide the slot's card and tell the game it came out; the slot is virtual (and hidden) until
   the switch ends. */
static void HotSwapBegin(int slot, bool toReal, u32 now)
{
	HotSwapSlot *const s = &HotSwap[slot];
	s->changed = false;
	s->switching = true;
	s->toReal = toReal;
	s->switchAt = now;
	if (HotSwapWord & EXI_HOTSWAP_REAL(slot))
	{
		// The slot leaves its real card (taken out, or shown as put back in after the memory
		// card menu wrote it): until the switch ends the game's interrupts for it are emulated.
		// Close the channel's hardware ones and clear any it raised (the card's own interrupt
		// after an erase or write), or one would stay pending with nothing to clear it and
		// the game would never leave its interrupt handler.
		write32(EXI_HW_CSR(slot), (read32(EXI_HW_CSR(slot)) & EXI_CSR_CLK) | EXI_CSR_ACK);
	}
	HotSwapWord = (HotSwapWord & ~EXI_HOTSWAP_REAL(slot)) | EXI_HOTSWAP_HIDDEN(slot);
	HotSwapPublish();
	ExtPending |= 1 << slot;
	EXIInterrupt();
	dbgprintf("EXI: Slot %c: the real memory card went %s.\r\n", 'A' + slot, toReal ? "in" : "out");
}

/* Show the slot's new card. */
static void HotSwapEnd(int slot)
{
	HotSwapSlot *const s = &HotSwap[slot];
	s->switching = false;
	ExtPending &= ~(1 << slot);
	// No stale EXT for the card the game is about to find.
	HotSwapClearStatus(slot);
	HotSwapWord &= ~EXI_HOTSWAP_HIDDEN(slot);
	if (s->toReal)
		HotSwapWord |= EXI_HOTSWAP_REAL(slot);
	HotSwapPublish();
	// The EXI interrupt flag stays set after an EXT (only the TC handler clears it): clear it
	// once no other virtual interrupt can be waiting.
	if (!EXI_IRQ && TimerDiffTicks(LastInterrupt) > HOTSWAP_MS(50))
	{
		write32(EXI_INT, 0);
		sync_after_write((void*)EXI_INT, 0x20);
	}
	dbgprintf("EXI: Slot %c: on the %s memory card.\r\n", 'A' + slot, s->toReal ? "real" : "virtual");
}

void EXIHotSwapUpdate(void)
{
	if (!HotSwapStarted || HotSwapLocked || HotSwapPaused || TimerDiffTicks(HotSwapPollAt) < HOTSWAP_POLL)
		return;
	const u32 now = read32(HW_TIMER);
	HotSwapPollAt = now;

	int slot;
	for (slot = 0; slot < 2; slot++)
	{
		HotSwapSlot *const s = &HotSwap[slot];
		const u32 csr = read32(EXI_HW_CSR(slot));
		const bool present = (csr & EXI_CSR_EXT) != 0;

		if (s->switching)
		{
			if (TimerDiffTicks(s->switchAt) >= HOTSWAP_EXT_WINDOW)
			{
				HotSwapEnd(slot);
				continue;
			}
			// Keep the EXT interrupt in front of the game: an EXI interrupt it took first
			// (a higher priority one) may have cleared the virtual interrupt flag.
			sync_before_read((void*)EXI_INT, 0x20);
			if (!EXI_IRQ && read32(EXI_INT) == 0)
				EXIInterrupt();
			continue;
		}

		const bool real = (HotSwapWord & EXI_HOTSWAP_REAL(slot)) != 0;
		if (present == real)
		{
			s->changed = false;
			continue;
		}
		if (!s->changed)
		{
			s->changed = true;
			s->changedAt = now;
			continue;
		}
		if (TimerDiffTicks(s->changedAt) < HOTSWAP_SETTLE || EXI_IRQ)
			continue;
		if (real)
		{
			// The real card came out: wait until the game's routines have left the channel
			// (no device selected, no transfer).
			if ((csr & EXI_CSR_CS) || (read32(EXI_HW_CR(slot)) & 1))
				continue;
		}
		else
		{
			// A real card went in: only between the game's commands to the virtual card.
			if (TimerDiffTicks(LastCommand[slot]) < HOTSWAP_IDLE)
				continue;
			sync_before_read((void*)EXI_BASE, 0x20);
			if (read32(EXI_CMD_0) != 0)
				continue;
		}
		HotSwapBegin(slot, !real, now);
	}
}

bool EXIHotSwapActive(void)
{
	return HotSwapStarted && !HotSwapLocked;
}

/* The memory card menu (CardTool.c) freezes the game: no switches meanwhile, and the ones it
   interrupted start their time again, so the game still gets to take their interrupts. */
void EXIHotSwapPause(bool pause)
{
	if (!pause && HotSwapPaused)
	{
		const u32 now = read32(HW_TIMER);
		int slot;
		for (slot = 0; slot < 2; slot++)
		{
			HotSwap[slot].changed = false;
			if (HotSwap[slot].switching)
				HotSwap[slot].switchAt = now;
		}
		HotSwapPollAt = now;
	}
	HotSwapPaused = pause;
}

/* A card was changed behind the game's back (the real one, or the virtual one): if the slot
   shows that card, show it as taken out and put back in, so the game reads it again. */
void EXIHotSwapRefresh(int slot, bool real)
{
	if (!EXIHotSwapActive() || HotSwapPaused || HotSwap[slot].switching ||
		((HotSwapWord & EXI_HOTSWAP_REAL(slot)) != 0) != real)
		return;
	HotSwapBegin(slot, real, read32(HW_TIMER));
}

void EXIInit(void)
{
	dbgprintf("EXIInit Start\r\n");

	//some important memory for triforce
	ambbBackupMem = malloca(0x10000, 0x40);
	memset32(ambbBackupMem, 0xFF, 0x10000);

	memset32((void*)EXI_BASE, 0, 0x20);
	sync_after_write((void*)EXI_BASE, 0x20);

	// Initialize SRAM.
	SRAM_Init();

	// Clear the "Slot B" configuration bit initially.
	ncfg->Config &= ~NIN_CFG_MC_SLOTB;

	// EXI has been initialized.
	exi_inited = true;

	// If memory card emulation is enabled, load the card images (also behind a real card:
	// with hot swapping, the slot returns to its virtual card when the real one comes out).
	if (ConfigGetConfig(NIN_CFG_MEMCARDEMU))
	{
		// Load Slot A.
		GCNCard_Load(0);

		// Load Slot B.
		if (TRIGame == 0)
			GCNCard_Load(1);

		if (EXIHybridEnabled())
		{
			HotSwapWord = EXIHotSwapInitial();
			dbgprintf("EXI: Hot swapping, real memory cards at the start: A %s, B %s.\r\n",
				(HotSwapWord & EXI_HOTSWAP_REAL(0)) ? "yes" : "no",
				(HotSwapWord & EXI_HOTSWAP_REAL(1)) ? "yes" : "no");
		}
	}
	HotSwapPublish();
}

extern vu32 TRIGame;

/**
 * Set EXI timings based on the game ID.
 * @param TitleID Game ID, rshifted by 8.
 * @param Region Region byte from Game ID.
 */
void EXISetTimings(u32 TitleID, u32 Region)
{
	//GC BIOS, Trifoce Game, X-Men Legends 2, Rainbow Six 3, SRS or Starfox Assault (NTSC-U)
	if(useipl || TRIGame != TRI_NONE || TitleID == 0x475832 || TitleID == 0x473633 ||
		TitleID == 0x474353 || (TitleID == 0x474637 && Region == REGION_ID_USA))
	{
		CurrentTiming = EXI_IRQ_INSTANT;
	}
	else if(TitleID == 0x474C4D) //Luigis Mansion (stabilize)
	{
		CurrentTiming = EXI_IRQ_SLOW;
	}
	else
	{
		CurrentTiming = EXI_IRQ_DEFAULT;
	}
#ifdef DEBUG_PATCH
	dbgprintf("Patch:Using a EXI Timing of %i\n", CurrentTiming);
#endif
}

bool EXICheckTimer(void)
{
	return TimerDiffTicks(IRQ_Timer) > CurrentTiming;
}
void EXIInterrupt(void)
{
	// A slot switching to its real card also reports the virtual card removed (EXT).
	write32( 0x10, IRQ_Cause[0] | ((ExtPending & 1) ? EXI_STATUS_EXT : 0) );
	write32( 0x14, IRQ_Cause[1] | ((ExtPending & 2) ? EXI_STATUS_EXT : 0) );
	write32( 0x18, IRQ_Cause[2] );
	LastInterrupt = read32(HW_TIMER);
	sync_after_write( (void*)0, 0x20 );
	write32( EXI_INT, 0x10 ); // EXI IRQ
	sync_after_write( (void*)EXI_INT, 0x20 );
	write32( HW_IPC_ARMCTRL, 8 ); //throw irq
	//dbgprintf("EXI Interrupt\r\n");
	EXI_IRQ = false;
	IRQ_Timer = 0;
	IRQ_Cause[0] = 0;
	IRQ_Cause[1] = 0;
	IRQ_Cause[2] = 0;
}

void EXIShutdown(void)
{
	if (TRIGame || !exi_inited)
	{
		// Triforce doesn't use the standard EXI CARD interface.
		return;
	}

//#ifdef DEBUG_EXI
	dbgprintf("EXI: Saving memory card(s)...");
//#endif
	GCNCard_Save();
//#ifdef DEBUG_EXI
	dbgprintf("Done!\r\n");
//#endif
	exi_inited = false;
}

/**
 * EXI device handler: Memory Card
 * @param slot Memory card slot. (0 == Slot A, 1 == Slot B)
 * @param Data Data buffer.
 * @param Length Length of data buffer.
 * @param Mode Read/Write mode.
 */
static void EXIDeviceMemoryCard(int slot, u8 *Data, u32 Length, u32 Mode)
{
	if (!GCNCard_IsEnabled(slot))
	{
		// Card is not enabled.
		return;
	}

	u32 EXIOK = 1;
	//u32 read, wrote;

	if( Mode == 1 )		// Write
	{
		switch( Length )
		{
			case 1:
			{
				if( EXICommand[slot] == MEM_BLOCK_READ || EXICommand[slot] == MEM_BLOCK_WRITE )
					break;

				switch( (u32)Data >> 24 )
				{
					case 0x00:
					{
						EXICommand[slot] = MEM_READ_ID_NINTENDO;
#ifdef DEBUG_EXI
						dbgprintf("EXI: Slot %c: CARDGetDeviceIDNintendo()\r\n", (slot+'A'));
#endif
					} break;
#ifdef DEBUG_EXI					
					case 0x89:
					{
						dbgprintf("EXI: Slot %c: CARDClearStatus()\r\n", (slot+'A'));
					} break;
#endif
				}
			} break;
			case 2:
			{
				switch( (u32)Data >> 16 )
				{
					case 0x0000:
					{
						EXICommand[slot] = MEM_READ_ID;
#ifdef DEBUG_EXI
						dbgprintf("EXI: Slot %c: CARDGetDeviceID()\r\n", (slot+'A'));
#endif
					} break;
					case 0x8300:	//
					{
						EXICommand[slot] = MEM_READ_STATUS;
#ifdef DEBUG_EXI
						dbgprintf("EXI: Slot %c: CARDReadStatus()\r\n", (slot+'A'));
#endif
					} break;
#ifdef DEBUG_EXI
					case 0x8101:
					{
						dbgprintf("EXI: Slot %c: CARDIRQEnable()\r\n", (slot+'A'));
					} break;
					case 0x8100:
					{
						dbgprintf("EXI: Slot %c: CARDIRQDisable()\r\n", (slot+'A'));
					} break;
#endif
				}
			} break;
			case 3:
			{
				switch( (u32)Data >> 24 )
				{
					case 0xF1:
					{
						GCNCard_SetBlockOffset_Erase(slot, (u32)Data);
#ifdef DEBUG_EXI
						dbgprintf("EXI: Slot %c: CARDErasePage(%08X)\r\n", (slot+'A'), GCNCard_GetBlockOffset(slot));
#endif
						// FIXME: ERASE command isn't implemented.
						EXICommand[slot] = MEM_BLOCK_ERASE;
						GCNCard_ClearWriteCount(slot);
						IRQ_Cause[slot] = 2;	// EXI IRQ
						EXIOK = 2;
					} break;
				}
			} break;
			case 4:
			{
				if( EXICommand[slot] == MEM_BLOCK_READ || EXICommand[slot] == MEM_BLOCK_WRITE )
					break;

				switch( (u32)Data >> 24 )
				{
					case 0xF1:
					{
						GCNCard_SetBlockOffset(slot, (u32)Data);
#ifdef DEBUG_EXI
						dbgprintf("EXI: Slot %c: CARDErasePage(%08X)\r\n", (slot+'A'), GCNCard_GetBlockOffset(slot));
#endif
						// FIXME: ERASE command isn't implemented.
						EXICommand[slot] = MEM_BLOCK_ERASE;
						GCNCard_ClearWriteCount(slot);
						IRQ_Cause[slot] = 2;	// EXI IRQ
						EXIOK = 2;
					} break;
					case 0xF2:
					{
						GCNCard_SetBlockOffset(slot, (u32)Data);
#ifdef DEBUG_EXI
						dbgprintf("EXI: Slot %c: CARDWritePage(%08X)\r\n", (slot+'A'), GCNCard_GetBlockOffset(slot));
#endif
						EXICommand[slot] = MEM_BLOCK_WRITE;
					} break;
					case 0x52:
					{
						GCNCard_SetBlockOffset(slot, (u32)Data);
#ifdef DEBUG_EXI
						dbgprintf("EXI: Slot %c: CARDReadPage(%08X)\r\n", (slot+'A'), GCNCard_GetBlockOffset(slot));
#endif

						EXICommand[slot] = MEM_BLOCK_READ;
					} break;
#ifdef DEBUG_EXI
					default:
					{
						dbgprintf("EXI: Slot %c: Unknown:%08x Line:%u\r\n", (slot+'A'), (u32)Data, __LINE__ );
					//	Shutdown();
					} break;
#endif
				}			
			} break;
			default:
			{
				switch( EXICommand[slot] )
				{
					case MEM_BLOCK_WRITE:
					{
						GCNCard_Write(slot, Data, Length);
						IRQ_Cause[slot] = 10;	// TC(8) & EXI(2) IRQ
						EXIOK = 2;
					} break;
				}
			} break;
		}

	} else {			// Read

		switch( EXICommand[slot] )
		{
			case MEM_READ_ID_NINTENDO:
			case MEM_READ_ID:
			{
				if( ConfigGetConfig(NIN_CFG_MEMCARDEMU) && (TRIGame == TRI_NONE) )
				{
					write32( EXI_CMD_1, GCNCard_GetCode(slot) );
				} else {
					write32( EXI_CMD_1, 0x00000000 ); //no memory card
				}
#ifdef DEBUG_EXI
				dbgprintf("EXI: Slot %c: CARDReadID(%X)\r\n", (slot+'A'), read32(EXI_CMD_1));
#endif
			} break;
			case MEM_READ_STATUS:
			{
				write32( EXI_CMD_1, 0x41 );	// Unlocked(0x40) and Ready(0x01)
#ifdef DEBUG_EXI
				dbgprintf("EXI: Slot %c: CARDReadStatus(%X)\r\n", (slot+'A'), read32(EXI_CMD_1));
#endif
			} break;
			case MEM_BLOCK_READ:
			{
				GCNCard_Read(slot, Data, Length);
				IRQ_Cause[slot] = 8;	// TC IRQ
				EXIOK = 2;
			} break;
		}
	}

	//dbgprintf("%08x %08x %08x %08x\r\n", (u32)Data >> 16, Mode, Length, EXICommand[slot]);
	write32( EXI_CMD_0, 0 ); //exit EXIDMA / EXIImm
	sync_after_write( (void*)EXI_BASE, 0x20 );

	if( EXIOK == 2 )
	{
		EXI_IRQ = true;
		IRQ_Timer = read32(HW_TIMER);
	}
}

static u32 EXIDevice_ROM_RTC_SRAM_UART(u8 *Data, u32 Length, u32 Mode)
{
	if( Mode == 1 )		// Write
	{
		switch( Length )
		{
			case 4:
			{
				if( EXICommand[0] == SRAM_WRITE )
				{
					*(u32*)(((u8*)&sram)+SRAMWriteCount) = (u32)Data;

					SRAMWriteCount += Length;

					break;
				}

				if( (u32)Data == 0x20000000 )
				{
					EXICommand[0] = RTC_READ;
#ifdef DEBUG_SRAM
					dbgprintf("EXI: RTCRead()\r\n");
#endif
					break;
				}

				if( (u32)Data == 0x20000100 )
				{
					EXICommand[0] = SRAM_READ;
#ifdef DEBUG_SRAM
					dbgprintf("EXI: SRAMRead()\r\n");
#endif
					break;
				}

				if( (u32)Data == 0x20010000 )
				{
					EXICommand[0] = UART_READ;
#ifdef DEBUG_SRAM
					dbgprintf("EXI: UARTRead()\r\n");
#endif
					break;
				}

				if( (u32)Data == 0xA0000100 || (u32)Data == 0xA0000600 )
				{
					EXICommand[0] = SRAM_WRITE;
					SRAMWriteCount = 0;
#ifdef DEBUG_SRAM
					dbgprintf("EXI: SRAMWrite()\r\n");
#endif
					break;
				}
				u32 PossibleIPLOffset = (u32)Data >> 6;
				if( PossibleIPLOffset >= IPL_ROM_FONT_SJIS && PossibleIPLOffset < IPL_ROM_END_OFFSET )
				{
					EXICommand[0] = IPL_READ_FONT;
#ifdef DEBUG_SRAM
					dbgprintf("EXI: IPLReadFont()\r\n");
#endif
					IPLReadOffset = PossibleIPLOffset;
					break;
				}

			} break;
		}

	} else {

		switch( EXICommand[0] )
		{
			case IPL_READ_FONT:
			{
//#ifdef DEBUG_SRAM
				dbgprintf("EXI: IPLRead( %p, %08X, %u), No ReadROM Patch?\r\n", Data, IPLReadOffset, Length );
//#endif
				EXIReadFontFile(Data, Length);
			} break;
			case RTC_READ:
			{
				Data = (u8*)P2C((u32)Data); //too small size so do it manually
#ifdef DEBUG_SRAM
				dbgprintf("EXI: RTCRead( %p, %u)\r\n", Data, Length );
#endif			//???
				sync_before_read_align32( Data, Length );
				memset( Data, 0, Length );
				sync_after_write_align32( Data, Length );
			} break;
			case SRAM_READ:
			{
#ifdef DEBUG_SRAM
				dbgprintf("EXI: SRAMRead(%p,%u)\r\n", Data, Length );
#endif
				memcpy( Data, &sram, Length );
				sync_after_write( Data, Length );
			} break;
			case UART_READ:
			{
				Data = (u8*)P2C((u32)Data); //too small size so do it manually
#ifdef DEBUG_SRAM
				dbgprintf("EXI: UARTRead( %p, %u)\r\n", Data, Length );
#endif			//???
				sync_before_read_align32( Data, Length );
				memset( Data, 0, Length );
				sync_after_write_align32( Data, Length );
			} break;
			default:
			{
				dbgprintf("EXI: Unknown:%08x Line:%u\r\n", (u32)Data, __LINE__ );
				Shutdown();
			} break;
		}
	}

	write32( EXI_CMD_0, 0 );
	sync_after_write( (void*)EXI_BASE, 0x20 );
	return 1;
}

u32 EXIDeviceSP1( u8 *Data, u32 Length, u32 Mode )
{
	u32 EXIOK = 0;

	if( Mode == 1 )		// Write
	{
		switch( Length )
		{
			/*
				0: command
			1-2: arg
			  3: checksum
			*/
			case 4:
			{
				// FIXME: Use CARD_ctx for Triforce?
				switch( (u32)Data >> 24 )
				{
					case 0x01:
					{
						TRIBackupOffset = ((u32)Data >> 8) & 0xFFFF;
						EXICommand[0] = AMBB_BACKUP_OFFSET;
					} break;
					case 0x02:
					{
						ambbBackupMem[TRIBackupOffset] = ((u32)Data >> 16) & 0xFF;
						EXICommand[0] = AMBB_BACKUP_WRITE;
					} break;
					case 0x03:
					{
						EXICommand[0] = AMBB_BACKUP_READ;
					} break;
					case 0x82:
					{
#ifdef DEBUG_GCAM
						dbgprintf("EXI:ISRRead()\n");
#endif
						EXICommand[0] = AMBB_ISR_READ;
					} break;
					case 0x83:
					{
#ifdef DEBUG_GCAM
						dbgprintf("EXI:0x83()\n");
#endif
						EXICommand[0] = AMBB_UNKNOWN;
					} break;
					case 0x86:
					{
#ifdef DEBUG_GCAM
						dbgprintf("EXI:IMRRead()\n");
#endif
						EXICommand[0] = AMBB_IMR_READ;
					} break;
					case 0x87:
					{
#ifdef DEBUG_GCAM
						dbgprintf("EXI:IMRWrite(%04X)\n", ((u32)Data >> 8) & 0xFFFF );
#endif
						EXICommand[0] = AMBB_IMR_WRITE;
					} break;
					case 0xFF:
					{
#ifdef DEBUG_GCAM
						dbgprintf("EXI:LANCNTWrite(%04X)\n", ((u32)Data >> 8) & 0xFFFF );
#endif
						if( (((u32)Data >> 8) & 0xFFFF) == 0x0201 )
						{
							EXI2IRQStatus = 0;

						} else if ((((u32)Data >> 8) & 0xFFFF) == 0 )
						{
							EXI2IRQ = 1;
							EXI2IRQStatus = 2;
						}
						EXICommand[0] = AMBB_LANCNT_WRITE;
					} break;
				}
			} break;
			case 2:
			{
				switch( (u32)Data >>16 )
				{
					case 0x0000:
					{
						EXICommand[0] = MEM_READ_ID;
					} break;
				}
			} break;
		}

	} else {
		switch(EXICommand[0])
		{
			/* 0x02 */
			case AMBB_BACKUP_WRITE:
			/* 0x01 */
			case AMBB_BACKUP_OFFSET:
			{
				write32( EXI_CMD_1, 0x01 );
			} break;
			/* 0x03 */
			case AMBB_BACKUP_READ:
			{
				write32( EXI_CMD_1, 0x0100 | ambbBackupMem[TRIBackupOffset] );
			} break;
			/* 0x87 */
			case AMBB_IMR_WRITE:
			/* 0x83 */
			case AMBB_UNKNOWN:
			{
				write32( EXI_CMD_1, 0x04 );
			} break;
			/* 0x82 */
			case AMBB_ISR_READ:
			{
				if( Length == 1 )
				{
					write32( EXI_CMD_1, 0x04 );
				} else {
					write32( EXI_CMD_1, EXI2IRQStatus );
					EXI2IRQ = 0;
				}
			} break;
			/* 0x86 */
			case AMBB_IMR_READ:
			{
				if( Length == 1 )
				{
					write32( EXI_CMD_1, 0x04 );
				} else {
					write32( EXI_CMD_1, 0x0000 );
				}
			} break;
			/* 0xFF */
			case AMBB_LANCNT_WRITE:
			{
				if( EXI2IRQ )
				{
					EXIOK = 2;
				}
				write32( EXI_CMD_1, 0x04 );
			} break;
			case MEM_READ_ID:
			{
				write32( EXI_CMD_1, EXI_DEVTYPE_BASEBOARD );
			} break;
		}
	}

	write32( EXI_CMD_0, 0 );
	sync_after_write((void*)EXI_BASE, 0x20);

	if( EXIOK == 2 )
	{
		//dbgprintf("EXI: Triforce IRQ\r\n");
		IRQ_Cause[0] = 8;
		IRQ_Cause[2] = 2;
		EXI_IRQ = true;
		IRQ_Timer = read32(HW_TIMER);
	}
	return 0;
}

void EXIUpdateRegistersNEW( void )
{
	if( EXI_IRQ == true ) //still working
		return;

	//u32 chn, dev, frq, ret, data, len, mode;
	u32 chn, dev, ret, data, len, mode;
	u8 *ptr;
	sync_before_read((void*)EXI_BASE, 0x20);
	u32 command = read32(EXI_CMD_0);

	if( command & 0xFF000000 )
	{
		switch( command >> 24 )
		{
			case 0x10:	// EXISelect
			{
				chn = command & 0xFF;
				dev = (command>>8) & 0xFF;
				//frq = (command>>16) & 0xFF;
				//dbgprintf("EXISelect( %u, %u, %u )\r\n", chn, dev, frq );

				ret = 0;
				if (chn <= 2 && dev <= 2)
				{
					// Valid channel/device number.
					EXIDeviceSelect[chn] = dev;

					// Check if this device is present.
					switch (EXI_DEVICE_NUMBER(chn, dev))
					{
						case EXI_DEV_MEMCARD_A:
							// Hidden while the slot switches to its real card.
							ret = !(HotSwapWord & EXI_HOTSWAP_HIDDEN(0));
							break;

						case EXI_DEV_MASK_ROM_RTC_SRAM_UART:
						case EXI_DEV_SP1:
							// Device is present.
							// TODO: SP1 only for Triforce?
							ret = 1;
							break;

#ifdef GCNCARD_ENABLE_SLOT_B
						case EXI_DEV_MEMCARD_B:
							ret = GCNCard_IsEnabled(1) && !(HotSwapWord & EXI_HOTSWAP_HIDDEN(1));
							break;
#endif /* GCNCARD_ENABLE_SLOT_B */

						case EXI_DEV_AD16:
						default:
							// Unsupported device.
							ret = 0;
							break;
					}

					EXICommand[chn] = 0;
				}

				if (chn <= 2)
					LastCommand[chn] = read32(HW_TIMER);
				write32( EXI_CMD_1, ret );
				write32( EXI_CMD_0, 0 );
				sync_after_write((void*)EXI_BASE, 0x20);
			} break;
			case 0x11:	// EXI_Imm( s32 nChn, void *pData, u32 nLen, u32 nMode, EXICallback tc_cb );
			{
				chn	= (command >> 20) & 0xF;
				data	= read32(EXI_CMD_1);
				len	= command& 0xFFFF;
				mode	= (command >> 16) & 0xF;

				if( len > 4 )
				{
					data = P2C(data);
				}
				if (chn <= 2)
					LastCommand[chn] = read32(HW_TIMER);
				
				//dbgprintf("EXIImm( %u, %p, %u, %u, Dev:%u EC:%u )\r\n", chn, data, len, mode, Device, EXICommand );
				switch (EXI_DEVICE_NUMBER(chn, EXIDeviceSelect[chn&3]))
				{
					case EXI_DEV_MEMCARD_A:
						EXIDeviceMemoryCard(0, (u8*)data, len, mode);
						break;

#ifdef GCNCARD_ENABLE_SLOT_B
					case EXI_DEV_MEMCARD_B:
						EXIDeviceMemoryCard(1, (u8*)data, len, mode);
						break;
#endif /* GCNCARD_ENABLE_SLOT_B */

					case EXI_DEV_MASK_ROM_RTC_SRAM_UART:
						EXIDevice_ROM_RTC_SRAM_UART( (u8*)data, len, mode );
						break;

					case EXI_DEV_SP1:
						EXIDeviceSP1( (u8*)data, len, mode );
						break;

					default:
#ifdef DEBUG_SRAM
						dbgprintf("EXI: EXIImm: Unhandled device: Ch%u, Dev%u\r\n", chn, EXIDeviceSelect[chn&3]);
#endif
						break;
				}

			} break;
			case 0x12:	// EXIDMA
			{
				chn	= (command >> 20) & 0xF;
				ptr	= (u8*)P2C(read32(EXI_CMD_1));
				len	= command& 0xFFFF;
				mode	= (command >> 16) & 0xF;
				if (chn <= 2)
					LastCommand[chn] = read32(HW_TIMER);
				
				//dbgprintf("EXIDMA( %u, %p, %u, %u )\r\n", chn, ptr, len, mode );
				switch (EXI_DEVICE_NUMBER(chn, EXIDeviceSelect[chn&3]))
				{
					case EXI_DEV_MEMCARD_A:
						EXIDeviceMemoryCard(0, ptr, len, mode);
						break;

#ifdef GCNCARD_ENABLE_SLOT_B
					case EXI_DEV_MEMCARD_B:
						EXIDeviceMemoryCard(1, ptr, len, mode);
						break;
#endif /* GCNCARD_ENABLE_SLOT_B */

					case EXI_DEV_MASK_ROM_RTC_SRAM_UART:
						EXIDevice_ROM_RTC_SRAM_UART( ptr, len, mode );
						break;

					case EXI_DEV_SP1:
#ifdef DEBUG_SRAM
						hexdump( ptr, len );
#endif
						EXIDeviceSP1( ptr, len, mode );
						break;

					default:
#ifdef DEBUG_SRAM
						dbgprintf("EXI: EXIDMA: Unhandled device: Ch%u, Dev%u\r\n", chn, EXIDeviceSelect[chn&3]);
#endif
						break;
				}

				if (chn <= 2)
					EXICommand[chn] = 0;

			} break;
			default:
			{
			} break;
		}
	}
}

// FontBuf starts at IPL_ROM_FONT_SJIS
void EXIReadFontFile(u8* Data, u32 Length)
{
	memcpy(Data, FontBuf + IPLReadOffset - IPL_ROM_FONT_SJIS, Length);
	sync_after_write(Data, Length);
}

//SegaBoot 3.11 with Free Play enabled
static const unsigned int sb311block[54] =
{
    0x41434255, 0x30303031, 0x007D0512, 0x01000000, 0x00000311, 0x53424C4B, 
    0x00000000, 0x63090400, 0x01010A01, 0x01010001, 0x01010101, 0x01010101, 
    0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000001, 
    0x00000000, 0x00000000, 0x00000000, 0x00000001, 0x00000000, 0x00000000, 
    0x00000000, 0x00000001, 0x00000000, 0x00000000, 0x00000000, 0x00000001, 
    0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 
    0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 
    0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x200E1AFF,
    0xFFFF0000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
};

extern u32 arcadeMode;
static bool TRIGameStarted = false;
//make sure ambbBackupMem is filled correctly
void EXIPrepareTRIGameStart()
{
	if(TRIGameStarted)
		return;
	dbgprintf("TRI:Setting up AMBB memory\r\n");
	memset32(ambbBackupMem, 0, 0x400);
	memcpy(ambbBackupMem, sb311block, sizeof(sb311block));
	memcpy(ambbBackupMem + 0x200, sb311block, sizeof(sb311block));
	if(arcadeMode)
	{	//standard coin settings instead of free play
		ambbBackupMem[0x00B] = 8; ambbBackupMem[0x022] = 1; ambbBackupMem[0x023] = 0;
		ambbBackupMem[0x20B] = 8; ambbBackupMem[0x222] = 1; ambbBackupMem[0x223] = 0;
	}
	memset32(ambbBackupMem + 0x400, 0xFF, 0x10000 - 0x400);
	TRIGameStarted = true;
}
