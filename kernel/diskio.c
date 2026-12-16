/*-----------------------------------------------------------------------*/
/* Low level disk I/O module skeleton for FatFs     (C)ChaN, 2016        */
/*-----------------------------------------------------------------------*/
/* If a working storage control module is available, it should be        */
/* attached to the FatFs via a glue function rather than modifying it.   */
/* This is an example of glue functions to attach various exsisting      */
/* storage control modules to the FatFs module with a defined API.       */
/*-----------------------------------------------------------------------*/

#include "diskio.h"
#include "string.h"
#include "debug.h"
#include "Config.h"

#include "SDI.h"
#include "usbstorage.h"
#include "alloc.h"
#include "common.h"

extern bool access_led;
u32 s_size;	// Sector size.
u32 s_cnt;	// Sector count.


/*-----------------------------------------------------------------------*/
/* Get Drive Status                                                      */
/*-----------------------------------------------------------------------*/
DSTATUS disk_status (
	BYTE pdrv		/* Physical drive nmuber to identify the drive */
)
{
	return RES_OK;
}



/*-----------------------------------------------------------------------*/
/* Inidialize a Drive                                                    */
/*-----------------------------------------------------------------------*/

DSTATUS disk_initialize (
	BYTE pdrv				/* Physical drive nmuber to identify the drive */
)
{
	/* Nintendont initializes devices outside of FatFS. */
	return RES_OK;
}



/*-----------------------------------------------------------------------*/
/* Read Sector(s) [SD card]                                              */
/*-----------------------------------------------------------------------*/

DRESULT disk_read_sd (
	BYTE pdrv,		/* Physical drive nmuber to identify the drive */
	BYTE *buff,		/* Data buffer to store read data */
	DWORD sector,	/* Start sector in LBA */
	UINT count		/* Number of sectors to read */
)
{
	s32 Retry=10;

	//turn on drive led
	if (access_led) set32(HW_GPIO_OUT, GPIO_SLOT_LED);

	while(1)
	{
		if( sdio_ReadSectors( sector, count, buff ) )
			break;

		Retry--;
		if( Retry < 0 )
		{
			//turn off drive led
			if (access_led) clear32(HW_GPIO_OUT, GPIO_SLOT_LED);
			return RES_ERROR;
		}
	}

	//turn off drive led
	if (access_led) clear32(HW_GPIO_OUT, GPIO_SLOT_LED);

	return RES_OK;
}



/*-----------------------------------------------------------------------*/
/* Write Sector(s) [SD card]                                             */
/*-----------------------------------------------------------------------*/

DRESULT disk_write_sd (
	BYTE pdrv,			/* Physical drive nmuber to identify the drive */
	const BYTE *buff,	/* Data to be written */
	DWORD sector,		/* Start sector in LBA */
	UINT count			/* Number of sectors to write */
)
{
	//turn on drive led
	if (access_led) set32(HW_GPIO_OUT, GPIO_SLOT_LED);

	if( sdio_WriteSectors( sector, count, buff ) < 0 )
	{
		//turn off drive led
		if (access_led) clear32(HW_GPIO_OUT, GPIO_SLOT_LED);
		return RES_ERROR;
	}

	//turn off drive led
	if (access_led) clear32(HW_GPIO_OUT, GPIO_SLOT_LED);

	return RES_OK;
}



/*-----------------------------------------------------------------------*/
/* Read Sector(s) [USB storage]                                          */
/*-----------------------------------------------------------------------*/

DRESULT disk_read_usb (
	BYTE pdrv,		/* Physical drive nmuber to identify the drive */
	BYTE *buff,		/* Data buffer to store read data */
	DWORD sector,	/* Sector address in LBA */
	UINT count		/* Number of sectors to read */
)
{
	//turn on drive led
	if (access_led) set32(HW_GPIO_OUT, GPIO_SLOT_LED);

	if(USBStorage_ReadSectors(sector, count, buff) != 1)
	{
		//turn off drive led
		if (access_led) clear32(HW_GPIO_OUT, GPIO_SLOT_LED);
		dbgprintf("USB:Failed to read from USB device... Sector: %d Count: %d dst: %p\r\n", sector, count, buff);
		return RES_ERROR;
	}

	//turn off drive led
	if (access_led) clear32(HW_GPIO_OUT, GPIO_SLOT_LED);

	return RES_OK;
}



