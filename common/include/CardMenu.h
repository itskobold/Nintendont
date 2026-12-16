/* Nintendont: the memory card menu.

   Hold Start while a game boots (or resets), or Start+Z during play, to open it:
     A  resume the game          B  return to the loader (WiiFlow)
     X  dump the real memory cards to the USB drive
     Y  write the newest dumps back to the real memory cards
     Up+L+R  erase saves (one, or all) from a real card or a virtual one

   The PPC side (loader/source/ppc/CardMenu) freezes the game, shows the menu over its picture
   and reads the controllers through PADReadGC; the kernel (kernel/CardTool.c) does the card
   and file work and writes the menu's log. The loader sets it up only while memory card hot
   swapping is on (NIN_CFG_CARD_HOTSWAP). */

#ifndef __CARDMENU_H__
#define __CARDMENU_H__

#define CARDMENU_MAGIC		0x434D4E55	// "CMNU": the menu is installed
#define CARDMENU_CODE		0x93030000	// the PPC code (entry point)
#define CARDMENU_CODE_SIZE	0x6000
#define CARDMENU_CTRL		0x93037000	// the shared block below (PPC, cached)
#define CARDMENU_CTRL_SIZE	0x400

/* The shared block: each part is written by one side only, a cache line apiece. */
#define CARDMENU_OFF_MAGIC	0x00	// loader: CARDMENU_MAGIC
#define CARDMENU_OFF_CMD	0x20	// PPC: the command
#define CARDMENU_OFF_CMDSEQ	0x24	// PPC: counts the commands sent
#define CARDMENU_OFF_ARG	0x28	// PPC: the command's argument (ERASE_SOURCE, ERASE_KIND, ERASE_MOVE)
#define CARDMENU_OFF_ACKSEQ	0x40	// kernel: the command finished (== CMDSEQ)
#define CARDMENU_OFF_RESULT	0x44	// kernel: the command's result
#define CARDMENU_OFF_LOGSEQ	0x48	// kernel: counts the log's changes
#define CARDMENU_OFF_BOOT	0x60	// kernel 1: a game (re)booted; PPC: 2 while it looks for Start, then 0
#define CARDMENU_OFF_LOG	0x100	// kernel: the log, CARDMENU_LOG_LINES lines of CARDMENU_LOG_COLS

#define CARDMENU_LOG_LINES	6
#define CARDMENU_LOG_COLS	40	// with the terminating 0; up to 36 characters are shown

enum {
	CARDMENU_CMD_NONE = 0,
	CARDMENU_CMD_OPEN,		// the menu opened
	CARDMENU_CMD_CHECK_DUMP,	// X: what would be dumped; result 1 if anything
	CARDMENU_CMD_DUMP,		// X again
	CARDMENU_CMD_CHECK_WRITE,	// Y: what would be written; result 1 if anything
	CARDMENU_CMD_WRITE,		// Y again
	CARDMENU_CMD_CANCEL,		// another button instead
	CARDMENU_CMD_CLOSE,		// the game resumes
	CARDMENU_CMD_CLEAR,		// a button after a dump or write: clear the log
	CARDMENU_CMD_ERASE_ASK,		// Up+L+R: which card?
	CARDMENU_CMD_ERASE_SOURCE,	// A or B (+2 with Z: a virtual card), the slot
	CARDMENU_CMD_ERASE_KIND,	// a virtual card: A main (0) or B hack (1) cards
	CARDMENU_CMD_ERASE_MOVE,	// in a list: Up (0), Down (1), Left (2, a page up), Right (3)
	CARDMENU_CMD_ERASE_PICK,	// in a list: A
	CARDMENU_CMD_ERASE,		// Up+L+R again
	CARDMENU_CMD_EXIT_ASK,		// B: leave the game? (B again leaves)
};

/* The erase commands' result: what the menu waits for next. */
enum {
	CARDMENU_ERASE_NONE = 0,	// nothing (cancelled): the menu
	CARDMENU_ERASE_SOURCE,		// A, B, Z+A or Z+B
	CARDMENU_ERASE_KIND,		// A or B
	CARDMENU_ERASE_LIST,		// Up, Down, Left, Right, A; B cancels
	CARDMENU_ERASE_CONFIRM,		// Up+L+R
	CARDMENU_ERASE_DONE,		// any button clears the log
};

#endif /* __CARDMENU_H__ */
