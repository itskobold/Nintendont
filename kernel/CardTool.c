// Nintendont (kernel): the memory card menu's work. See common/include/CardMenu.h.
//
// The menu (PPC) sends a command; this runs it, a card sector per pass of the kernel's loop,
// and writes what happens to the menu's log. The real memory cards are driven straight
// through the EXI hardware: the game is frozen while the menu is open.
//
// The dumps go to <saves>/Card Dumps/ ("1:/WII SAVES/GameCube/Card Dumps/" with the saves on the USB
// drive): "Dump 0012 (2026-12-16 21.04) Slot A.raw" (and Slot B), raw card images. The newest
// 10 dumps are kept and listed in log.txt there.
//
// Up+L+R erases saves, one or all, from a real card or a virtual one (see "Erasing saves").
//
// A real card answers only once it is unlocked, which takes the DSP: the game (or the loader,
// for the cards in the slots at boot) does that. A card that is still locked is reported.

#include "CardTool.h"
#include "global.h"
#include "common.h"
#include "string.h"
#include "Config.h"
#include "EXI.h"
#include "SRAM.h"
#include "GCNCard.h"
#include "debug.h"
#include "vsprintf.h"
#include "ff_utf8.h"
#include "../common/include/CardMenu.h"
#include <stdarg.h>

extern const char *SavesDrive;

// The shared block, as the ARM sees it.
#define CTRL(off)	(0x13037000 + (off))

// ---- The EXI hardware (channel 0 is Slot A, 1 is Slot B; a card is device 0) --------------

#define EXI_HW(chan, reg)	(0x0D806800 + (chan) * 0x14 + (reg))
#define EXI_CSR		0x00
#define EXI_CR		0x0C
#define EXI_DATA	0x10
#define CSR_KEEP	0x2405	// the interrupt masks and ROMDIS
#define CSR_EXIINT	0x0002
#define CSR_TCINT	0x0008
#define CSR_CS		0x0380
#define CSR_EXT		0x1000	// a device is connected
#define SPEED_1MHZ	0
#define SPEED_16MHZ	4

#define TICKS_MS(ms)	((ms) * 1898)

#define SECTOR		0x2000	// every Nintendo card's erase unit (and a block)
#define PAGE		0x80	// the program unit

/* A short busy wait (udelay() goes through an IOS timer: far too slow here). HW_TIMER counts
   about every 0.53 microseconds. */
static void SpinTicks(u32 ticks)
{
	const u32 start = read32(HW_TIMER);
	while (read32(HW_TIMER) - start < ticks)
		;
}
#define SPIN_US(us)	SpinTicks(((us) * 1898 + 999) / 1000)

static u32 ExiSpeed = 0;	// of the device selected now

/* Start a transfer and wait for it. The ARM's write that starts it may not have reached the
   EXI block when the control register is read back (an early read shows the transfer done
   and the data register stale), so wait at least the transfer's time first: len bytes at
   (1 << ExiSpeed) MHz. */
static bool ExiTransfer(int chan, u32 cr, u32 len)
{
	write32(EXI_HW(chan, EXI_CR), cr);
	read32(EXI_HW(chan, EXI_CR));
	SPIN_US(((len * 8) >> ExiSpeed) + 1);
	const u32 start = read32(HW_TIMER);
	while (read32(EXI_HW(chan, EXI_CR)) & 1)
	{
		if (TimerDiffTicks(start) > TICKS_MS(20))
			return false;
	}
	return true;
}

static u32 TouchedSlots = 0;	// the channels the menu used since it opened

static void ExiSelect(int chan, u32 speed)
{
	TouchedSlots |= 1 << chan;
	ExiSpeed = speed;
	write32(EXI_HW(chan, EXI_CSR), (read32(EXI_HW(chan, EXI_CSR)) & CSR_KEEP) | (speed << 4) | 0x80);
	read32(EXI_HW(chan, EXI_CSR));
	SPIN_US(1);
}

static void ExiDeselect(int chan)
{
	write32(EXI_HW(chan, EXI_CSR), read32(EXI_HW(chan, EXI_CSR)) & CSR_KEEP);
}

// Clear the transfer and card interrupts this raised, so the game doesn't take them.
static void ExiAck(int chan)
{
	write32(EXI_HW(chan, EXI_CSR), (read32(EXI_HW(chan, EXI_CSR)) & CSR_KEEP) | CSR_EXIINT | CSR_TCINT);
}

static bool ExiWrite(int chan, u32 data, u32 len)
{
	write32(EXI_HW(chan, EXI_DATA), data);
	return ExiTransfer(chan, ((len - 1) << 4) | (1 << 2) | 1, len);
}

static bool ExiRead(int chan, u32 *data, u32 len)
{
	if (!ExiTransfer(chan, ((len - 1) << 4) | 1, len))
		return false;
	*data = read32(EXI_HW(chan, EXI_DATA));
	return true;
}

static bool SlotHasDevice(int chan)
{
	return (read32(EXI_HW(chan, EXI_CSR)) & CSR_EXT) != 0;
}

// ---- The memory card commands (libogc card.c) -----------------------------------------------

typedef struct _CardInfo {
	bool present;	// something is in the slot
	bool busy;	// the game was in the middle of a command
	bool card;	// a memory card this can read
	bool unlocked;
	u32 id;		// what the slot's device answered (for the log)
	u32 size;	// bytes
	u32 latency;	// dummy bytes before read data
} CardInfo;

static bool CardStatus(int chan, u8 *status)
{
	u32 v = 0;
	ExiSelect(chan, SPEED_16MHZ);
	const bool ok = ExiWrite(chan, 0x83000000, 2) && ExiRead(chan, &v, 1);
	ExiDeselect(chan);
	*status = v >> 24;
	return ok;
}

static void CardClearStatus(int chan)
{
	ExiSelect(chan, SPEED_16MHZ);
	ExiWrite(chan, 0x89000000, 1);
	ExiDeselect(chan);
}

static void CardProbe(int chan, CardInfo *ci)
{
	memset(ci, 0, sizeof(*ci));
	if (!SlotHasDevice(chan))
		return;
	ci->present = true;
	if ((read32(EXI_HW(chan, EXI_CSR)) & CSR_CS) || (read32(EXI_HW(chan, EXI_CR)) & 1))
	{
		ci->busy = true;
		return;
	}
	u32 id = 0xFFFFFFFF;
	ExiSelect(chan, SPEED_1MHZ);
	const bool ok = ExiWrite(chan, 0, 2) && ExiRead(chan, &id, 4);
	ExiDeselect(chan);
	ExiAck(chan);
	ci->id = ok ? id : 0xFFFFFFFF;
	if (!ok || (id & ~0xFFFF) || (id & 3))
		return;
	const u32 mbits = id & 0xFC;
	if (mbits != 4 && mbits != 8 && mbits != 16 && mbits != 32 && mbits != 64 && mbits != 128)
		return;
	if ((id >> 11) & 7)
		return;	// not 8 KB sectors
	ci->size = mbits << 17;
	ci->latency = 4 << ((id >> 8) & 7);
	u8 status;
	if (!CardStatus(chan, &status))
		return;
	ExiAck(chan);
	ci->card = true;
	ci->unlocked = (status & 0x40) != 0;
}

