/*
 * Shrinks the mounted F2FS of userdata with the kernel's own F2FS_IOC_RESIZE_FS; runs in recovery on the phone.
 *   f2fs_shrink <mount point> <new size in 4K blocks>
 * Refuses a size that is not smaller or leaves less than 1 GB free. Started by shrink-userdata.sh.
 *   aarch64-linux-gnu-gcc -O2 -Wall -static -o f2fs_shrink f2fs_shrink.c
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/vfs.h>
#include <unistd.h>
#define F2FS_IOC_RESIZE_FS _IOW(0xf5, 16, uint64_t)

int main(int c, char **v) {
  struct statfs s; uint64_t n; int fd, r;
  if (c != 3) { puts("usage: f2fs_shrink <mount point> <4K blocks>"); return 2; }
  n = strtoull(v[2], 0, 10);
  fd = open(v[1], O_RDONLY | O_DIRECTORY); if (fd < 0 || fstatfs(fd, &s)) { perror("open"); return 1; }
  if (s.f_type != 0xF2F52010 || s.f_bsize != 4096) { puts("refused: not F2FS"); return 2; }
  if (n % 512 || n >= s.f_blocks || n < s.f_blocks - s.f_bfree + 262144) { puts("refused size"); return 2; }
  syncfs(fd); printf("start %llu blocks\n", (unsigned long long)n); fflush(stdout);
  r = ioctl(fd, F2FS_IOC_RESIZE_FS, &n);
  printf("result %d %s\n", r, r ? strerror(errno) : "OK"); if (!r) syncfs(fd);
  return r ? 1 : 0;
}
