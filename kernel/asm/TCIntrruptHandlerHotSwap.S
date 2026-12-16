#include <asm.h>
.include "constants.inc"

TCIntrruptHandlerHotSwap:
	#original instruction
	stw		r0,	4(%sp)

	# Memory card hot swapping: IRQs (EXI, TC and EXT) of a slot on its real card
	# (channel 0: 9-11, channel 1: 12-14) must not clear a virtual IRQ.
	cmpwi	r3,	9
	blt		virtual_irq
	cmpwi	r3,	14
	bgt		virtual_irq
	lis		r8,	EXI_HOTSWAP@h
	lwz		r0,	EXI_HOTSWAP@l(r8)
	cmpwi	r3,	12
	blt		slot_a
	srwi	r0,	r0,	1
slot_a:
	andi.	r0,	r0,	1
	bnelr
virtual_irq:
	li		r0,	0
	lis		r8,	INT_BASE@h
	stw		r0,	EXI_INT@l(r8)
	blr
