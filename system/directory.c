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

// Directory access syscalls. These allocate the directory handles, and call
// the implementation for the filesystem that the directory is on.

#include <stddef.h>
#include <errno.h>
#include <sys/dirent.h>

#include "filesystem.h"

// Filesystem each open directory is on, NULL if the handle is free
static const FSfunction *dhnd[MAX_DHND];

//--------------------------------------------------
// Do any required initialization.
void init_dirs() 
{
   for(int i = 0; i < MAX_DHND; i++)
      dhnd[i] = NULL;
}

//-------------------------------------------------
// Allocate a directory handle and open a dir.
int SYS_opendir(const char *path)
{
   Mount *mnt = mount_find(path);
   if(!mnt) return -ENODEV;
   if(!mnt->fsfunc->fs_opendir) return -ENOSYS;

   for(int i = 0; i < MAX_DHND; i++) {
      if(dhnd[i] == NULL) {
         int rc = mnt->fsfunc->fs_opendir(mnt, path, i);
         if(rc < 0) return rc;

         dhnd[i] = mnt->fsfunc;
         return i;            // directory handle number
      }
   }

   return -ENFILE;
}

//------------------------------------------------
// Close dir and deallocate handle. As with files, the handle is
// deallocated even if there's an error, e.g. if the filesystem was unmounted.
int SYS_closedir(int dh)
{
   if(dh < 0 || dh >= MAX_DHND || dhnd[dh] == NULL) return -EBADF;

   int rc = dhnd[dh]->fs_closedir(dh);
   dhnd[dh] = NULL;
   return rc;
}

//------------------------------------------------
// Read a dir.
int SYS_readdir(int dh, struct dirent *d)
{
   if(dh < 0 || dh >= MAX_DHND || dhnd[dh] == NULL) return -EBADF;

   return dhnd[dh]->fs_readdir(dh, d);
}

