/* Nintendont: the memory card menu (PPC side). See common/include/CardMenu.h.

   PADReadGC calls CardMenu() at the end of every controller read the game makes. Holding
   Start while a game boots or resets, or Start+Z during play, opens the menu: the game is
   frozen (interrupts off, audio stopped) and the menu is drawn straight into the picture the
   video interface shows. The controllers are read with PADReadGC itself, so every kind
   Nintendont supports works here. The kernel does the work each option asks for. */

#include "../../../../../common/include/CardMenu.h"
#include "font.h"

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef volatile unsigned short vu16;
typedef volatile unsigned int vu32;

extern int disableIRQs(void);
extern int restoreIRQs(int val);

/* PADReadGC's buffer: PADStatus[4], 12 bytes each, the buttons first. */
#define PAD_BUTTONS(chan)	(*(volatile u16*)(0x93003100 + (chan) * 12))
#define PAD_USED		(*(vu32*)0x93003024)	// a bit per controller in use
static vu32 *const MotorCommand = (vu32*)0x93003010;	// the rumble the game asks for, per controller
static u32 (*const PADRead)(u32) = (void*)0x93000000;

#define BTN_A		0x0100
#define BTN_B		0x0200
#define BTN_X		0x0400
#define BTN_Y		0x0800
#define BTN_START	0x1000
#define BTN_Z		0x0010
#define BTN_L		0x0040
#define BTN_R		0x0020
#define BTN_UP		0x0008
#define BTN_DOWN	0x0004
#define BTN_LEFT	0x0001
#define BTN_RIGHT	0x0002
#define BTN_DPAD	(BTN_UP | BTN_DOWN | BTN_LEFT | BTN_RIGHT)
#define BTN_KEYS	(BTN_A | BTN_B | BTN_X | BTN_Y | BTN_START | BTN_Z)
#define BTN_ERASE	(BTN_UP | BTN_L | BTN_R)	// the erase combination
#define BTN_ANY		0x1F7F

/* The shared block, uncached. */
#define CTRL(off)	(*(vu32*)(0xD3037000 + (off)))
#define CTRL_LOG	((volatile char*)(0xD3037000 + CARDMENU_OFF_LOG))

static vu16 *const _viReg = (vu16*)0xCC002000;
static vu16 *const _dspReg = (vu16*)0xCC005000;

/* The time base runs at 60.75 MHz. */
static inline u32 Ticks(void)
{
	u32 t;
	asm volatile("mftb %0" : "=r"(t));
	return t;
}
#define MS(ms)	((u32)(ms) * 60750)

/* The game's clock: the time base and the decrementer (its next alarm). The menu sets both back
   to where they were when it opened, so the game sees no time pass while it is frozen: its
   timeouts (disc reads, the memory card, its frame timing) can't all expire at once. */
static unsigned long long ReadTimeBase(void)
{
	u32 hi, lo, hi2;
	do
	{
		asm volatile("mftbu %0" : "=r"(hi));
		asm volatile("mftb %0" : "=r"(lo));
		asm volatile("mftbu %0" : "=r"(hi2));
	} while (hi != hi2);
	return ((unsigned long long)hi << 32) | lo;
}

static void WriteTimeBase(unsigned long long t)
{
	asm volatile("mttbl %0" : : "r"(0));	// no carry into the upper half meanwhile
	asm volatile("mttbu %0" : : "r"((u32)(t >> 32)));
	asm volatile("mttbl %0" : : "r"((u32)t));
}

static void Wait(u32 ms)
{
	const u32 start = Ticks();
	while (Ticks() - start < MS(ms))
		;
}

/* ---- Drawing ---------------------------------------------------------------------------- */

/* Each glyph pixel is drawn two pixels wide: one 32-bit word (Y Cb Y Cr) of the picture. */
#define COLOR_BG	0x10801080	// black
#define COLOR_TEXT	0xEB80EB80	// white
#define COLOR_TITLE	0xD210D292	// yellow

