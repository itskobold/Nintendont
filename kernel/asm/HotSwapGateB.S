#include <asm.h>
.include "constants.inc"

# Memory card hot swapping: replaces the Slot B status load in __OSDispatchInterrupt
# (lis r3,0xCC00 / addi r3,r3,0x6800 / lwz r4,0x14(r3)).
# On its real card, the slot's status is the hardware's. On its virtual card, it is the
# synthetic status word, which is only valid while a virtual EXI IRQ is pending, so
# physical IRQs of the other slot don't dispatch a stale one.
# While the virtual card is hidden (the slot switching to its real card), the SDK's card
# detection for the slot restarts, as for an empty slot, so the real card is read as a
# new card.
# Only r3, r4 and cr0 are changed; the caller recomputes r3 and cr0.
#out
#	r3	0xC0000000 or 0xCD800000
#	r4	Slot B status or 0
HotSwapGateB:
	lis		r3,	EXI_HOTSWAP@h
	lwz		r4,	EXI_HOTSWAP@l(r3)
	andi.	r4,	r4,	0x0200
	beq		visible
	lis		r3,	0x8000
	li		r4,	0
	stw		r4,	0x30C4(r3)
	lis		r3,	EXI_HOTSWAP@h
visible:
	lwz		r4,	EXI_HOTSWAP@l(r3)
	andi.	r4,	r4,	2
	beq		virtual
	lis		r3,	0xCD80
	lwz		r4,	0x6814(r3)
	blr
virtual:
	lis		r3,	INT_BASE@h
	lwz		r4,	EXI_INT@l(r3)
	lis		r3,	0xC000
	cmpwi	r4,	0
	beqlr
	lwz		r4,	0x14(r3)
	blr
