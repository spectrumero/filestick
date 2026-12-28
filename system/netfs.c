/*
;The MIT License
;
;Copyright (c) 2026 Dylan Smith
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

// netfs.c: client for Acorn compatible Econet file servers. The protocol is
// described in FS-PROTOCOL.md, chapter 10 of the SJ Research MDFS manual,
// and aund/src/fs_proto.h.
//
// Paths are converted to the server's format: / separates directories and
// .. is the parent, so /dir/../file.txt becomes $.dir.^.file/txt. As in
// aund, the server's / is the same as our dot.

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/econet.h>

#include "netfs.h"
#include "fd.h"
#include "kmalloc.h"
#include "raw_econet.h"
#include "strlcpy.h"
#include "time.h"

#define MAX_SERVERS     2
#define MAX_NAME        10       // longest name the protocol allows

// Econet ports
#define PORT_COMMAND    0x99     // on the server
#define PORT_REPLY      0x90
#define PORT_DATA       0x91     // data from the server, or its acks of ours

// Function codes
#define FN_CLI          0
#define FN_EXAMINE      3
#define FN_OPEN         6
#define FN_CLOSE        7
#define FN_GETBYTES     10
#define FN_PUTBYTES     11
#define FN_GET_ARGS     12
#define FN_SET_ARGS     13
#define FN_GET_INFO     18
#define FN_DELETE       20
#define FN_LOGOFF       23
#define FN_CDIR         27

#define ARG_EXTENT      1        // for FN_GET_ARGS and FN_SET_ARGS
#define INFO_ALL        5        // for FN_GET_INFO
#define EXAMINE_ALL     0        // for FN_EXAMINE

// Command codes in replies
#define CC_LOGON        5
#define CC_DIR          7

#define FS_E_NOTFOUND   0xD6
#define FS_E_CHANNEL    0xDE

#define TYPE_NONE       0
#define TYPE_DIR        2
#define ACCESS_WRITE    0x08
#define ACCESS_DIR      0x20

// A server that's busy with another station won't be listening. This is about
// 6 seconds: aund waits for 5 if a station goes away during a transfer.
#define SEND_ATTEMPTS   50
#define SEND_RETRY_MS   20
#define REPLY_TIMEOUT   10000    // ms, long enough for a slow disc

typedef struct {
   struct econet_addr addr;      // station 0 = not in use
   uint8_t  urd, csd, lib;       // the server's handles for our directories
} Server;

typedef struct {
   Server   *srv;                // NULL if not open, or it was unmounted
   uint8_t  handle;
   uint8_t  seq;                 // sequence bit, inverted for each transfer
   uint8_t  mode;                // _FREAD, _FWRITE
   uint32_t pos;
   uint32_t size;
} NetFile;

typedef struct {
   Server   *srv;                // as above
   char     *path;               // converted, CR terminated
   uint16_t next;                // number of the next entry to read
} NetDir;

static Server servers[MAX_SERVERS];
static NetFile files[MAX_FD_COUNT];
static NetDir netdirs[MAX_DHND];

// The packet being sent, or the last reply. The sizes and offsets of things
// in this are defined by the protocol.
#define HDR_SIZE        5        // of a request
#define REPLY_HDR_SIZE  2
static uint8_t pkt[288];

// Entries in a FN_EXAMINE reply. They're read a few at a time, and stay in
// pkt until another request is made.
#define ENT_START       (REPLY_HDR_SIZE + 2)
#define ENT_SIZE        27
#define ENT_ACCESS      18
#define ENT_FILESIZE    24
#define ENT_COUNT       ((sizeof(pkt) - ENT_START) / ENT_SIZE)

static int cached_dir = -1;      // directory with entries in pkt, -1 = none
static uint16_t cached_first;    // number of the first of them
static uint8_t cached_count;

// Read ahead, for programs that read a byte at a time
static uint8_t readbuf[256];
static int readbuf_fd = -1;      // whose data it is, -1 = none
static uint32_t readbuf_pos;     // position in the file
static uint32_t readbuf_len;

// Server errors that have a more useful errno than EIO
static const struct {
   uint8_t fs_err;
   uint8_t err;
} errors[] = {
   { 0x90,           ENOMEM },
   { 0xB0,           EXDEV },
   { 0xB3,           ENOSPC },      // directory full
   { 0xB4,           ENOTEMPTY },
   { 0xB5,           EISDIR },
   { 0xB9,           EACCES },      // bad password
   { 0xBA,           EPERM },
   { 0xBB,           EACCES },      // incorrect password
   { 0xBC,           EACCES },      // user not known
   { 0xBD,           EACCES },
   { 0xBE,           ENOTDIR },
   { 0xBF,           ENOTCONN },    // who are you?
   { 0xC0,           EMFILE },
   { 0xC1,           EBADF },       // not open for update
   { 0xC2,           EBUSY },       // already open
   { 0xC3,           EPERM },       // locked
   { 0xC6,           ENOSPC },
   { 0xC9,           EROFS },
   { 0xCC,           EINVAL },      // bad file name
   { FS_E_NOTFOUND,  ENOENT },
   { FS_E_CHANNEL,   EBADF },
};

static ssize_t netfs_read(int fd, void *buf, size_t count);
static ssize_t netfs_write(int fd, const void *buf, size_t count);
static off_t netfs_lseek(int fd, off_t offset, int whence);
static int netfs_fstat(int fd, struct stat *statbuf);
static int netfs_close(int fd);

static FDfunction netfile_func = {
   .fd_read          = netfs_read,
   .fd_write         = netfs_write,
   .fd_close         = netfs_close,
   .fd_lseek         = netfs_lseek,
   .fd_fstat         = netfs_fstat
};

//----------------------------------------------------------------------
// Little endian numbers in packets
static uint32_t get24(const uint8_t *p)
{
   return p[0] | p[1] << 8 | p[2] << 16;
}

static void put24(uint8_t *p, uint32_t val)
{
   p[0] = val;
   p[1] = val >> 8;
   p[2] = val >> 16;
}

//----------------------------------------------------------------------
// Send a frame to the server, trying again if it isn't listening. Don't try
// again if it only failed to acknowledge the data. It may have received it,
// and would add a repeated block to a file twice.
static int send(const Server *srv, uint8_t port, uint8_t flag,
                const void *buf, size_t count)
{
   struct econet_addr dest = srv->addr;
   dest.port = port;

   int rc;
   for(int i = 0; i < SEND_ATTEMPTS; i++) {
      rc = econet_send(&dest, flag, buf, count);
      if(rc != -EHOSTUNREACH)
         break;

      uint64_t end = get_ms() + SEND_RETRY_MS;
      while(get_ms() < end);
   }
   return rc;
}

static ssize_t receive(const Server *srv, uint8_t port, void *buf, size_t count)
{
   struct econet_addr src = srv->addr;
   src.port = port;
   return econet_recv(&src, buf, count, REPLY_TIMEOUT);
}

//----------------------------------------------------------------------
// Wait for a reply, which goes in pkt. Returns its command code (which is
// usually 0) or a negative errno. If it's too short the rest is zeros.
static int get_reply(const Server *srv)
{
   memset(pkt, 0, sizeof(pkt));
   ssize_t len = receive(srv, PORT_REPLY, pkt, sizeof(pkt));
   if(len < 0)
      return len;

   // If the ack of a scout is lost the server sends it again, and it's
   // received as if it was data. No command codes have the top bit set.
   if(len < REPLY_HDR_SIZE || (pkt[0] & 0x80))
      return -EIO;

   uint8_t fs_err = pkt[1];
   if(!fs_err)
      return pkt[0];

   for(int i = 0; i < sizeof(errors) / sizeof(errors[0]); i++) {
      if(errors[i].fs_err == fs_err)
         return -errors[i].err;
   }
   return -EIO;
}

//----------------------------------------------------------------------
// Send the request in pkt and wait for the reply. len is the length of the
// request, including the header, which this fills in.
static int start_request(const Server *srv, uint8_t func, uint8_t flag, int len)
{
   cached_dir = -1;

   pkt[0] = PORT_REPLY;
   pkt[1] = func;
   // transfers have a port instead of a directory
   pkt[2] = func == FN_GETBYTES || func == FN_PUTBYTES ? PORT_DATA : srv->urd;
   pkt[3] = srv->csd;
   pkt[4] = srv->lib;

   econet_listen(PORT_REPLY);
   int rc = send(srv, PORT_COMMAND, flag, pkt, len);
   return rc < 0 ? rc : get_reply(srv);
}

static int request(const Server *srv, uint8_t func, int len)
{
   int rc = start_request(srv, func, 0x80, len);
   econet_unlisten(PORT_REPLY);
   return rc;
}

//----------------------------------------------------------------------
// Convert a path and add it to the request in pkt, which has len bytes so
// far. Returns the new length or a negative errno. There's always room left
// for one more byte.
static int add_path(int len, const char *path)
{
   int start = len;
   path = path_skip_drive(path);

   if(*path == '/')
      pkt[len++] = '$';

   while(*path) {
      if(*path == '/') {
         path++;
         continue;
      }

      size_t n = 0;
      while(path[n] && path[n] != '/') n++;

      if(n == 1 && path[0] == '.') {
         path++;
         continue;
      }

      if(n > MAX_NAME || len + n + 2 >= sizeof(pkt))
         return -ENAMETOOLONG;

      if(len > start)
         pkt[len++] = '.';

      if(n == 2 && path[0] == '.' && path[1] == '.') {
         pkt[len++] = '^';
         path += 2;
         continue;
      }

      // These mean something else to the server at the start of a name
      if(strchr("$&%@^", *path))
         return -EINVAL;

      // Nor allow wildcards, as the server would use the first match
      while(n--) {
         char c = *path++;
         if(c <= ' ' || c >= 0x7F || strchr("*#?:\"", c))
            return -EINVAL;
         pkt[len++] = c == '.' ? '/' : c;
      }
   }

   return len;
}

static int add_string(int len, const char *str)
{
   size_t n = strlen(str);
   if(len + n + 1 >= sizeof(pkt))
      return -ENAMETOOLONG;

   memcpy(pkt + len, str, n);
   return len + n;
}

// Make a request which has a path at the end, starting at len
static int request_path(const Server *srv, uint8_t func, int len, const char *path)
{
   len = add_path(len, path);
   if(len < 0) return len;

   pkt[len++] = '\r';
   return request(srv, func, len);
}

//----------------------------------------------------------------------
// Mount: log on to a server. src is the station number, with the network
// in front if it's not ours (e.g. "254" or "1.254"), target the drive name
// (or nothing for "net:") and data the user name, with the password after a
// space if there is one.
static int netfs_mount(const char *src, const char *target,
                       unsigned long mountflags, const void *data)
{
   uint32_t net = 0, station = 0;
   const char *p;
   for(p = src; *p; p++) {
      if(*p == '.' && net == 0) {
         net = station;
         station = 0;
      }
      else if(*p >= '0' && *p <= '9' && station < 256)
         station = station * 10 + *p - '0';
      else
         return -EINVAL;
   }
   if(station == 0 || station > 254 || net > 255 || !data)
      return -EINVAL;

   if(!target || !*target)
      target = "net:";
   if(path_skip_drive(target) == target)
      return -EINVAL;
   if(mount_find(target))
      return -EBUSY;

   if(econet_address == 0)
      return -EADDRNOTAVAIL;     // our station number hasn't been set

   // The server only allows us to be logged on once
   Server *srv = NULL;
   for(int i = 0; i < MAX_SERVERS; i++) {
      Server *s = &servers[i];
      if(s->addr.station == station && s->addr.net == net)
         return -EBUSY;
      if(s->addr.station == 0)
         srv = s;
   }
   if(!srv)
      return -ENOMEM;

   memset(srv, 0, sizeof(Server));
   srv->addr.net = net;
   srv->addr.station = station;

   int len = add_string(HDR_SIZE, "I AM ");
   len = add_string(len, data);
   int rc = len;
   if(len > 0) {
      pkt[len++] = '\r';
      rc = request(srv, FN_CLI, len);
   }

   if(rc == CC_LOGON) {
      srv->urd = pkt[REPLY_HDR_SIZE];
      srv->csd = pkt[REPLY_HDR_SIZE + 1];
      srv->lib = pkt[REPLY_HDR_SIZE + 2];

      rc = mount_attach(target, src, &netfs_func, srv);
      if(rc < 0)
         request(srv, FN_LOGOFF, HDR_SIZE);
   }
   else if(rc >= 0)
      rc = -EIO;

   if(rc < 0)
      srv->addr.station = 0;
   return rc;
}

static int netfs_umount(Mount *mnt)
{
   Server *srv = mnt->data;

   // Logging off closes everything we have open there. If it fails the
   // server has probably gone, so unmount anyway.
   request(srv, FN_LOGOFF, HDR_SIZE);

   for(int i = 0; i < MAX_FD_COUNT; i++) {
      if(files[i].srv == srv) files[i].srv = NULL;
   }
   for(int i = 0; i < MAX_DHND; i++) {
      if(netdirs[i].srv == srv) netdirs[i].srv = NULL;
   }
   readbuf_fd = -1;
   srv->addr.station = 0;
   return 0;
}

//----------------------------------------------------------------------
// Operations on paths
static int netfs_unlink(Mount *mnt, const char *path)
{
   return request_path(mnt->data, FN_DELETE, HDR_SIZE, path);
}

static int netfs_mkdir(Mount *mnt, const char *path, mode_t mode)
{
   pkt[HDR_SIZE] = 0;            // initial size, 0 = default
   return request_path(mnt->data, FN_CDIR, HDR_SIZE + 1, path);
}

static int netfs_rename(Mount *mnt, const char *oldpath, const char *newpath)
{
   int len = add_string(HDR_SIZE, "RENAME ");
   len = add_path(len, oldpath);
   if(len < 0) return len;

   pkt[len++] = ' ';
   int rc = request_path(mnt->data, FN_CLI, len, newpath);
   return rc > 0 ? -EIO : rc;
}

static int netfs_chdir(Mount *mnt, const char *path)
{
   Server *srv = mnt->data;
   int start = add_string(HDR_SIZE, "DIR ");
   int len = add_path(start, path);
   if(len < 0) return len;

   // Just the drive means its current directory, but the server would go
   // to the user's root directory
   if(len == start) return 0;

   pkt[len++] = '\r';
   int rc = request(srv, FN_CLI, len);
   if(rc < 0) return rc;
   if(rc != CC_DIR) return -EIO;

   srv->csd = pkt[REPLY_HDR_SIZE];
   return 0;
}

static int netfs_stat(Mount *mnt, const char *path, struct stat *statbuf)
{
   pkt[HDR_SIZE] = INFO_ALL;
   int rc = request_path(mnt->data, FN_GET_INFO, HDR_SIZE + 1, path);
   if(rc < 0) return rc;

   // type, load address (4), execute address (4), size (3), access
   uint8_t *info = pkt + REPLY_HDR_SIZE;
   if(info[0] == TYPE_NONE) return -ENOENT;

   memset(statbuf, 0, sizeof(struct stat));
   statbuf->st_size = get24(info + 9);
   statbuf->st_mode = info[0] == TYPE_DIR ? S_IFDIR | S_IRUSR | S_IWUSR
                                          : S_IFREG | S_IRUSR;
   if(info[12] & ACCESS_WRITE) statbuf->st_mode |= S_IWUSR;
   return 0;
}

//----------------------------------------------------------------------
// Directories. The path is sent with every request, so if it's relative,
// changing directory while reading it changes what's read.

// Get the next few entries, which are left in pkt
static int examine(int dh)
{
   NetDir *dir = &netdirs[dh];

   pkt[HDR_SIZE] = EXAMINE_ALL;
   pkt[HDR_SIZE + 1] = dir->next;
   pkt[HDR_SIZE + 2] = ENT_COUNT;
   int len = 0;
   while(dir->path[len] != '\r') len++;
   memcpy(pkt + HDR_SIZE + 3, dir->path, len + 1);

   int rc = request(dir->srv, FN_EXAMINE, HDR_SIZE + 3 + len + 1);
   if(rc < 0) return rc;

   cached_dir = dh;
   cached_first = dir->next;
   cached_count = pkt[REPLY_HDR_SIZE];
   if(cached_count > ENT_COUNT) cached_count = ENT_COUNT;
   return 0;
}

static int netfs_closedir(int dh)
{
   if(cached_dir == dh) cached_dir = -1;
   kfree(netdirs[dh].path);
   netdirs[dh].path = NULL;
   netdirs[dh].srv = NULL;
   return 0;
}

static int netfs_opendir(Mount *mnt, const char *path, int dh)
{
   NetDir *dir = &netdirs[dh];

   // Convert the path where examine will put it, to check it fits
   int start = HDR_SIZE + 3;
   int len = add_path(start, path);
   if(len < 0) return len;
   pkt[len++] = '\r';
   cached_dir = -1;

   dir->path = kmalloc(len - start);
   if(!dir->path) return -ENOMEM;
   memcpy(dir->path, pkt + start, len - start);
   dir->srv = mnt->data;
   dir->next = 0;

   int rc = examine(dh);         // finds out if it exists
   if(rc < 0) netfs_closedir(dh);
   return rc;
}

static int netfs_readdir(int dh, struct dirent *d)
{
   NetDir *dir = &netdirs[dh];
   if(!dir->srv) return -EBADF;

   // The entry number is only one byte in the protocol
   d->d_name[0] = 0;
   if(dir->next > 255) return 0;

   if(cached_dir != dh || dir->next < cached_first ||
      dir->next >= cached_first + cached_count) {
      int rc = examine(dh);
      if(rc < 0) return rc;
      if(cached_count == 0) return 0;
   }

   uint8_t *ent = pkt + ENT_START + (dir->next - cached_first) * ENT_SIZE;
   dir->next++;

   int len = 0;
   while(len < MAX_NAME && ent[len] > ' ') {
      d->d_name[len] = ent[len] == '/' ? '.' : ent[len];
      len++;
   }
   d->d_name[len] = 0;
   d->d_isdir = (ent[ENT_ACCESS] & ACCESS_DIR) != 0;
   d->d_size = get24(ent + ENT_FILESIZE);
   return 0;
}

//----------------------------------------------------------------------
// Files
static NetFile *get_file(int fd)
{
   NetFile *f = &files[fd - MIN_FD_NUMBER];
   return f->srv ? f : NULL;
}

static int netfs_open(Mount *mnt, const char *path, int flags, mode_t mode, FD *fd)
{
   NetFile *f = &files[fd->fd - MIN_FD_NUMBER];
   Server *srv = mnt->data;

   // As with FatFS, O_CREAT and O_TRUNC both create or empty the file
   bool create = flags & (O_CREAT | O_TRUNC);
   uint8_t rwmode = (flags & O_ACCMODE) + 1;

   pkt[HDR_SIZE] = create ? 0 : 1;                    // must exist
   pkt[HDR_SIZE + 1] = rwmode & _FWRITE ? 0 : 1;      // read only
   int rc = request_path(srv, FN_OPEN, HDR_SIZE + 2, path);

   // aund says this instead of "not found"
   if(rc < 0)
      return pkt[1] == FS_E_CHANNEL && rc == -EBADF ? -ENOENT : rc;

   f->srv = srv;
   f->handle = pkt[REPLY_HDR_SIZE];
   f->seq = 0;
   f->mode = rwmode;
   fd->fdfunc = &netfile_func;

   pkt[HDR_SIZE] = f->handle;
   pkt[HDR_SIZE + 1] = ARG_EXTENT;
   rc = request(srv, FN_GET_ARGS, HDR_SIZE + 2);
   f->size = get24(pkt + REPLY_HDR_SIZE);

   if(rc >= 0 && create && f->size) {
      pkt[HDR_SIZE] = f->handle;
      pkt[HDR_SIZE + 1] = ARG_EXTENT;
      put24(pkt + HDR_SIZE + 2, 0);
      rc = request(srv, FN_SET_ARGS, HDR_SIZE + 5);
      f->size = 0;
   }
   f->pos = flags & O_APPEND ? f->size : 0;

   if(rc < 0) netfs_close(fd->fd);
   return rc;
}

static int netfs_close(int fd)
{
   NetFile *f = get_file(fd);
   if(!f) return -EBADF;

   if(readbuf_fd == fd) readbuf_fd = -1;
   pkt[HDR_SIZE] = f->handle;
   int rc = request(f->srv, FN_CLOSE, HDR_SIZE + 1);
   f->srv = NULL;
   return rc;
}

//----------------------------------------------------------------------
// Start reading or writing count bytes at the file's position. The reply
// port is left open for the final reply.
static int start_transfer(NetFile *f, uint8_t func, size_t count)
{
   uint8_t *req = pkt + HDR_SIZE;
   req[0] = f->handle;
   req[1] = 0;                   // use the position given
   put24(req + 2, count);
   put24(req + 5, f->pos);
   uint8_t flag = 0x80 | f->seq;
   f->seq ^= 1;

   econet_listen(PORT_DATA);
   return start_request(f->srv, func, flag, HDR_SIZE + 8);
}

static void end_transfer(void)
{
   econet_unlisten(PORT_DATA);
   econet_unlisten(PORT_REPLY);
}

//----------------------------------------------------------------------
// Read from the file's position into buf. The server always sends count
// bytes, even if there aren't that many, so don't ask for too many. Returns
// how many it really had.
static ssize_t getbytes(NetFile *f, uint8_t *buf, size_t count)
{
   int rc = start_transfer(f, FN_GETBYTES, count);

   size_t done = 0;
   while(rc >= 0 && done < count) {
      rc = receive(f->srv, PORT_DATA, buf + done, count - done);
      if(rc > 0) done += rc;
   }

   // the reply has a flag, then the number of bytes
   if(rc >= 0) rc = get_reply(f->srv);
   end_transfer();
   if(rc < 0) return rc;

   size_t got = get24(pkt + REPLY_HDR_SIZE + 1);
   return got < count ? got : count;
}

static ssize_t netfs_read(int fd, void *buf, size_t count)
{
   NetFile *f = get_file(fd);
   if(!f || !(f->mode & _FREAD)) return -EBADF;

   if(f->pos >= f->size) return 0;
   if(count > f->size - f->pos) count = f->size - f->pos;

   uint8_t *ptr = buf;
   size_t done = 0;
   while(done < count) {
      size_t want = count - done;
      ssize_t got;

      if(readbuf_fd == fd && f->pos - readbuf_pos < readbuf_len) {
         uint32_t offs = f->pos - readbuf_pos;
         got = readbuf_len - offs;
         if(got > want) got = want;
         memcpy(ptr + done, readbuf + offs, got);
      }
      else if(want >= sizeof(readbuf)) {
         got = getbytes(f, ptr + done, want);
      }
      else {
         want = f->size - f->pos;
         if(want > sizeof(readbuf)) want = sizeof(readbuf);

         readbuf_fd = -1;
         got = getbytes(f, readbuf, want);
         if(got > 0) {
            readbuf_fd = fd;
            readbuf_pos = f->pos;
            readbuf_len = got;
            continue;
         }
      }

      if(got < 0) return done ? done : got;
      if(got == 0) break;        // the file got shorter
      f->pos += got;
      done += got;
   }

   return done;
}

//----------------------------------------------------------------------
// Write at the file's position. The server sends an ack for each block but
// the last, which gets the final reply.
static ssize_t netfs_write(int fd, const void *buf, size_t count)
{
   NetFile *f = get_file(fd);
   if(!f || !(f->mode & _FWRITE)) return -EBADF;
   if(count == 0) return 0;
   if(count > 0xFFFFFF - f->pos || f->pos > 0xFFFFFF) return -EFBIG;

   if(readbuf_fd == fd) readbuf_fd = -1;

   int rc = start_transfer(f, FN_PUTBYTES, count);
   uint8_t port = pkt[REPLY_HDR_SIZE];
   size_t blocksize = pkt[REPLY_HDR_SIZE + 1] | pkt[REPLY_HDR_SIZE + 2] << 8;
   if(blocksize > ECONET_TXBUFSZ - 12) blocksize = ECONET_TXBUFSZ - 12;
   if(rc >= 0 && blocksize == 0) rc = -EIO;

   const uint8_t *ptr = buf;
   size_t left = count;
   while(rc >= 0 && left) {
      size_t n = left < blocksize ? left : blocksize;
      rc = send(f->srv, port, 0x80, ptr, n);
      ptr += n;
      left -= n;
      if(rc >= 0 && left) {
         uint8_t ack;
         rc = receive(f->srv, PORT_DATA, &ack, 1);
      }
   }

   if(rc >= 0) rc = get_reply(f->srv);
   end_transfer();
   if(rc < 0) return rc;

   f->pos += count;
   if(f->pos > f->size) f->size = f->pos;
   return count;
}

static off_t netfs_lseek(int fd, off_t offset, int whence)
{
   NetFile *f = get_file(fd);
   if(!f) return -EBADF;

   if(whence == SEEK_CUR)        offset += f->pos;
   else if(whence == SEEK_END)   offset += f->size;

   if(offset < 0) return -EINVAL;
   f->pos = offset;
   return offset;
}

static int netfs_fstat(int fd, struct stat *statbuf)
{
   NetFile *f = get_file(fd);
   if(!f) return -EBADF;

   memset(statbuf, 0, sizeof(struct stat));
   statbuf->st_mode = S_IFREG;
   statbuf->st_size = f->size;
   return 0;
}

const FSfunction netfs_func = {
   .fs_mount         = netfs_mount,
   .fs_umount        = netfs_umount,
   .fs_open          = netfs_open,
   .fs_unlink        = netfs_unlink,
   .fs_mkdir         = netfs_mkdir,
   .fs_rename        = netfs_rename,
   .fs_stat          = netfs_stat,
   .fs_chdir         = netfs_chdir,
   .fs_opendir       = netfs_opendir,
   .fs_readdir       = netfs_readdir,
   .fs_closedir      = netfs_closedir
};