#define ROWS		13
#define COLS		40	// at most; fewer on a narrower picture
#define TEXT_COLS	36	// the longest text
#define ROW_OPTIONS	1
#define ROW_LOG		7

static vu32 *Field[2];		// the picture's fields (the same twice when it has one)
static int Drawing = 0;		// the menu found the picture (it draws nothing otherwise)
static u32 FieldCount, LineWords, Lines, Width, VScale, Top, Cols, Left;
static char Shown[ROWS][COLS];	// what each row shows now
static u32 ShownColor[ROWS];

/* A field's framebuffer address from its register (TFBL or BFBL: the upper half, then the lower).
   Only TFBL holds the page offset bit, and it applies to both fields: the addresses are then
   stored shifted right by 5. */
static u32 FbAddress(u32 hi, u32 lo, int shifted)
{
	const u32 addr = ((hi & 0xFF) << 16) | lo;
	return shifted ? (addr << 5) : addr;
}

/* The picture must lie inside MEM1, above the low memory the game's OS keeps. */
static int InMem1(u32 addr, u32 bytes)
{
	return addr >= 0x4000 && addr < 0x01800000 && bytes <= 0x01800000 - addr;
}

static u16 VideoRegs[6];	// the settings VideoSetup() used

static void ReadVideoRegs(u16 *regs)
{
	regs[0] = _viReg[0];
	regs[1] = _viReg[0x48 / 2];
	regs[2] = _viReg[0x1C / 2];
	regs[3] = _viReg[0x1E / 2];
	regs[4] = _viReg[0x24 / 2];
	regs[5] = _viReg[0x26 / 2];
}

/* The picture moved (another framebuffer shown, or another mode) since VideoSetup(). */
static int VideoMoved(void)
{
	u16 regs[6];
	u32 i;
	ReadVideoRegs(regs);
	for (i = 0; i < 6; i++)
		if (regs[i] != VideoRegs[i])
			return 1;
	return 0;
}

static int VideoSetup(void)
{
	ReadVideoRegs(VideoRegs);
	Lines = (_viReg[0] >> 4) & 0x3FF;		// lines per field
	const u32 hsw = _viReg[0x48 / 2];
	LineWords = (hsw & 0xFF) * 8;			// a field line, in words (16 pixels a unit)
	Width = ((hsw >> 8) & 0x7F) * 16;		// pixels shown per line
	if (Width > 720)
		Width = 720;
	const u32 tfblHi = _viReg[0x1C / 2];
	const int shifted = (tfblHi & 0x1000) != 0;
	const u32 top = FbAddress(tfblHi, _viReg[0x1E / 2], shifted);
	const u32 bottom = FbAddress(_viReg[0x24 / 2], _viReg[0x26 / 2], shifted);
	const u32 fieldBytes = Lines * LineWords * 4;
	if (Lines < 100 || LineWords == 0 || Width < TEXT_COLS * 16 || Width / 2 > LineWords ||
		!InMem1(top, fieldBytes))
		return 0;
	Cols = Width / 16;
	if (Cols > COLS)
		Cols = COLS;
	Left = (Width / 2 - Cols * 8) / 2;	// in words
	VScale = (Lines > 300) ? 2 : 1;		// progressive: draw at twice the height
	if (Lines < ROWS * 16 * VScale)
		return 0;
	Top = (Lines - ROWS * 16 * VScale) / 2;
	Field[0] = (vu32*)(0xC0000000 | top);
	Field[1] = (vu32*)(0xC0000000 | bottom);
	// Interlaced, the bottom field starts a line below the top one (within one field line).
	// Anything else is drawn as one field, the top: never outside the picture.
	FieldCount = (bottom > top && bottom - top <= LineWords * 4 && InMem1(bottom, fieldBytes)) ? 2 : 1;
	return 1;
}