static u32 CardBlocks(u32 size)
{
	return size / SECTOR - 5;	// the five system blocks aren't the user's
}

static u32 CardAddrBytes(u32 cmd, u32 a)
{
	return (cmd << 24) | (((a >> 17) & 0x7F) << 16) | (((a >> 9) & 0xFF) << 8) | ((a >> 7) & 3);
}

static bool CardRead(int chan, const CardInfo *ci, u32 addr, u32 *buf, u32 len)
{
	u32 off, i;
	for (off = 0; off < len; off += 512)
	{
		const u32 a = addr + off;
		ExiSelect(chan, SPEED_16MHZ);
		bool ok = ExiWrite(chan, CardAddrBytes(0x52, a), 4) && ExiWrite(chan, (a & 0x7F) << 24, 1);
		for (i = 0; ok && i < ci->latency; i += 4)
			ok = ExiWrite(chan, 0, (ci->latency - i) < 4 ? (ci->latency - i) : 4);
		for (i = 0; ok && i < 128; i++)
			ok = ExiRead(chan, &buf[(off >> 2) + i], 4);
		ExiDeselect(chan);
		if (!ok)
			return false;
	}
	ExiAck(chan);
	return SlotHasDevice(chan);
}

static bool CardReadSector(int chan, const CardInfo *ci, u32 addr, u32 *buf)
{
	return CardRead(chan, ci, addr, buf, SECTOR);
}

// Wait for an erase or program to finish: the card reports busy (status bit 7) and raises its
// EXI interrupt when it's done. Fails on an erase or program error (bits 3 and 4).
static bool CardWaitReady(int chan)
{
	const u32 start = read32(HW_TIMER);
	bool sawBusy = false;
	while (1)
	{
		u8 status;
		if (!SlotHasDevice(chan) || !CardStatus(chan, &status))
			return false;
		const bool interrupt = (read32(EXI_HW(chan, EXI_CSR)) & CSR_EXIINT) != 0;
		if (status & 0x80)
			sawBusy = true;
		else if (sawBusy || interrupt || TimerDiffTicks(start) > TICKS_MS(20))
		{
			CardClearStatus(chan);
			ExiAck(chan);
			return (status & 0x18) == 0;
		}
		if (TimerDiffTicks(start) > TICKS_MS(2000))
			return false;
		SPIN_US(20);
	}
}

static bool CardEraseSector(int chan, u32 addr)
{
	ExiAck(chan);
	ExiSelect(chan, SPEED_16MHZ);
	const bool ok = ExiWrite(chan, CardAddrBytes(0xF1, addr) & 0xFFFFFF00, 3);
	ExiDeselect(chan);
	return ok && CardWaitReady(chan);
}

static bool CardProgramPage(int chan, u32 addr, const u32 *data)
{
	u32 i;
	ExiAck(chan);
	ExiSelect(chan, SPEED_16MHZ);
	bool ok = ExiWrite(chan, CardAddrBytes(0xF2, addr), 4) && ExiWrite(chan, (addr & 0x7F) << 24, 1);
	for (i = 0; ok && i < PAGE / 4; i++)
		ok = ExiWrite(chan, data[i], 4);
	ExiDeselect(chan);
	return ok && CardWaitReady(chan);
}

static u32 CheckBuf[SECTOR / 4] __attribute__((aligned(32)));

// Erase a sector, program it with data and read it back to check it.
static bool CardWriteSector(int chan, const CardInfo *ci, u32 addr, const u32 *data)
{
	bool ok = CardEraseSector(chan, addr);
	u32 page;
	for (page = 0; ok && page < SECTOR; page += PAGE)
		ok = CardProgramPage(chan, addr + page, &data[page / 4]);
	return ok && CardRead(chan, ci, addr, CheckBuf, SECTOR) && memcmp(data, CheckBuf, SECTOR) == 0;
}

// The card's checksum of len bytes (libogc card.c __card_checksum).
static void CardChecksum(const u16 *buf, u32 len, u16 *cs1, u16 *cs2)
{
	u32 i;
	u16 a = 0, b = 0;
	for (i = 0; i < len / 2; i++)
	{
		a += buf[i];
		b += buf[i] ^ 0xFFFF;
	}
	*cs1 = (a == 0xFFFF) ? 0 : a;
	*cs2 = (b == 0xFFFF) ? 0 : b;
}

// ---- The menu's log --------------------------------------------------------------------------

static u32 AckSeq = 0, Result = 0, LogSeq = 0;
static u32 LogUsed = 0;

static char *LogLine(u32 i)
{
	return (char*)CTRL(CARDMENU_OFF_LOG + i * CARDMENU_LOG_COLS);
}

static void PublishStatus(void)
{
	write32(CTRL(CARDMENU_OFF_ACKSEQ), AckSeq);
	write32(CTRL(CARDMENU_OFF_RESULT), Result);
	write32(CTRL(CARDMENU_OFF_LOGSEQ), LogSeq);
	sync_after_write((void*)CTRL(0x40), 0x20);
}

static void LogPublish(void)
{
	sync_after_write((void*)CTRL(CARDMENU_OFF_LOG), (CARDMENU_LOG_LINES * CARDMENU_LOG_COLS + 31) & ~31);
	LogSeq++;
	PublishStatus();
}

static void LogClear(void)
{
	memset((void*)CTRL(CARDMENU_OFF_LOG), 0, CARDMENU_LOG_LINES * CARDMENU_LOG_COLS);
	LogUsed = 0;
	LogPublish();
}

// A line to the log (scrolling); a leading '!' makes it stand out. replace: in place of the last.
static void LogV(bool replace, const char *fmt, va_list args)
{
	char text[128];
	_vsprintf(text, fmt, args);
	text[CARDMENU_LOG_COLS - 1] = 0;
	if (replace && LogUsed > 0)
		LogUsed--;
	else if (LogUsed == CARDMENU_LOG_LINES)
	{
		memcpy(LogLine(0), LogLine(1), (CARDMENU_LOG_LINES - 1) * CARDMENU_LOG_COLS);
		LogUsed--;
	}
	memset(LogLine(LogUsed), 0, CARDMENU_LOG_COLS);
	strcpy(LogLine(LogUsed), text);
	LogUsed++;
	LogPublish();
	dbgprintf("CardTool: %s\r\n", text);
}

static void Log(const char *fmt, ...)
{
	va_list args;
	va_start(args, fmt);
	LogV(false, fmt, args);
	va_end(args);
}

static void LogReplace(const char *fmt, ...)
{
	va_list args;
	va_start(args, fmt);
	LogV(true, fmt, args);
	va_end(args);
}

// ---- The dumps on the USB drive --------------------------------------------------------------

#define KEEP_DUMPS	10
#define MAX_DUMPS	32

