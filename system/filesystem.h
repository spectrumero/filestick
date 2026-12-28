#ifndef FILESYSTEM_H
#define FILESYSTEM_H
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
#include <stdint.h>
#include <stdbool.h>
#include <sys/dirent.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/fsinfo.h>

#include "fd.h"

#define MAX_MOUNTS      4
#define MAX_DRIVE_NAME  8        // including the terminator
#define MAX_MOUNT_SRC   32       // including the terminator
#define MAX_DHND        8        // open directories

struct _FSfunction;

// A mounted filesystem. Paths select one with a drive prefix, so the mount
// with the drive name "1" is used for "1:/dir/file".
typedef struct {
   char  drive[MAX_DRIVE_NAME];        // without the colon, empty = unused
   char  src[MAX_MOUNT_SRC];           // what was mounted, e.g. "sd"
   const struct _FSfunction *fsfunc;
   void  *data;                        // for use by the filesystem
} Mount;

// Filesystem operations. These return 0 or a negative errno. Any that a
// filesystem doesn't support can be left as NULL.
//
// Paths are passed exactly as the user gave them, so they still have the
// drive prefix if there was one. A path without one is relative to the
// filesystem's own current directory.
typedef struct _FSfunction {
   // Must call mount_attach to add the filesystem to the mount table.
   // target may be NULL.
   int (*fs_mount)(const char *src, const char *target,
                   unsigned long mountflags, const void *data);
   // The mount table entry is removed if this succeeds.
   int (*fs_umount)(Mount *mnt);

   // Open a file. On success this must set fd->fdfunc. The caller
   // allocates the fd, and deallocates it on failure.
   int (*fs_open)(Mount *mnt, const char *path, int flags, mode_t mode, FD *fd);

   int (*fs_unlink)(Mount *mnt, const char *path);
   int (*fs_mkdir)(Mount *mnt, const char *path, mode_t mode);
   int (*fs_rename)(Mount *mnt, const char *oldpath, const char *newpath);
   int (*fs_stat)(Mount *mnt, const char *path, struct stat *statbuf);
   int (*fs_fsinfo)(Mount *mnt, const char *path, struct fs_info *info);
   int (*fs_chdir)(Mount *mnt, const char *path);

   // dh is the directory handle number, 0 to MAX_DHND - 1. It can be used
   // to index the filesystem's own directory state.
   int (*fs_opendir)(Mount *mnt, const char *path, int dh);
   int (*fs_readdir)(int dh, struct dirent *d);
   int (*fs_closedir)(int dh);
} FSfunction;

// Mount table
int mount_attach(const char *drive, const char *src, const FSfunction *fsfunc,
                 void *data);
Mount *mount_find(const char *path);
void mount_set_current(const Mount *mnt);
const char *path_skip_drive(const char *path);

void init_dirs(void);

// System calls
int SYS_mount(const char *src, const char *target, const char *fstype,
              unsigned long mountflags, const void *data);
int SYS_umount(const char *target);

int SYS_opendir(const char *path);
int SYS_closedir(int dh);
int SYS_readdir(int dh, struct dirent *d);

int SYS_unlink(const char *pathname);
int SYS_rename(const char *oldpath, const char *newpath);
int SYS_mkdir(const char *pathname, mode_t mode);
int SYS_stat(const char *pathname, struct stat *statbuf);
int SYS_fsinfo(const char *pathname, struct fs_info *info);
int SYS_chdir(const char *pathname);

// Open a file on whichever filesystem the path is on
int fileio_open(const char *path, int flags, mode_t mode);

// File i/o on open FatFS files
void init_fileio(void);
ssize_t fileio_read(int fd, void *buf, size_t count);
ssize_t fileio_write(int fd, const void *buf, size_t count);
int fileio_close(int fd);
off_t fileio_lseek(int fd, off_t offset, int whence);
int fileio_fstat(int fd, struct stat *statbuf);

// Automount/mount at start
bool sd_insert_mount();

#endif