static void ClearScreen(void)
{
	u32 f, y, x;
	for (f = 0; f < FieldCount; f++)
		for (y = 0; y < Lines; y++)
		{
			vu32 *p = Field[f] + y * LineWords;
			for (x = 0; x < Width / 2; x++)
				p[x] = COLOR_BG;
		}
	for (y = 0; y < ROWS; y++)
	{
		for (x = 0; x < COLS; x++)
			Shown[y][x] = ' ';
		ShownColor[y] = COLOR_TEXT;
	}
}

static void DrawChar(u32 row, u32 col, char ch, u32 color)
{
	if (ch < 0x20 || ch > 0x7E)
		ch = '?';
	const u8 *glyph = &Font8x16[(ch - 0x20) * 16];
	const u32 left = Left + col * 8;	// in words
	u32 f, gy, v, gx;
	for (f = 0; f < FieldCount; f++)
		for (gy = 0; gy < 16; gy++)
		{
			const u8 bits = glyph[gy];
			for (v = 0; v < VScale; v++)
			{
				vu32 *p = Field[f] + (Top + (row * 16 + gy) * VScale + v) * LineWords + left;
				for (gx = 0; gx < 8; gx++)
					p[gx] = (bits & (0x80 >> gx)) ? color : COLOR_BG;
			}
		}
}

/* A colour `left` steps of `steps` along the way from black to `color` (0: black). */
static u32 FadeColor(u32 color, int left, int steps)
{
	u32 out = 0, i;
	for (i = 0; i < 4; i++)
	{
		const u32 shift = 24 - i * 8;
		const int black = (i & 1) ? 0x80 : 0x10;	// Y Cb Y Cr
		const int c = (color >> shift) & 0xFF;
		out |= (u32)(black + (c - black) * left / steps) << shift;
	}
	return out;
}

/* Fade the menu out to black, about a third of a second. The rest of the picture is black
   already, so only the characters shown are drawn again, darker each frame. */
#define FADE_STEPS	20
static void FadeOut(void)
{
	if (!Drawing)
		return;
	int step;
	u32 row, col;
	for (step = FADE_STEPS - 1; step >= 0; step--)
	{
		const u32 start = Ticks();
		for (row = 0; row < ROWS; row++)
		{
			const u32 color = FadeColor(ShownColor[row], step, FADE_STEPS);
			for (col = 0; col < Cols; col++)
				if (Shown[row][col] != ' ')
					DrawChar(row, col, Shown[row][col], color);
		}
		while (Ticks() - start < MS(16))
			;
	}
}

/* Blank the picture, like libogc's VIDEO_SetBlack(TRUE): no active lines, their half-lines
   given to the blanking before them (all but two) and after them (two), so the timing, and the
   TV's sync, stays the same. Leaving the game overwrites MEM1, the framebuffer with it, and the
   VI would show that (green garbage) until the loader sets the video up again. Done at the
   start of a field, where none of the lines changed are being shown. */
static void VideoBlack(void)
{
	vu16 *const vct = &_viReg[0x2C / 2];	// the line being shown now
	u32 line = *vct;
	const u32 start = Ticks();
	while (Ticks() - start < MS(50))
	{
		const u32 now = *vct;
		if (now < line)
			break;	// a new field began
		line = now;
	}
	const u32 vtr = _viReg[0];
	const u32 acv = (vtr >> 4) & 0x3FF;
	if (acv == 0)
		return;	// blank already
	const u32 prbOdd = _viReg[0x0E / 2] & 0x3FF, psbOdd = _viReg[0x0C / 2] & 0x3FF;
	const u32 prbEven = _viReg[0x12 / 2] & 0x3FF, psbEven = _viReg[0x10 / 2] & 0x3FF;
	_viReg[0] = vtr & 0x000F;
	_viReg[0x0C / 2] = psbOdd + 2;
	_viReg[0x0E / 2] = prbOdd + acv * 2 - 2;
	_viReg[0x10 / 2] = psbEven + 2;
	_viReg[0x12 / 2] = prbEven + acv * 2 - 2;
}

