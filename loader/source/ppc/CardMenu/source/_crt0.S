	# The memory card menu: PADReadGC calls the entry point (CARDMENU_CODE) after each read.
	.extern CardMenu

	.globl __start
__start:
	b CardMenu

	.globl disableIRQs
disableIRQs:
	mfmsr 3
	rlwinm 4,3,0,17,15
	mtmsr 4
	extrwi 3,3,1,16
	blr

	.globl restoreIRQs
restoreIRQs:
	cmpwi 3,0
	mfmsr 4
	beq doRestDisable
	ori 5,4,0x8000
	b restoreSetVal
doRestDisable:
	rlwinm 5,4,0,17,15
restoreSetVal:
	mtmsr 5
	extrwi 3,4,1,16
	blr
