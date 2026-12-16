// Nintendont (kernel): the memory card menu's work. See common/include/CardMenu.h.
#ifndef __CARDTOOL_H__
#define __CARDTOOL_H__

// Run the menu's commands; call from the kernel's loop.
void CardToolUpdate(void);
// A game (re)booted: the menu looks for Start being held.
void CardToolGameBooted(void);

#endif /* __CARDTOOL_H__ */
