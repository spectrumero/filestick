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

// mount.c: the mount table, and the mount and umount system calls

#include <stddef.h>
#include <errno.h>
#include <string.h>

#include "filesystem.h"
#include "fatfs.h"
#include "netfs.h"
#include "strlcpy.h"

// Filesystem types that can be mounted
static const struct {
   const char        *name;
   const FSfunction  *fsfunc;
} fstypes[] = {
   { .name = "fatfs",   .fsfunc = &fatfs_func },
   { .name = "netfs",   .fsfunc = &netfs_func },
   { .name = NULL }
};

static Mount mounts[MAX_MOUNTS];

// Drive used for paths without a drive prefix. This is a name rather than a
// pointer to the mount so it's still valid if the drive is remounted.
static char current_drive[MAX_DRIVE_NAME] = "0";

//----------------------------------------------------------------------
// Length of the drive name at the start of a path, 0 if there isn't one.
static size_t drive_len(const char *path)
{
   for(size_t i = 0; path[i] && path[i] != '/'; i++) {
      if(path[i] == ':') return i;
   }
   return 0;
}

//----------------------------------------------------------------------
// The part of a path after any drive prefix
const char *path_skip_drive(const char *path)
{
   size_t len = drive_len(path);
   return len ? path + len + 1 : path;
}

//----------------------------------------------------------------------
// Find a mount from its drive name, which needn't be terminated.
static Mount *find_drive(const char *drive, size_t len)
{
   if(len == 0 || len >= MAX_DRIVE_NAME) return NULL;

   for(int i = 0; i < MAX_MOUNTS; i++) {
      if(!strncmp(mounts[i].drive, drive, len) && mounts[i].drive[len] == 0)
         return &mounts[i];
   }
   return NULL;
}

//----------------------------------------------------------------------
// Find the mount that a path is on. Returns NULL if nothing is mounted there.
Mount *mount_find(const char *path)
{
   size_t len = drive_len(path);
   if(len > 0)
      return find_drive(path, len);

   return find_drive(current_drive, strlen(current_drive));
}

//----------------------------------------------------------------------
// Set the drive used for paths that don't have a drive prefix
void mount_set_current(const Mount *mnt)
{
   strlcpy(current_drive, mnt->drive, sizeof(current_drive));
}

//----------------------------------------------------------------------
// Add a filesystem to the mount table. The drive is a name and a colon,
// such as "1:". Attaching a drive again is allowed if it has the same type of
// filesystem, and replaces it, so that a changed SD card can be remounted.
int mount_attach(const char *drive, const char *src, const FSfunction *fsfunc,
                 void *data)
{
   size_t len = drive_len(drive);
   if(len == 0 || len >= MAX_DRIVE_NAME || strlen(src) >= MAX_MOUNT_SRC)
      return -EINVAL;

   Mount *mnt = find_drive(drive, len);
   if(mnt && mnt->fsfunc != fsfunc)
      return -EBUSY;

   for(int i = 0; !mnt && i < MAX_MOUNTS; i++) {
      if(mounts[i].drive[0] == 0) mnt = &mounts[i];
   }
   if(!mnt)
      return -ENOMEM;

   memcpy(mnt->drive, drive, len);
   mnt->drive[len] = 0;
   strlcpy(mnt->src, src, sizeof(mnt->src));
   mnt->fsfunc = fsfunc;
   mnt->data = data;
   return 0;
}

//----------------------------------------------------------------------
// Implements the mount syscall
int SYS_mount(const char *src, const char *target, const char *fstype,
              unsigned long mountflags, const void *data)
{
   for(int i = 0; fstypes[i].name; i++) {
      if(!strcmp(fstypes[i].name, fstype))
         return fstypes[i].fsfunc->fs_mount(src, target, mountflags, data);
   }

   return -EINVAL;
}

//----------------------------------------------------------------------
// Implements the umount syscall. The target is either what was mounted
// (e.g. "sd") or the drive (e.g. "1:" or "1").
int SYS_umount(const char *target)
{
   size_t len = drive_len(target);
   Mount *mnt = find_drive(target, len ? len : strlen(target));

   for(int i = 0; !mnt && i < MAX_MOUNTS; i++) {
      if(mounts[i].drive[0] && !strcmp(mounts[i].src, target))
         mnt = &mounts[i];
   }

   if(!mnt)
      return -EINVAL;

   int rc = mnt->fsfunc->fs_umount(mnt);
   if(rc == 0)
      memset(mnt, 0, sizeof(Mount));

   return rc;
}