typedef struct _DumpEntry {
	u32 num;
	u32 slots;	// a bit per slot
	u32 size[2];
	char date[20];	// "2026-12-16 21.04"
} DumpEntry;

static DumpEntry Dumps[MAX_DUMPS];
static u32 DumpCount, DumpMax;
static char DumpDir[64];
static char Path[192];
static FIL File;
static DIR Dir;
static FILINFO Info;

static void SetDumpDir(void)
{
	const char *cardDir = ConfigGetConfig(NIN_CFG_SAVES_USB) ? NIN_SAVES_USB_CARDS "/" : "/saves/";
	_sprintf(DumpDir, "%s%sCard Dumps", SavesDrive, cardDir);
}

static void DumpPath(u32 num, const char *date, int slot)
{
	_sprintf(Path, "%s/Dump %04u (%s) Slot %c.raw", DumpDir, num, date, 'A' + slot);
}

// "Dump 0012 (2026-12-16 21.04) Slot A.raw"
static bool ParseDumpName(const char *name, u32 *num, char *date, int *slot)
{
	u32 i, len = strlen(name);
	if (len < 26 || memcmp(name, "Dump ", 5) != 0 || name[9] != ' ' || name[10] != '(')
		return false;
	*num = 0;
	for (i = 5; i < 9; i++)
	{
		if (name[i] < '0' || name[i] > '9')
			return false;
		*num = *num * 10 + (name[i] - '0');
	}
	const char *tail = name + len - 12;	// ") Slot A.raw"
	if (memcmp(tail, ") Slot ", 7) != 0 || memcmp(tail + 8, ".raw", 4) != 0 ||
		(tail[7] != 'A' && tail[7] != 'B'))
		return false;
	*slot = tail[7] - 'A';
	const u32 dateLen = tail - (name + 11);
	if (dateLen == 0 || dateLen >= 20)
		return false;
	memcpy(date, name + 11, dateLen);
	date[dateLen] = 0;
	return true;
}

static void ScanDumps(void)
{
	DumpCount = 0;
	DumpMax = 0;
	if (f_opendir_char(&Dir, DumpDir) != FR_OK)
		return;
	while (f_readdir(&Dir, &Info) == FR_OK && Info.fname[0] != 0)
	{
		if (Info.fattrib & AM_DIR)
			continue;
		u32 num, i;
		int slot;
		char date[20];
		if (!ParseDumpName(wchar_to_char(Info.fname), &num, date, &slot))
			continue;
		if (num > DumpMax)
			DumpMax = num;
		for (i = 0; i < DumpCount; i++)
			if (Dumps[i].num == num)
				break;
		if (i == DumpCount)
		{
			if (DumpCount == MAX_DUMPS)
				continue;
			DumpCount++;
			memset(&Dumps[i], 0, sizeof(Dumps[i]));
			Dumps[i].num = num;
			strcpy(Dumps[i].date, date);
		}
		Dumps[i].slots |= 1 << slot;
		Dumps[i].size[slot] = (u32)Info.fsize;
	}
	f_closedir(&Dir);
}

// The newest dump holding the slot, or NULL.
static const DumpEntry *NewestDump(int slot)
{
	const DumpEntry *best = NULL;
	u32 i;
	for (i = 0; i < DumpCount; i++)
		if ((Dumps[i].slots & (1 << slot)) && (!best || Dumps[i].num > best->num))
			best = &Dumps[i];
	return best;
}

// Delete all but the newest KEEP_DUMPS dumps, then rewrite log.txt.
static void TidyDumps(void)
{
	u32 i, slot;
	ScanDumps();
	for (i = 0; i < DumpCount; i++)
	{
		if (Dumps[i].num + KEEP_DUMPS > DumpMax)
			continue;
		for (slot = 0; slot < 2; slot++)
			if (Dumps[i].slots & (1 << slot))
			{
				DumpPath(Dumps[i].num, Dumps[i].date, slot);
				f_unlink_char(Path);
			}
	}
	ScanDumps();

	_sprintf(Path, "%s/log.txt", DumpDir);
	if (f_open_char(&File, Path, FA_WRITE | FA_CREATE_ALWAYS) != FR_OK)
		return;
	char line[128];
	UINT wrote;
	const char *head = "Nintendont memory card dumps, newest first. The newest 10 are kept.\r\n"
		"Hold Start+Z in a game (or Start while it boots): X dumps the cards, Y writes the newest back.\r\n\r\n";
	f_write(&File, head, strlen(head), &wrote);
	u32 last = 0xFFFFFFFF;
	while (1)
	{
		// The next newest.
		const DumpEntry *d = NULL;
		for (i = 0; i < DumpCount; i++)
			if (Dumps[i].num < last && (!d || Dumps[i].num > d->num))
				d = &Dumps[i];
		if (!d)
			break;
		last = d->num;
		int len = _sprintf(line, "Dump %04u  %s", d->num, d->date);
		for (slot = 0; slot < 2; slot++)
			if (d->slots & (1 << slot))
				len += _sprintf(line + len, "  Slot %c: %u blocks", 'A' + slot, CardBlocks(d->size[slot]));
		len += _sprintf(line + len, "\r\n");
		f_write(&File, line, len, &wrote);
	}
	f_close(&File);
}

static void DateNow(char *date)
{
	DateTime dt;
	SecondsToDate(GetCurrentTime(), &dt);
	_sprintf(date, "%04d-%02d-%02d %02d.%02d", dt.year, dt.month, dt.day, dt.hour, dt.minute);
}

// ---- The jobs ----------------------------------------------------------------------------------

enum { JOB_NONE, JOB_DUMP, JOB_WRITE };

static u32 SectorBuf[SECTOR / 4] __attribute__((aligned(32)));

static bool Installed = false;
static u32 PollAt = 0;
static u32 CmdSeq = 0;
static int Job = JOB_NONE;
static u32 JobSlots;		// the slots still to do
static u32 JobWanted;		// the slots the job is for
static int JobSlot = -1;	// the slot in progress (its file is open)
static CardInfo JobCard;
static u32 JobOffset, JobPercent, JobNum, JobDone, JobChanged;
static u32 JobSlotStart, JobLoggedAt;	// HW_TIMER: the slot began, its progress was last logged
static char JobDate[20];
static u32 WrittenSlots = 0;	// cards written while the menu was open
static u32 PlanNum[2];		// the dumps the write check chose

static void Ack(u32 result)
{
	Result = result;
	AckSeq = CmdSeq;
	PublishStatus();
}

static void ProbeAndLog(CardInfo *cards)
{
	int slot;
	for (slot = 0; slot < 2; slot++)
	{
		CardInfo *ci = &cards[slot];
		CardProbe(slot, ci);
		const char s = 'A' + slot;
		if (!ci->present)
			Log("Slot %c: no card", s);
		else if (ci->busy)
			Log("Slot %c: busy, try again", s);
		else if (!ci->card)
			Log("Slot %c: unknown device %08X", s, ci->id);
		else if (!ci->unlocked)
			Log("Slot %c: locked; let the game use it", s);
		else
			Log("Slot %c: %u-block card", s, CardBlocks(ci->size));
	}
}

