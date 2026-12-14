#ifndef __IOS_BASE_H__
#define __IOS_BASE_H__

/* Nintendont builds its IOS from stock IOS58: its kernel, patched, and its modules.
 * When slot 58 holds a cIOS (d2x with extra modules, for homebrew), a copy of stock
 * IOS58 installed in this slot is used instead. Its contents are IOS58's, shared, so
 * it takes almost no room; everything else still sees the IOS as IOS58. */
#define IOS_BASE_COPY_SLOT	158

#endif