/* Show text on a row (indented to centre the longest text), redrawing only the characters
   that changed. */
static void DrawRow(u32 row, const volatile char *text, u32 color)
{
	if (!Drawing)
		return;
	char line[COLS];
	u32 i;
	const u32 indent = (Cols - TEXT_COLS) / 2;
	for (i = 0; i < Cols; i++)
		line[i] = ' ';
	for (i = 0; i < TEXT_COLS && text[i]; i++)
		line[indent + i] = text[i];
	const int recolor = (ShownColor[row] != color);
	ShownColor[row] = color;
	for (i = 0; i < Cols; i++)
		if (recolor || line[i] != Shown[row][i])
		{
			DrawChar(row, i, line[i], color);
			Shown[row][i] = line[i];
		}
}

/* ---- The menu --------------------------------------------------------------------------- */

static int MenuOpen = 0;
static int MenuBooting = 0;	// the menu opened as the game booted
static u32 BootStart = 0;
static u32 ComboStart = 0;
static int ComboHeld = 0;
static u32 LastLogSeq = 0;

static u32 Buttons(void)
{
	const u32 used = PAD_USED;
	u32 chan, buttons = 0;
	for (chan = 0; chan < 4; chan++)
		if (used & (1 << chan))
			buttons |= PAD_BUTTONS(chan);
	return buttons;
}

static void DrawMenu(int booting);

/* Read the controllers again, about once a frame. If the picture moved meanwhile, the menu is
   drawn again where it is now. */
static u32 Poll(void)
{
	Wait(16);
	PADRead(1);
	if (MenuOpen && Drawing && VideoMoved())
	{
		Drawing = VideoSetup();
		if (Drawing)
		{
			ClearScreen();
			DrawMenu(MenuBooting);
		}
	}
	return Buttons();
}

static void DrawLog(void)
{
	const u32 seq = CTRL(CARDMENU_OFF_LOGSEQ);
	if (seq == LastLogSeq)
		return;
	LastLogSeq = seq;
	u32 i;
	for (i = 0; i < CARDMENU_LOG_LINES; i++)
	{
		volatile char *line = CTRL_LOG + i * CARDMENU_LOG_COLS;
		// The kernel marks a line to stand out with a leading '!'.
		if (line[0] == '!')
			DrawRow(ROW_LOG + i, line + 1, COLOR_TITLE);
		else
			DrawRow(ROW_LOG + i, line, COLOR_TEXT);
	}
}

/* Send a command and wait for the kernel to finish it, keeping the log on screen. A dump or
   write (timeoutMs 0) may run long, but it logs as it goes: with no word from the kernel for
   30 seconds the menu stops waiting, so A and B still work. */
#define STALL_MS	30000
static u32 CommandArg(u32 cmd, u32 arg, u32 timeoutMs)
{
	const u32 seq = CTRL(CARDMENU_OFF_CMDSEQ) + 1;
	CTRL(CARDMENU_OFF_CMD) = cmd;
	CTRL(CARDMENU_OFF_ARG) = arg;
	asm volatile("sync");
	CTRL(CARDMENU_OFF_CMDSEQ) = seq;
	asm volatile("sync");
	const u32 start = Ticks();
	u32 heard = start, logSeq = CTRL(CARDMENU_OFF_LOGSEQ);
	while (CTRL(CARDMENU_OFF_ACKSEQ) != seq)
	{
		DrawLog();
		Poll();
		const u32 now = Ticks();
		if (CTRL(CARDMENU_OFF_LOGSEQ) != logSeq)
		{
			logSeq = CTRL(CARDMENU_OFF_LOGSEQ);
			heard = now;
		}
		if (timeoutMs ? (now - start > MS(timeoutMs)) : (now - heard > MS(STALL_MS)))
		{
			DrawRow(ROW_LOG + CARDMENU_LOG_LINES - 1, "No answer from the kernel.", COLOR_TITLE);
			return 0;
		}
	}
	DrawLog();
	return CTRL(CARDMENU_OFF_RESULT);
}