static bool Usable(const CardInfo *ci)
{
	return ci->present && !ci->busy && ci->card && ci->unlocked;
}

static void CheckDump(void)
{
	CardInfo cards[2];
	LogClear();
	ProbeAndLog(cards);
	if (!cards[0].present && !cards[1].present)
	{
		Log("!No memory cards are inserted.");
		Ack(0);
	}
	else if (!Usable(&cards[0]) && !Usable(&cards[1]))
	{
		Log("!Nothing can be dumped.");
		Ack(0);
	}
	else
	{
		Log("!X again to dump, other to cancel");
		Ack(1);
	}
}

static void CheckWrite(bool start)
{
	CardInfo cards[2];
	if (!start)
		LogClear();
	SetDumpDir();
	ScanDumps();
	u32 slots = 0;
	int slot;
	for (slot = 0; slot < 2; slot++)
	{
		CardInfo *ci = &cards[slot];
		CardProbe(slot, ci);
		const char s = 'A' + slot;
		const DumpEntry *d = NewestDump(slot);
		if (start)
		{
			// The cards must be as the check found them.
			if (PlanNum[slot] && Usable(ci) && d && d->num == PlanNum[slot] && d->size[slot] == ci->size)
				slots |= 1 << slot;
			continue;
		}
		PlanNum[slot] = 0;
		if (!ci->present)
			Log("Slot %c: no card", s);
		else if (ci->busy)
			Log("Slot %c: busy, try again", s);
		else if (!ci->card)
			Log("Slot %c: unknown device %08X", s, ci->id);
		else if (!ci->unlocked)
			Log("Slot %c: locked; let the game use it", s);
		else if (!d)
			Log("Slot %c: no dump of Slot %c", s, s);
		else if (d->size[slot] != ci->size)
			Log("%c: Dump %04u is for %u-block cards", s, d->num, CardBlocks(d->size[slot]));
		else
		{
			Log("%c <- Dump %04u, %s", s, d->num, d->date);
			PlanNum[slot] = d->num;
			slots |= 1 << slot;
		}
	}
	if (start)
	{
		if (slots != ((PlanNum[0] ? 1 : 0) | (PlanNum[1] ? 2 : 0)))
		{
			LogClear();
			Log("!The cards changed. Nothing written.");
			Log("!Press any button.");
			Ack(0);
			return;
		}
		LogClear();
		Log("Writing the newest dumps:");
		Job = JOB_WRITE;
		JobSlots = JobWanted = slots;
		JobSlot = -1;
		JobDone = 0;
		return;
	}
	if (!cards[0].present && !cards[1].present)
	{
		Log("!No memory cards are inserted.");
		Ack(0);
	}
	else if (!slots)
	{
		Log("!Nothing to write.");
		Ack(0);
	}
	else
	{
		Log("The card's saves are replaced.");
		Log("!Y again to write, other to cancel");
		Ack(1);
	}
}

static void StartDump(void)
{
	CardInfo cards[2];
	int slot;
	JobSlots = 0;
	for (slot = 0; slot < 2; slot++)
	{
		CardProbe(slot, &cards[slot]);
		if (Usable(&cards[slot]))
			JobSlots |= 1 << slot;
	}
	if (!JobSlots)
	{
		LogClear();
		Log("!The cards are gone. Nothing dumped.");
		Log("!Press any button.");
		Ack(0);
		return;
	}
	SetDumpDir();
	f_mkdir_char(DumpDir);
	ScanDumps();
	JobNum = DumpMax + 1;
	if (JobNum > 9999)
		JobNum = 1;
	DateNow(JobDate);
	LogClear();
	Log("Dump %04u to USB:", JobNum);
	Job = JOB_DUMP;
	JobWanted = JobSlots;
	JobSlot = -1;
	JobDone = 0;
}

static u32 SlotSeconds(void)
{
	return TimerDiffTicks(JobSlotStart) / 1898000;
}

static void FinishSlot(bool ok)
{
	f_close(&File);
	if (Job == JOB_DUMP)
	{
		if (ok)
		{
			JobDone |= 1 << JobSlot;
			LogReplace("Slot %c: saved, %u blocks, %u s", 'A' + JobSlot, CardBlocks(JobCard.size), SlotSeconds());
		}
		else
		{
			DumpPath(JobNum, JobDate, JobSlot);
			f_unlink_char(Path);
		}
	}
	else if (ok)
	{
		JobDone |= 1 << JobSlot;
		LogReplace(JobChanged ? "Slot %c: written, checked, %u s" : "Slot %c: already the same", 'A' + JobSlot, SlotSeconds());
	}
	if (JobChanged)
		WrittenSlots |= 1 << JobSlot;
	JobSlot = -1;
}

static void FinishJob(void)
{
	if (Job == JOB_DUMP)
	{
		if (JobDone)
		{
			Log("Updating log.txt on USB...");
			TidyDumps();
			LogReplace("log.txt updated.");
			Log("!Saved as Dump %04u.", JobNum);
		}
		else
			Log("!Nothing was saved.");
	}
	else
	{
		if (JobDone == JobWanted)
			Log("!Done.");
		if (WrittenSlots && !EXIHotSwapActive())
			Log("!Restart the game before saving.");
	}
	Log("!Press any button.");
	Job = JOB_NONE;
	Ack(JobDone == JobWanted);
}

