#ifndef __IOS_BASE_H__
#define __IOS_BASE_H__

/* Nintendont builds its IOS from stock IOS58: the kernel, patched, and the modules
 * of the title it boots. With fakemote (github.com/itskobold/fakemote), slot 58
 * holds a d2x cIOS, which Nintendont can't use: its kernel isn't a shared content
 * (LoadKernel can't find it) and its modules need d2x's kernel. Slot 200 then
 * holds IOS58 v6176 with fakemote added and OH1 patched for it, in the WAD
 * (fakemote's tools/friiv_ios.py, as for Friivolution): stock kernel, stock
 * modules. When it's installed, the loader moves to it (keeping AHB access)
 * and boots the patched kernel with its modules; else IOS58 as before. */
#define IOS_BASE_COPY_SLOT	200

/* The revision that IOS is booted with (any; the loader waits for it, nothing
 * else reads it). fakemote checks for it: with no title running, it's
 * Nintendont, and a DS4 gets a Classic Controller. Keep in step with
 * fakemote's source/input_device.c. */
#define IOS_BASE_NINTENDONT_REVISION	0x4E44	/* "ND" */

#endif