static u32 Command(u32 cmd, u32 timeoutMs)
{
	return CommandArg(cmd, 0, timeoutMs);
}

static void DrawMenu(int booting)
{
	static const char *const options[5] = {
		0, "B       Return to WiiFlow", "X       Dump memory cards to USB",
		"Y       Write latest dumps to cards", "Up+L+R  Erase a card's saves" };
	DrawRow(0, "Nintendont", COLOR_TITLE);
	DrawRow(ROW_OPTIONS, booting ? "A       Boot game (or Start+Z)" : "A       Resume game (or Start+Z)", COLOR_TEXT);
	u32 i;
	for (i = 1; i < 5; i++)
		DrawRow(ROW_OPTIONS + i, options[i], COLOR_TEXT);
	LastLogSeq = CTRL(CARDMENU_OFF_LOGSEQ) + 1;	// draw the log
	DrawLog();
}

enum { MENU_IDLE, MENU_CONFIRM_DUMP, MENU_CONFIRM_WRITE, MENU_DONE,
	MENU_ERASE_SOURCE, MENU_ERASE_KIND, MENU_ERASE_LIST, MENU_CONFIRM_ERASE, MENU_CONFIRM_EXIT };

/* What the menu waits for after an erase command: the kernel says (CARDMENU_ERASE_*). */
static int EraseState(u32 result)
{
	switch (result)
	{
		case CARDMENU_ERASE_SOURCE: return MENU_ERASE_SOURCE;
		case CARDMENU_ERASE_KIND: return MENU_ERASE_KIND;
		case CARDMENU_ERASE_LIST: return MENU_ERASE_LIST;
		case CARDMENU_ERASE_CONFIRM: return MENU_CONFIRM_ERASE;
		case CARDMENU_ERASE_DONE: return MENU_DONE;
		default: return MENU_IDLE;
	}
}

#define REPEAT_DELAY	400	// ms: Up or Down held in a list moves again after this,
#define REPEAT_EVERY	90	// then this often