static void JobStep(void)
{
	if (JobSlot < 0)
	{
		// The next slot.
		if (!JobSlots)
		{
			FinishJob();
			return;
		}
		JobSlot = (JobSlots & 1) ? 0 : 1;
		JobSlots &= ~(1 << JobSlot);
		const char s = 'A' + JobSlot;
		CardProbe(JobSlot, &JobCard);
		if (!Usable(&JobCard))
		{
			Log("!Slot %c: the card went away", s);
			JobSlot = -1;
			return;
		}
		JobOffset = 0;
		JobPercent = 0;
		JobChanged = 0;
		JobSlotStart = JobLoggedAt = read32(HW_TIMER);
		if (Job == JOB_DUMP)
		{
			DumpPath(JobNum, JobDate, JobSlot);
			if (f_open_char(&File, Path, FA_WRITE | FA_CREATE_ALWAYS) != FR_OK)
			{
				Log("!Slot %c: can't create the file", s);
				JobSlot = -1;
				return;
			}
			Log("Slot %c: 0%%", s);
		}
		else
		{
			const DumpEntry *d = NewestDump(JobSlot);
			DumpPath(d->num, d->date, JobSlot);
			if (f_open_char(&File, Path, FA_READ | FA_OPEN_EXISTING) != FR_OK)
			{
				Log("!Slot %c: can't open the dump", s);
				JobSlot = -1;
				return;
			}
			Log("Writing %c: 0%%", s);
		}
		return;
	}

	const char s = 'A' + JobSlot;
	UINT done;
	if (Job == JOB_DUMP)
	{
		if (!CardReadSector(JobSlot, &JobCard, JobOffset, SectorBuf))
		{
			Log("!Slot %c: reading the card failed", s);
			FinishSlot(false);
			return;
		}
		if (f_write(&File, SectorBuf, SECTOR, &done) != FR_OK || done != SECTOR)
		{
			Log("!Slot %c: writing to USB failed", s);
			FinishSlot(false);
			return;
		}
	}
	else
	{
		if (f_read(&File, SectorBuf, SECTOR, &done) != FR_OK || done != SECTOR)
		{
			Log("!Slot %c: reading the dump failed", s);
			FinishSlot(false);
			return;
		}
		// Sectors that already match are left alone.
		if (!CardReadSector(JobSlot, &JobCard, JobOffset, CheckBuf))
		{
			Log("!Slot %c: the card went away", s);
			FinishSlot(false);
			return;
		}
		if (memcmp(SectorBuf, CheckBuf, SECTOR) != 0)
		{
			JobChanged = 1;
			if (!CardWriteSector(JobSlot, &JobCard, JobOffset, SectorBuf))
			{
				Log("!Slot %c: write failed at %u%%", s, JobOffset * 100 / JobCard.size);
				Log("!Try again (the card is incomplete)");
				FinishSlot(false);
				return;
			}
		}
	}
	JobOffset += SECTOR;
	if (JobOffset >= JobCard.size)
	{
		FinishSlot(true);
		return;
	}
	// Progress, about twice a second: the time left from the rate so far.
	if (TimerDiffTicks(JobLoggedAt) >= TICKS_MS(500))
	{
		JobLoggedAt = read32(HW_TIMER);
		const u32 percent = JobOffset * 100 / JobCard.size;
		const u32 elapsedMs = TimerDiffTicks(JobSlotStart) / 1898;
		const u32 left = elapsedMs / 1000 * ((JobCard.size - JobOffset) / SECTOR) / (JobOffset / SECTOR) +
			(elapsedMs % 1000) * ((JobCard.size - JobOffset) / SECTOR) / (JobOffset / SECTOR) / 1000;
		JobPercent = percent;
		if (Job == JOB_DUMP)
			LogReplace("Slot %c: %u%%, about %u s left", s, percent, left + 1);
		else
			LogReplace("Writing %c: %u%%, about %u s left", s, percent, left + 1);
	}
}

// ---- Erasing saves ------------------------------------------------------------------------------
//
// Up+L+R, then the card: A or B the real card in that slot, Z+A or Z+B a virtual card for that
// slot (a main card, a retail game's, or a hack card, a modified game's: the files in the saves
// folder and its Hacks folder, Slot B's named "..._B"), then one of its saves or all of them.
// A save is deleted the way a GameCube deletes one (the SDK's CARDDelete): its directory entry is
// cleared, then its blocks are freed in the block map. Each is written as a new copy, counted one
// higher, over the older of the card's two copies, so the card is sound wherever the writing
// stops. A virtual card a slot has loaded is changed in memory (and saved from there as the game's
// writes are); any other is changed in its file.

#define DIR_ENTRIES	127
#define SYS_BLOCKS	5
#define MAX_CARDS	48
#define LIST_ROWS	4
#define NAME_LEN	40

enum { SRC_REAL, SRC_MEMORY, SRC_FILE };

static struct {
	int kind;
	int slot;		// SRC_REAL, SRC_MEMORY: the slot
	u32 size;		// bytes
	CardInfo ci;		// SRC_REAL
	char path[96];		// a virtual card's file
	char name[NAME_LEN];	// for the screen
} Src;

static u32 DirBuf[SECTOR / 4] __attribute__((aligned(32)));	// the directory's newest copy
static u32 BatBuf[SECTOR / 4] __attribute__((aligned(32)));	// the block map's newest copy
static u32 DirCopy, BatCopy;		// which copy (0 or 1) those are
static u8 Titles[DIR_ENTRIES];		// the directory entries in use
static u32 TitleCount;
static int Picked;			// the chosen save (an index into Titles), or -1 for all
static u8 PickedEntry[64];		// its directory entry when chosen

static char Cards[MAX_CARDS][NAME_LEN];	// the virtual cards to choose from (file names, no .raw)
static u32 CardCount;
static bool CardInUse;			// Cards[0] is the one the slot has loaded
static int EraseSlot;			// Z+A or Z+B
static bool EraseHacks;			// the hack cards
static u32 VirtualWritten = 0;		// slots whose loaded virtual card was changed

static bool ListingSaves;		// the list shows the saves (else the virtual cards)
static u32 ListCursor, ListTop, ListCount;

static u16 *Words(u32 *buf)
{
	return (u16*)buf;
}

static bool SameNoCase(const char *a, const char *b)
{
	for (; *a && *b; a++, b++)
	{
		char x = *a, y = *b;
		if (x >= 'A' && x <= 'Z')
			x += 'a' - 'A';
		if (y >= 'A' && y <= 'Z')
			y += 'a' - 'A';
		if (x != y)
			return false;
	}
	return *a == *b;
}

static const char *CardFolder(void)
{
	return ConfigGetConfig(NIN_CFG_SAVES_USB) ? NIN_SAVES_USB_CARDS "/" : "/saves/";
}

// ---- Reading and writing the chosen card

static bool SrcRead(u32 addr, u32 *buf, u32 len)
{
	if (Src.kind == SRC_REAL)
		return CardRead(Src.slot, &Src.ci, addr, buf, len);
	if (Src.kind == SRC_MEMORY)
	{
		u8 *const base = GCNCard_GetBase(Src.slot);
		if (base == NULL || GCNCard_GetSize(Src.slot) != Src.size || addr + len > Src.size)
			return false;
		sync_before_read(base + addr, len);
		memcpy(buf, base + addr, len);
		return true;
	}
	UINT got = 0;
	if (f_open_char(&File, Src.path, FA_READ | FA_OPEN_EXISTING) != FR_OK)
		return false;
	const bool ok = f_lseek(&File, addr) == FR_OK && f_read(&File, buf, len, &got) == FR_OK && got == len;
	f_close(&File);
	return ok;
}

static bool SrcWriteSector(u32 addr, const u32 *buf)
{
	if (Src.kind == SRC_REAL)
	{
		WrittenSlots |= 1 << Src.slot;
		return CardWriteSector(Src.slot, &Src.ci, addr, buf);
	}
	if (Src.kind == SRC_MEMORY)
	{
		u8 *const base = GCNCard_GetBase(Src.slot);
		if (base == NULL || GCNCard_GetSize(Src.slot) != Src.size || addr + SECTOR > Src.size)
			return false;
		memcpy(base + addr, buf, SECTOR);
		sync_after_write(base + addr, SECTOR);
		GCNCard_MarkSystemChanged(Src.slot);
		VirtualWritten |= 1 << Src.slot;
		return true;
	}
	UINT wrote = 0;
	if (f_open_char(&File, Src.path, FA_WRITE | FA_OPEN_EXISTING) != FR_OK)
		return false;
	const bool ok = f_lseek(&File, addr) == FR_OK && f_write(&File, buf, SECTOR, &wrote) == FR_OK &&
		wrote == SECTOR;
	return (f_close(&File) == FR_OK) && ok;
}

