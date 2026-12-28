/*
;The MIT License
;
;Copyright (c) 2024 Dylan Smith
;
;Permission is hereby granted, free of charge, to any person obtaining a copy
;of this software and associated documentation files (the "Software"), to deal
;in the Software without restriction, including without limitation the rights
;to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
;copies of the Software, and to permit persons to whom the Software is
;furnished to do so, subject to the following conditions:
;
;The above copyright notice and this permission notice shall be included in
;all copies or substantial portions of the Software.
;
;THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
;IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
;FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
;AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
;LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
;OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
;THE SOFTWARE.
*/

// fatfs.c: the FatFS filesystem. This implements the filesystem operations
// table for FatFS, other than on open files, which is in file.c.
//
// FatFS deals with the drive prefix itself, so paths are passed as they are.

#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <errno.h>
#include <sys/stat.h>

#include "fatfs.h"
#include "cust_errno.h"
#include "devices.h"
#include "printk.h"
#include "flashdisc.h"
#include "strlcpy.h"

static FATFS sdfs;         // FatFS filesystem SD card TODO: array of these
static FATFS flashfs;      // internal flash

static DIR dirs[MAX_DHND]; // indexed by directory handle
static FILINFO dirinfo;    // for readdir, too big for the stack

//----------------------------------------------------------------------
// Mounting. The drive number is fixed for each device.
static int fatfs_mount(const char *src, const char *target,
                       unsigned long mountflags, const void *data)
{
   FATFS *fs;
   TCHAR *drive;
   if(!strcmp(src, "sd")) {
      fs = &sdfs;
      drive = "1:";
   }
   else if(!strcmp(src, "flash")) {
      fs = &flashfs;
      drive = "0:";
   }
   else
      return -EINVAL;

   int rc = mount_attach(drive, src, &fatfs_func, fs);
   if(rc < 0)
      return rc;

   // If this fails the drive stays attached, because FatFS tries again to
   // mount it whenever it's accessed. This is how a card that's inserted
   // after startup gets mounted.
   return fatfs_to_errno(f_mount(fs, drive, 1));
}

static int fatfs_umount(Mount *mnt)
{
   bool flash = mnt->data == &flashfs;
   FRESULT res = f_unmount(flash ? "0:" : "1:");

   // close the flash device
   if(flash && res == FR_OK)
      intflash_release();

   return fatfs_to_errno(res);
}

//----------------------------------------------------------------------
// Mount on card insert and startup
// Returns true if the SD card filesystem was mounted.
bool sd_insert_mount()
{
   volatile uint32_t *sd_slot = (uint32_t *)(DEV_BASE + OFFS_SD_DETECT);
/*
   // SD card present?
#ifdef SD_DET_POSITIVE
  // if(*sd_slot & 2) {
#else
  // if(*sd_slot & 2 == false) {
#endif
      printk("SD card present\n");
      FRESULT res = f_mount(&sdfs, "1:", 1);

      if(res == FR_OK) {
         printk("Mounted SD card\n");
         return true;
      }

      printk("SD mount failed, code=%d\n", res);
   //}*/
   return false;
}

//----------------------------------------------------------------------
// Operations on paths
static int fatfs_unlink(Mount *mnt, const char *pathname)
{
   FRESULT res = f_unlink(pathname);
   return fatfs_to_errno(res);
}

static int fatfs_mkdir(Mount *mnt, const char *pathname, mode_t mode)
{
   FRESULT res = f_mkdir(pathname);
   return fatfs_to_errno(res);
}

static int fatfs_rename(Mount *mnt, const char *oldpath, const char *newpath)
{
   FRESULT res = f_rename(oldpath, newpath);

   // FatFS won't overwrite with a rename, make it work more like posix
   if(res == FR_EXIST) {
       f_unlink(newpath);
       res = f_rename(oldpath, newpath);
   }
   return fatfs_to_errno(res);
}

static int fatfs_fsinfo(Mount *mnt, const char *pathname, struct fs_info *info)
{
   FATFS *fs;
   DWORD nfree;

   FRESULT res = f_getfree(pathname, &nfree, &fs);
   if(res == FR_OK) {
      info->cluster_bytes = (uint32_t)fs->csize * FF_MAX_SS;
      info->total_clusters = fs->n_fatent - 2;
      info->free_clusters = nfree;
   }
   return fatfs_to_errno(res);
}

static int fatfs_chdir(Mount *mnt, const char *pathname)
{
   FRESULT res = f_chdir(pathname);

   // Keep the FatFS current drive the same as the system's. This does
   // nothing if there's no drive in the path.
   if(res == FR_OK)
      res = f_chdrive(pathname);

   return fatfs_to_errno(res);
}

static int fatfs_stat(Mount *mnt, const char *pathname, struct stat *statbuf)
{
   FILINFO fno;
   memset(statbuf, 0, sizeof(struct stat));

   FRESULT res = f_stat(pathname, &fno);
   if(res == FR_OK) {
      statbuf->st_size = fno.fsize;
      if(fno.fattrib & AM_DIR) statbuf->st_mode = S_IFDIR;
      else                     statbuf->st_mode = S_IFREG;

      if(fno.fattrib & AM_RDO) statbuf->st_mode |= S_IRUSR;
      else                     statbuf->st_mode |= (S_IRUSR|S_IWUSR);

      // TODO: timestamps
   }
   return fatfs_to_errno(res);
}

//----------------------------------------------------------------------
// Directories
static int fatfs_opendir(Mount *mnt, const char *path, int dh)
{
   return fatfs_to_errno(f_opendir(&dirs[dh], path));
}

static int fatfs_readdir(int dh, struct dirent *d)
{
   FRESULT res = f_readdir(&dirs[dh], &dirinfo);
   if(res == FR_OK) {
      strlcpy(d->d_name, dirinfo.fname, sizeof(d->d_name));
      d->d_isdir = dirinfo.fattrib & AM_DIR;
      d->d_size = dirinfo.fsize;
   }

   return fatfs_to_errno(res);
}

static int fatfs_closedir(int dh)
{
   return fatfs_to_errno(f_closedir(&dirs[dh]));
}

//----------------------------------------------------------------------
// Convert results to standard errno types
int fatfs_to_errno(FRESULT res) {
   switch(res) {
      case FR_OK:
         return 0;
      case FR_DISK_ERR:
         return -EIO;
      case FR_NO_FILE:
         return -ENOENT;
      case FR_NO_PATH:
         return -ENOENT;
      case FR_NOT_ENOUGH_CORE:
         return -ENOMEM;
      case FR_TOO_MANY_OPEN_FILES:
         return -EMFILE;
      case FR_EXIST:
         return -EEXIST;
      case FR_WRITE_PROTECTED:
         return -EROFS;
      default:
         return -(res + EFATFS_START);
   }
}

const FSfunction fatfs_func = {
   .fs_mount         = fatfs_mount,
   .fs_umount        = fatfs_umount,
   .fs_open          = fatfs_open,
   .fs_unlink        = fatfs_unlink,
   .fs_mkdir         = fatfs_mkdir,
   .fs_rename        = fatfs_rename,
   .fs_stat          = fatfs_stat,
   .fs_fsinfo        = fatfs_fsinfo,
   .fs_chdir         = fatfs_chdir,
   .fs_opendir       = fatfs_opendir,
   .fs_readdir       = fatfs_readdir,
   .fs_closedir      = fatfs_closedir
};