/* Returns 1 to leave the game. */
static u32 RunMenu(int booting)
{
	const int level = disableIRQs();
	const unsigned long long timeBase = ReadTimeBase();
	u32 decrementer;
	asm volatile("mfdec %0" : "=r"(decrementer));
	const u16 audio = _dspReg[27];
	_dspReg[27] = audio & ~0x8000;	// stop the audio DMA
	u32 motor[4], chan;
	for (chan = 0; chan < 4; chan++)
	{
		motor[chan] = MotorCommand[chan];
		MotorCommand[chan] = 2;	// stop the rumble (hard stop)
	}
	asm volatile("dcbf 0,%0; sync" : : "b"(MotorCommand) : "memory");

	u32 exit = 0;
	MenuBooting = booting;
	Drawing = VideoSetup();
	if (Drawing)
	{
		ClearScreen();
		Command(CARDMENU_CMD_OPEN, 1000);
		DrawMenu(booting);

		u32 prev = Buttons();
		int state = MENU_IDLE;
		u32 heldSince = 0, repeatAt = 0;
		while (1)
		{
			const u32 now = Poll();
			const u32 pressed = now & ~prev;
			// Up+L+R: all three held, the last of them just pressed.
			const int erase = (now & BTN_ERASE) == BTN_ERASE && (prev & BTN_ERASE) != BTN_ERASE;
			prev = now;
			DrawLog();
			const u32 keys = pressed & BTN_KEYS;

			if (state == MENU_ERASE_LIST)
			{
				// Up and Down (held: again and again), Left and Right a page; A picks.
				u32 move = 4;
				if (pressed & BTN_UP)
					move = 0;
				else if (pressed & BTN_DOWN)
					move = 1;
				else if (pressed & BTN_LEFT)
					move = 2;
				else if (pressed & BTN_RIGHT)
					move = 3;
				if (move < 4)
					heldSince = repeatAt = Ticks();
				else if ((now & (BTN_UP | BTN_DOWN)) && !(now & (BTN_L | BTN_R)) &&
					Ticks() - heldSince > MS(REPEAT_DELAY) && Ticks() - repeatAt > MS(REPEAT_EVERY))
				{
					repeatAt = Ticks();
					move = (now & BTN_UP) ? 0 : 1;
				}
				if (move < 4)
					state = EraseState(CommandArg(CARDMENU_CMD_ERASE_MOVE, move, 1000));
				else if (keys & BTN_A)
					state = EraseState(Command(CARDMENU_CMD_ERASE_PICK, 10000));
				else if (keys & ~BTN_Z)
				{
					Command(CARDMENU_CMD_CANCEL, 1000);
					state = MENU_IDLE;
				}
				else
					continue;
				prev = Buttons();
				continue;
			}
			if (!erase && !keys)
				continue;

			if (state == MENU_DONE)
			{
				// The press after a dump or write only clears its log.
				Command(CARDMENU_CMD_CLEAR, 1000);
				state = MENU_IDLE;
				prev = Buttons();
				continue;
			}
			if (state == MENU_ERASE_SOURCE || state == MENU_ERASE_KIND)
			{
				// Z alone (on the way to Z+A or Z+B) and Up+L+R wait.
				if (!(keys & ~BTN_Z))
					continue;
				if ((keys & (BTN_A | BTN_B)) && (keys & (BTN_A | BTN_B)) != (BTN_A | BTN_B) &&
					!(keys & (BTN_X | BTN_Y | BTN_START)))
				{
					const u32 b = (keys & BTN_A) ? 0 : 1;
					if (state == MENU_ERASE_SOURCE)
						state = EraseState(CommandArg(CARDMENU_CMD_ERASE_SOURCE, b | ((now & BTN_Z) ? 2 : 0), 10000));
					else
						state = EraseState(CommandArg(CARDMENU_CMD_ERASE_KIND, b, 10000));
				}
				else
				{
					Command(CARDMENU_CMD_CANCEL, 1000);
					state = MENU_IDLE;
				}
				prev = Buttons();
				continue;
			}
			if (state == MENU_CONFIRM_ERASE)
			{
				if (erase)
				{
					// The kernel ends its log with "Press any button."
					const u32 seq = CTRL(CARDMENU_OFF_CMDSEQ) + 1;
					Command(CARDMENU_CMD_ERASE, 0);
					state = (CTRL(CARDMENU_OFF_ACKSEQ) == seq) ? MENU_DONE : MENU_IDLE;
				}
				else if (!keys)
					continue;
				else
				{
					Command(CARDMENU_CMD_CANCEL, 1000);
					state = MENU_IDLE;
				}
				prev = Buttons();
				continue;
			}
			if (state == MENU_CONFIRM_EXIT)
			{
				if (keys & BTN_B)
				{
					FadeOut();
					VideoBlack();
					exit = 1;
					break;
				}
				Command(CARDMENU_CMD_CANCEL, 1000);
				state = MENU_IDLE;
				prev = Buttons();
				continue;
			}
			if (state == MENU_CONFIRM_DUMP || state == MENU_CONFIRM_WRITE)
			{
				const u32 again = (state == MENU_CONFIRM_DUMP) ? BTN_X : BTN_Y;
				if (pressed & again)
				{
					// The kernel ends its log with "Press any button." (unless it stopped
					// answering: then the menu takes buttons straight away).
					const u32 cmd = (state == MENU_CONFIRM_DUMP) ? CARDMENU_CMD_DUMP : CARDMENU_CMD_WRITE;
					const u32 seq = CTRL(CARDMENU_OFF_CMDSEQ) + 1;
					Command(cmd, 0);
					state = (CTRL(CARDMENU_OFF_ACKSEQ) == seq) ? MENU_DONE : MENU_IDLE;
				}
				else
				{
					Command(CARDMENU_CMD_CANCEL, 1000);
					state = MENU_IDLE;
				}
				prev = Buttons();
				continue;
			}
			if (erase)
			{
				state = EraseState(Command(CARDMENU_CMD_ERASE_ASK, 1000));
				prev = Buttons();
				continue;
			}
			// A, or Start+Z as it opened.
			if ((pressed & BTN_A) ||
				((now & (BTN_START | BTN_Z)) == (BTN_START | BTN_Z) && (pressed & (BTN_START | BTN_Z))))
				break;
			if (pressed & BTN_B)
			{
				Command(CARDMENU_CMD_EXIT_ASK, 1000);
				state = MENU_CONFIRM_EXIT;
				prev = Buttons();
				continue;
			}
			if (pressed & BTN_X)
			{
				if (Command(CARDMENU_CMD_CHECK_DUMP, 10000) == 1)
					state = MENU_CONFIRM_DUMP;
			}
			else if (pressed & BTN_Y)
			{
				if (Command(CARDMENU_CMD_CHECK_WRITE, 10000) == 1)
					state = MENU_CONFIRM_WRITE;
			}
			prev = Buttons();
		}
	}
	if (exit)
		return 1;	// PADReadGC leaves the game (interrupts and audio stay off)

	// Don't hand the game the button that closed the menu.
	const u32 start = Ticks();
	while ((Buttons() & BTN_ANY) && Ticks() - start < MS(3000))
		Poll();
	// Then the game runs again at once: a card written here is shown to it as put back in.
	Command(CARDMENU_CMD_CLOSE, 1000);
	for (chan = 0; chan < 4; chan++)
	{
		PAD_BUTTONS(chan) = 0;
		MotorCommand[chan] = motor[chan];
	}
	asm volatile("dcbf 0,%0; sync" : : "b"(MotorCommand) : "memory");

	_dspReg[27] = audio;
	// About a frame later than the menu opened: no time passed for the game.
	WriteTimeBase(timeBase + MS(16));
	asm volatile("mtdec %0" : : "r"(decrementer));
	restoreIRQs(level);
	return 0;
}