// The newer sound copy of the directory (block 1 or 2) or the block map (block 3 or 4).
static bool LoadNewest(u32 block, bool map, u32 *dest, u32 *copy)
{
	int best = -1;
	u16 bestUpdated = 0;
	u32 c;
	for (c = 0; c < 2; c++)
	{
		u16 cs1, cs2;
		if (!SrcRead((block + c) * SECTOR, SectorBuf, SECTOR))
			return false;
		u16 *const w = Words(SectorBuf);
		if (map)
			CardChecksum(&w[2], 0x1FFC, &cs1, &cs2);
		else
			CardChecksum(w, 0x1FFC, &cs1, &cs2);
		if (map ? (w[0] != cs1 || w[1] != cs2) : (w[0x1FFC / 2] != cs1 || w[0x1FFE / 2] != cs2))
			continue;
		const u16 updated = map ? w[2] : w[0x1FFA / 2];
		if (best >= 0 && (s16)(updated - bestUpdated) <= 0)
			continue;
		best = c;
		bestUpdated = updated;
		memcpy(dest, SectorBuf, SECTOR);
	}
	*copy = best;
	return best >= 0;
}

// Read the card's header, directory and block map. NULL, or what's wrong.
static const char *SrcLoad(void)
{
	u16 cs1, cs2;
	if (!SrcRead(0, SectorBuf, 512))
		return "can't be read";
	u16 *const w = Words(SectorBuf);
	CardChecksum(w, 0x1FC, &cs1, &cs2);
	if (w[0x22 / 2] != (Src.size >> 17) || w[0x1FC / 2] != cs1 || w[0x1FE / 2] != cs2)
		return "isn't formatted";
	if (!LoadNewest(1, false, DirBuf, &DirCopy))
		return "has a damaged directory";
	if (!LoadNewest(3, true, BatBuf, &BatCopy))
		return "has a damaged block map";
	u32 i;
	TitleCount = 0;
	for (i = 0; i < DIR_ENTRIES; i++)
		if (((const u8*)DirBuf)[i * 64] != 0xFF)
			Titles[TitleCount++] = i;
	return NULL;
}

// ---- The screens

static void PressAnyButton(void)
{
	Log("!Press any button.");
	Ack(CARDMENU_ERASE_DONE);
}

static char ItemText[NAME_LEN];

// A list line: a virtual card, or a save ("GC6E pokemon_colosseum      12").
static const char *ListItem(u32 idx)
{
	u32 i, len = 0;
	if (!ListingSaves)
	{
		_sprintf(ItemText, "%s", Cards[idx]);
		len = strlen(ItemText);
		if (idx == 0 && CardInUse && len <= 23)
			strcpy(ItemText + len, " (in use)");
		return ItemText;
	}
	if (idx == 0)
	{
		_sprintf(ItemText, "All saves (%u)", TitleCount);
		return ItemText;
	}
	const u8 *const ent = (const u8*)DirBuf + Titles[idx - 1] * 64;
	for (i = 0; i < 4; i++)
		ItemText[len++] = (ent[i] >= 0x20 && ent[i] < 0x7F) ? ent[i] : '?';
	ItemText[len++] = ' ';
	for (i = 0; i < 23 && ent[8 + i] != 0; i++)
		ItemText[len++] = (ent[8 + i] >= 0x20 && ent[8 + i] < 0x7F) ? ent[8 + i] : '?';
	while (len < 29)
		ItemText[len++] = ' ';
	const u16 blocks = (ent[0x38] << 8) | ent[0x39];
	_sprintf(ItemText + len, "%u", blocks);
	return ItemText;
}

static void DrawList(void)
{
	u32 row;
	LogClear();
	if (ListingSaves)
		Log("%s: %u saves", Src.name, TitleCount);
	else
		Log("%s cards for Slot %c:", EraseHacks ? "Hack" : "Main", 'A' + EraseSlot);
	for (row = 0; row < LIST_ROWS; row++)
	{
		const u32 idx = ListTop + row;
		if (idx >= ListCount)
			Log("");
		else if (idx == ListCursor)
			Log("!> %s", ListItem(idx));
		else
			Log("  %s", ListItem(idx));
	}
	Log("Up/Down, A picks, B cancels");
}

static void StartList(bool saves, u32 count)
{
	ListingSaves = saves;
	ListCount = count;
	ListCursor = ListTop = 0;
	DrawList();
	Ack(CARDMENU_ERASE_LIST);
}

// The chosen card is ready (Src): list its saves.
static void OpenSaves(void)
{
	const char *const wrong = SrcLoad();
	if (wrong)
	{
		LogClear();
		Log("!%s:", Src.name);
		Log("!It %s.", wrong);
		if (Src.kind == SRC_REAL)
			Log("!A game can format it.");
		PressAnyButton();
		return;
	}
	StartList(true, TitleCount + 1);
}

// ---- The steps

static void EraseAsk(void)
{
	LogClear();
	Log("Erase saves from which card?");
	Log("!A or B: the real card in that slot");
	Log("!Z+A or Z+B: a virtual card");
	Log("Other buttons cancel.");
	Ack(CARDMENU_ERASE_SOURCE);
}

static void EraseSource(u32 arg)
{
	const int slot = arg & 1;
	const char s = 'A' + slot;
	LogClear();
	if (arg & 2)
	{
		EraseSlot = slot;
		Log("Virtual cards for Slot %c:", s);
		Log("!A: main cards (retail games)");
		Log("!B: hack cards (mods, romhacks)");
		Log("Other buttons cancel.");
		Ack(CARDMENU_ERASE_KIND);
		return;
	}
	CardInfo ci;
	CardProbe(slot, &ci);
	if (!ci.present)
		Log("!Slot %c: no card", s);
	else if (ci.busy)
		Log("!Slot %c: busy, try again", s);
	else if (!ci.card)
		Log("!Slot %c: unknown device %08X", s, ci.id);
	else if (!ci.unlocked)
		Log("!Slot %c: locked; let the game use it", s);
	else
	{
		Src.kind = SRC_REAL;
		Src.slot = slot;
		Src.size = ci.size;
		Src.ci = ci;
		_sprintf(Src.name, "Slot %c card", s);
		OpenSaves();
		return;
	}
	PressAnyButton();
}

static bool IsSlotBCard(const char *name)
{
	const u32 len = strlen(name);
	return (len >= 2 && name[len - 2] == '_' && (name[len - 1] == 'B' || name[len - 1] == 'b')) ||
		SameNoCase(name, "ninmemb") || SameNoCase(name, "ninmemjb");
}

static void CardPath(char *path, const char *name)
{
	_sprintf(path, "%s%s%s%s.raw", SavesDrive, CardFolder(), EraseHacks ? "Hacks/" : "", name);
}

