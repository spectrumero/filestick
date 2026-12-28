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

// file_ops.c: system calls that take a path. These find the filesystem
// that the path is on, and call its implementation.

#include <stddef.h>
#include <sys/stat.h>
#include <errno.h>

#include "fd.h"
#include "filesystem.h"

// Call a filesystem operation on the filesystem that path is on
#define CALL_FS(func, path, ...) \
   Mount *mnt = mount_find(path); \
   if(!mnt) return -ENODEV; \
   if(!mnt->fsfunc->func) return -ENOSYS; \
   return mnt->fsfunc->func(mnt, path __VA_OPT__(,) __VA_ARGS__)

int SYS_unlink(const char *pathname)
{
   CALL_FS(fs_unlink, pathname);
}

int SYS_mkdir(const char *pathname, mode_t mode)
{
   CALL_FS(fs_mkdir, pathname, mode);
}

int SYS_stat(const char *pathname, struct stat *statbuf)
{
   CALL_FS(fs_stat, pathname, statbuf);
}

int SYS_fsinfo(const char *pathname, struct fs_info *info)
{
   CALL_FS(fs_fsinfo, pathname, info);
}

int SYS_rename(const char *oldpath, const char *newpath)
{
   // Files can't be moved to another filesystem by renaming them
   Mount *newmnt = mount_find(newpath);
   if(!newmnt) return -ENODEV;
   if(mount_find(oldpath) != newmnt) return -EXDEV;

   CALL_FS(fs_rename, oldpath, newpath);
}

int SYS_chdir(const char *pathname)
{
   Mount *mnt = mount_find(pathname);
   if(!mnt) return -ENODEV;
   if(!mnt->fsfunc->fs_chdir) return -ENOSYS;

   int rc = mnt->fsfunc->fs_chdir(mnt, pathname);
   if(rc == 0)
      mount_set_current(mnt);

   return rc;
}

int fileio_open(const char *path, int flags, mode_t mode)
{
   Mount *mnt = mount_find(path);
   if(!mnt) return -ENODEV;
   if(!mnt->fsfunc->fs_open) return -ENOSYS;

   int fdnum;
   FD *fd = fd_alloc(&fdnum);
   if(!fd)
      return -EMFILE;

   int rc = mnt->fsfunc->fs_open(mnt, path, flags, mode, fd);
   if(rc < 0) {
      fd_dealloc(fd);
      return rc;
   }

   return fdnum;
}