u32 CardMenu(void)
{
	if (MenuOpen)
		return 0;	// PADRead called from the menu itself

	const u32 buttons = Buttons();
	int open = 0, booting = 0;

	// A game (re)booted: Start held during its first two seconds of controller reads.
	u32 boot = CTRL(CARDMENU_OFF_BOOT);
	if (boot == 1)
	{
		BootStart = Ticks();
		CTRL(CARDMENU_OFF_BOOT) = boot = 2;
	}
	if (boot == 2)
	{
		if (buttons & BTN_START)
			open = booting = 1;
		if (open || Ticks() - BootStart > MS(2000))
			CTRL(CARDMENU_OFF_BOOT) = 0;
	}

	// Start+Z held for half a second. The game doesn't see the two while they're held together.
	if ((buttons & (BTN_START | BTN_Z)) == (BTN_START | BTN_Z))
	{
		if (!ComboHeld)
		{
			ComboHeld = 1;
			ComboStart = Ticks();
		}
		else if (Ticks() - ComboStart > MS(500))
			open = 1;
		u32 chan;
		for (chan = 0; chan < 4; chan++)
			PAD_BUTTONS(chan) &= ~(BTN_START | BTN_Z);
	}
	else
		ComboHeld = 0;

	if (!open)
		return 0;
	ComboHeld = 0;
	MenuOpen = 1;
	const u32 ret = RunMenu(booting);
	MenuOpen = 0;
	return ret;
}