static void EraseKind(u32 hacks)
{
	EraseHacks = (hacks != 0);
	CardCount = 0;
	CardInUse = false;
	char folder[64];
	_sprintf(folder, "%s%s%s", SavesDrive, CardFolder(), EraseHacks ? "Hacks" : "");
	const u32 folderLen = strlen(folder);
	if (folderLen > 1 && folder[folderLen - 1] == '/')
		folder[folderLen - 1] = 0;
	const char *const loaded = GCNCard_GetFilename(EraseSlot);
	if (f_opendir_char(&Dir, folder) == FR_OK)
	{
		while (CardCount < MAX_CARDS && f_readdir(&Dir, &Info) == FR_OK && Info.fname[0] != 0)
		{
			if (Info.fattrib & AM_DIR)
				continue;
			char name[NAME_LEN + 8];
			const char *const file = wchar_to_char(Info.fname);
			const u32 len = strlen(file);
			if (len <= 4 || len - 4 >= NAME_LEN || file[0] == '.' || !SameNoCase(file + len - 4, ".raw"))
				continue;
			memcpy(name, file, len - 4);
			name[len - 4] = 0;
			// A card image: 512 KB to 16 MB, a power of two.
			const u32 size = (u32)Info.fsize;
			if (size < 0x80000 || size > 0x1000000 || (size & (size - 1)) != 0)
				continue;
			if (IsSlotBCard(name) != (EraseSlot == 1))
				continue;
			char path[96];
			CardPath(path, name);
			u32 at = CardCount;
			if (loaded && SameNoCase(path, loaded))
			{
				// The card the slot has loaded comes first.
				u32 i;
				for (i = CardCount; i > 0; i--)
					strcpy(Cards[i], Cards[i - 1]);
				at = 0;
				CardInUse = true;
			}
			strcpy(Cards[at], name);
			CardCount++;
		}
		f_closedir(&Dir);
	}
	if (CardCount == 0)
	{
		LogClear();
		Log("!No %s cards for Slot %c.", EraseHacks ? "hack" : "main", 'A' + EraseSlot);
		PressAnyButton();
		return;
	}
	StartList(false, CardCount);
}

static void EraseMove(u32 how)
{
	if (how == 0 && ListCursor > 0)
		ListCursor--;
	else if (how == 1 && ListCursor + 1 < ListCount)
		ListCursor++;
	else if (how == 2)
		ListCursor = (ListCursor > LIST_ROWS) ? ListCursor - LIST_ROWS : 0;
	else if (how == 3)
		ListCursor = (ListCursor + LIST_ROWS < ListCount) ? ListCursor + LIST_ROWS : ListCount - 1;
	if (ListCursor < ListTop)
		ListTop = ListCursor;
	else if (ListCursor >= ListTop + LIST_ROWS)
		ListTop = ListCursor - LIST_ROWS + 1;
	DrawList();
	Ack(CARDMENU_ERASE_LIST);
}

// Open the chosen virtual card: in memory if a slot has it loaded, else its file.
static void OpenVirtual(const char *name)
{
	int slot;
	CardPath(Src.path, name);
	_sprintf(Src.name, "%s", name);
	if (strlen(Src.name) > 20)
		Src.name[20] = 0;
	Src.kind = SRC_FILE;
	Src.size = 0;
	for (slot = 0; slot < 2; slot++)
	{
		const char *const loaded = GCNCard_GetFilename(slot);
		if (loaded && SameNoCase(Src.path, loaded))
		{
			Src.kind = SRC_MEMORY;
			Src.slot = slot;
			Src.size = GCNCard_GetSize(slot);
		}
	}
	if (Src.kind == SRC_FILE && f_open_char(&File, Src.path, FA_READ | FA_OPEN_EXISTING) == FR_OK)
	{
		Src.size = (u32)f_size(&File);
		f_close(&File);
	}
	if (Src.size < 0x80000 || Src.size > 0x1000000 || (Src.size & (Src.size - 1)) != 0)
	{
		LogClear();
		Log("!%s can't be read.", Src.name);
		PressAnyButton();
		return;
	}
	OpenSaves();
}

static void ErasePick(void)
{
	if (!ListingSaves)
	{
		OpenVirtual(Cards[ListCursor]);
		return;
	}
	Picked = (int)ListCursor - 1;
	LogClear();
	if (Picked < 0 && TitleCount == 0)
	{
		Log("%s has no saves.", Src.name);
		PressAnyButton();
		return;
	}
	if (Picked >= 0)
		memcpy(PickedEntry, (const u8*)DirBuf + Titles[Picked] * 64, 64);
	Log("Erase from %s:", Src.name);
	Log("!%s", ListItem(ListCursor));
	Log("");
	Log("!Up+L+R again to erase");
	Log("Other buttons cancel.");
	Ack(CARDMENU_ERASE_CONFIRM);
}

// Write the new directory, then the new block map, each over the older copy.
static bool WriteDirAndMap(int entry)
{
	u16 *const w = Words(SectorBuf);
	const u32 blocks = Src.size / SECTOR;
	u32 b;

	memcpy(SectorBuf, DirBuf, SECTOR);
	if (entry >= 0)
		memset((u8*)SectorBuf + entry * 64, 0xFF, 64);
	else
		memset(SectorBuf, 0xFF, DIR_ENTRIES * 64);
	w[0x1FFA / 2]++;
	CardChecksum(w, 0x1FFC, &w[0x1FFC / 2], &w[0x1FFE / 2]);
	if (!SrcWriteSector((2 - DirCopy) * SECTOR, SectorBuf))
		return false;

	memcpy(SectorBuf, BatBuf, SECTOR);
	if (entry >= 0)
	{
		const u8 *const ent = (const u8*)DirBuf + entry * 64;
		u16 block = (ent[0x36] << 8) | ent[0x37];
		while (block != 0xFFFF)
		{
			const u16 next = w[block];
			w[block] = 0;
			block = next;
		}
	}
	else
	{
		for (b = SYS_BLOCKS; b < SECTOR / 2; b++)
			w[b] = 0;
		w[4] = SYS_BLOCKS - 1;	// the last block allocated
	}
	u32 free = 0;
	for (b = SYS_BLOCKS; b < blocks; b++)
		if (w[b] == 0)
			free++;
	w[3] = free;
	w[2]++;
	CardChecksum(&w[2], 0x1FFC, &w[0], &w[1]);
	return SrcWriteSector((4 - BatCopy) * SECTOR, SectorBuf);
}

// The save's blocks, followed through the block map, are its length and lie on the card.
static bool ChainSound(int entry)
{
	const u8 *const ent = (const u8*)DirBuf + entry * 64;
	const u16 *const map = Words(BatBuf);
	const u32 blocks = Src.size / SECTOR;
	const u16 length = (ent[0x38] << 8) | ent[0x39];
	u16 block = (ent[0x36] << 8) | ent[0x37];
	u32 n = 0;
	while (block != 0xFFFF)
	{
		if (block < SYS_BLOCKS || block >= blocks || n >= length || map[block] == 0)
			return false;
		block = map[block];
		n++;
	}
	return n == length;
}