/*-----------------------------------------------------------------------*/
/* Write Sector(s) [USB storage]                                         */
/*-----------------------------------------------------------------------*/

DRESULT disk_write_usb (
	BYTE pdrv,			/* Physical drive nmuber to identify the drive */
	const BYTE *buff,	/* Data to be written */
	DWORD sector,		/* Sector address in LBA */
	UINT count			/* Number of sectors to write */
)
{
	//turn on drive led
	if (access_led) set32(HW_GPIO_OUT, GPIO_SLOT_LED);

	if(USBStorage_WriteSectors(sector, count, buff) != 1)
	{
		//turn off drive led
		if (access_led) clear32(HW_GPIO_OUT, GPIO_SLOT_LED);

		dbgprintf("USB: Failed to write to USB device... Sector: %d Count: %d dst: %p\r\n", sector, count, buff);
		return RES_ERROR;
	}

	//turn off drive led
	if (access_led) clear32(HW_GPIO_OUT, GPIO_SLOT_LED);

	return RES_OK;
}


/*-----------------------------------------------------------------------*/
/* Miscellaneous Functions                                               */
/*-----------------------------------------------------------------------*/

static DWORD dev0_usb = 0;	// volume 0 (the game's device) is USB storage

DRESULT disk_ioctl (
	BYTE pdrv,		/* Physical drive nmuber (0..) */
	BYTE cmd,		/* Control code */
	void *buff		/* Buffer to send/receive control data */
)
{
	// s_size is the USB drive's sector size; the SD card's is always 512 bytes.
	if(cmd == GET_SECTOR_SIZE)
		*(WORD*)buff = (pdrv == 0 && !dev0_usb) ? PAGE_SIZE512 : s_size;

	return RES_OK;
}


// Get the current system time as a FAT timestamp. (newlib's gmtime() wants a 64-bit time_t:
// SecondsToDate() instead.)
DWORD get_fattime(void)
{
	DateTime dt;
	SecondsToDate(GetCurrentTime(), &dt);
	DWORD ret =
		((DWORD)(dt.year - 1980) << 25)
		| ((DWORD)dt.month << 21)
		| ((DWORD)dt.day  << 16)
		| ((DWORD)dt.hour << 11)
		| ((DWORD)dt.minute << 5)
		| ((DWORD)dt.second >> 1);
	return ret;
}


/*-----------------------------------------------------------------------*/
/* Nintendont kernel: Device type selection.                             */
/*-----------------------------------------------------------------------*/

/* Volume 0 is the game's device (SD or USB); volume 1, when mounted, is always USB storage
   (the memory cards, NIN_CFG_SAVES_USB, while the game is on the SD card). */
static DiskReadFunc dev0_read;
static DiskWriteFunc dev0_write;

static DRESULT disk_read_vol(BYTE pdrv, BYTE *buff, DWORD sector, UINT count)
{
	return pdrv == 1 ? disk_read_usb(pdrv, buff, sector, count) : dev0_read(pdrv, buff, sector, count);
}

static DRESULT disk_write_vol(BYTE pdrv, const BYTE *buff, DWORD sector, UINT count)
{
	return pdrv == 1 ? disk_write_usb(pdrv, buff, sector, count) : dev0_write(pdrv, buff, sector, count);
}

DiskReadFunc disk_read = disk_read_vol;
DiskWriteFunc disk_write = disk_write_vol;
void SetDiskFunctions(DWORD usb)
{
	dev0_usb = (usb == 1);
	if(usb == 1)
	{
		dev0_read = disk_read_usb;
		dev0_write = disk_write_usb;
	}
	else
	{
		dev0_read = disk_read_sd;
		dev0_write = disk_write_sd;
	}
}