static void EraseDo(void)
{
	LogClear();
	// The card may have changed since it was listed (a real card swapped).
	if (Src.kind == SRC_REAL)
	{
		CardInfo ci;
		CardProbe(Src.slot, &ci);
		if (!Usable(&ci) || ci.id != Src.ci.id)
		{
			Log("!The card changed. Nothing erased.");
			PressAnyButton();
			return;
		}
		Src.ci = ci;
	}
	if (SrcLoad() != NULL || (Picked >= 0 && (Picked >= (int)TitleCount ||
		memcmp((const u8*)DirBuf + Titles[Picked] * 64, PickedEntry, 64) != 0)))
	{
		Log("!The card changed. Nothing erased.");
		PressAnyButton();
		return;
	}
	const int entry = (Picked >= 0) ? Titles[Picked] : -1;
	if (entry >= 0 && !ChainSound(entry))
	{
		Log("!The save's blocks are damaged.");
		Log("!A game's card check can repair it.");
		PressAnyButton();
		return;
	}
	const u32 count = TitleCount;
	Log("Erasing...");
	if (WriteDirAndMap(entry))
	{
		if (entry >= 0)
			LogReplace("Erased from %s:", Src.name);
		else
		{
			LogReplace("Erased all %u saves from", count);
			Log("%s.", Src.name);
		}
		if (entry >= 0)
		{
			ListingSaves = true;
			memcpy((u8*)DirBuf + entry * 64, PickedEntry, 64);	// for its line
			Titles[0] = entry;
			Log("%s", ListItem(1));
		}
		if (Src.kind != SRC_FILE && !EXIHotSwapActive())
			Log("!Restart the game before saving.");
	}
	else
	{
		LogReplace("!Erasing failed.");
		Log("!Try again (the card is still sound).");
	}
	PressAnyButton();
}

static void RunCommand(u32 cmd)
{
	switch (cmd)
	{
		case CARDMENU_CMD_OPEN:
			EXIHotSwapPause(true);
			TouchedSlots = 0;
			WrittenSlots = 0;
			VirtualWritten = 0;
			LogClear();
			Ack(0);
			break;
		case CARDMENU_CMD_CHECK_DUMP:
			CheckDump();
			break;
		case CARDMENU_CMD_DUMP:
			StartDump();
			break;
		case CARDMENU_CMD_CHECK_WRITE:
			CheckWrite(false);
			break;
		case CARDMENU_CMD_WRITE:
			CheckWrite(true);
			break;
		case CARDMENU_CMD_ERASE_ASK:
			EraseAsk();
			break;
		case CARDMENU_CMD_ERASE_SOURCE:
			EraseSource(read32(CTRL(CARDMENU_OFF_ARG)) & 3);
			break;
		case CARDMENU_CMD_ERASE_KIND:
			EraseKind(read32(CTRL(CARDMENU_OFF_ARG)) & 1);
			break;
		case CARDMENU_CMD_ERASE_MOVE:
			EraseMove(read32(CTRL(CARDMENU_OFF_ARG)) & 3);
			break;
		case CARDMENU_CMD_ERASE_PICK:
			ErasePick();
			break;
		case CARDMENU_CMD_ERASE:
			EraseDo();
			break;
		case CARDMENU_CMD_CLEAR:
			LogClear();
			Ack(0);
			break;
		case CARDMENU_CMD_CANCEL:
			LogClear();
			Log("Cancelled.");
			Ack(0);
			break;
		case CARDMENU_CMD_EXIT_ASK:
			LogClear();
			Log("Leave the game?");
			Log("!B again to return to WiiFlow");
			Log("Other buttons cancel.");
			Ack(0);
			break;
		case CARDMENU_CMD_CLOSE:
		{
			EXIHotSwapPause(false);
			// Hand the channels back with nothing pending: an interrupt left by the menu's own
			// transfers (or a card's after an erase or write) would go to the game.
			int slot;
			for (slot = 0; slot < 2; slot++)
				if ((TouchedSlots & (1 << slot)) && !(read32(EXI_HW(slot, EXI_CSR)) & CSR_CS) &&
					!(read32(EXI_HW(slot, EXI_CR)) & 1))
					ExiAck(slot);	// (a selected device or a transfer is the game's)
			TouchedSlots = 0;
			// The game must find the changed cards anew (it may hold their old directory): a real
			// one written, or the virtual one it has loaded (if the slot shows that one).
			for (slot = 0; slot < 2; slot++)
			{
				if (WrittenSlots & (1 << slot))
					EXIHotSwapRefresh(slot, true);
				if (VirtualWritten & (1 << slot))
					EXIHotSwapRefresh(slot, false);
			}
			WrittenSlots = 0;
			VirtualWritten = 0;
			Ack(0);
			break;
		}
		default:
			Ack(0);
			break;
	}
}

void CardToolUpdate(void)
{
	if (Job != JOB_NONE)
	{
		JobStep();
		return;
	}
	if (TimerDiffTicks(PollAt) < TICKS_MS(10))
		return;
	PollAt = read32(HW_TIMER);
	sync_before_read((void*)CTRL(0), 0x40);
	if (!Installed)
	{
		if (read32(CTRL(CARDMENU_OFF_MAGIC)) != CARDMENU_MAGIC)
			return;
		Installed = true;
		CmdSeq = read32(CTRL(CARDMENU_OFF_CMDSEQ));
		AckSeq = CmdSeq;
		dbgprintf("CardTool: the memory card menu is installed.\r\n");
	}
	const u32 seq = read32(CTRL(CARDMENU_OFF_CMDSEQ));
	if (seq == CmdSeq)
		return;
	CmdSeq = seq;
	RunCommand(read32(CTRL(CARDMENU_OFF_CMD)));
}

void CardToolGameBooted(void)
{
	/* A game reads the console's SRAM as it starts, and its memory card library checks a
	   card's serial against the flash ID SRAM holds for the slot. It writes that ID itself
	   when it unlocks a card; a card the loader already unlocked (or an earlier boot did) it
	   won't unlock, so give SRAM the ID that matches the real card in each slot (from the
	   card's header, as SRAM_SetFlashID() works out). A slot on its virtual card gets the
	   blank ID that card was made with. (Hot swapping skips the check too, where the game's
	   check was found: Patch.c.) */
	if (EXIHybridEnabled())
	{
		int slot;
		for (slot = 0; slot < 2; slot++)
		{
			CardInfo ci;
			CardProbe(slot, &ci);
			if (Usable(&ci) && CardRead(slot, &ci, 0, SectorBuf, 512))
			{
				SRAM_SetFlashID((const u8*)SectorBuf, slot);
				dbgprintf("CardTool: Slot %c: SRAM has the real card's flash ID.\r\n", 'A' + slot);
			}
			else
				SRAM_ResetFlashID(slot);
		}
	}

	sync_before_read((void*)CTRL(0), 0x20);
	if (read32(CTRL(CARDMENU_OFF_MAGIC)) != CARDMENU_MAGIC)
		return;
	write32(CTRL(CARDMENU_OFF_BOOT), 1);
	sync_after_write((void*)CTRL(CARDMENU_OFF_BOOT), 0x20);
}
