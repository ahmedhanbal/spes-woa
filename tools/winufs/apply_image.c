/*
 * Writes a partition image made by build-ufs.ps1 (stdin) to one partition; runs in recovery on the phone.
 *   apply_image <block device> <partition name>
 * Refuses a mounted device, another partition name or another size. Result in /tmp/apply_image.txt.
 *   aarch64-linux-gnu-gcc -O2 -Wall -static -o apply_image apply_image.c
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/fs.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

#define CHUNK (1u << 20)
static FILE *out;
static void die(const char *w) { fprintf(out, "FAILED: %s (%s)\n", w, strerror(errno)); fclose(out); exit(1); }
static void get(void *b, size_t n) {
  uint8_t *p = b;
  while (n) { ssize_t r = read(0, p, n); if (r < 0 && errno == EINTR) continue; if (r <= 0) die("image ended early"); p += r; n -= r; }
}

int main(int argc, char **argv) {
  static uint8_t buf[CHUNK], zero[CHUNK];
  struct __attribute__((packed)) { uint64_t at; uint32_t len, kind; } r;
  char real[PATH_MAX], path[PATH_MAX + 32], line[512], want[128];
  uint64_t size, dev, next = 0, data = 0;
  const char *base; FILE *f; int fd, named = 0;

  out = fopen("/tmp/apply_image.txt", "w"); if (!out) return 1; setvbuf(out, NULL, _IOLBF, 0);
  signal(SIGHUP, SIG_IGN); signal(SIGPIPE, SIG_IGN);      /* adb hangs up at the end of the image, before fsync */
  if (argc != 3) die("usage: apply_image <device> <partition name>");
  if (!realpath(argv[1], real)) die("no such device");
  base = strrchr(real, '/') + 1;
  snprintf(path, sizeof path, "/sys/class/block/%s/uevent", base); snprintf(want, sizeof want, "PARTNAME=%s\n", argv[2]);
  if (!(f = fopen(path, "r"))) die("no uevent");
  while (fgets(line, sizeof line, f)) if (!strcmp(line, want)) named = 1;
  fclose(f); if (!named) die("partition name does not match");
  fd = open(real, O_RDWR | O_EXCL | O_CLOEXEC); if (fd < 0) die("open (mounted?)");
  if (ioctl(fd, BLKGETSIZE64, &dev)) die("size");
  get(buf, 8); if (memcmp(buf, "SPESIMG1", 8)) die("not an image");
  get(&size, 8); if (size != dev) die("image and partition differ in size");
  for (;;) {
    get(&r, sizeof r);
    if (r.at != next) die("record out of order");
    if (r.kind == 2) break;
    if (r.kind > 1 || !r.len || r.len > CHUNK || r.at + r.len > size) die("bad record");
    if (r.kind) { get(buf, r.len); data += r.len; }
    for (uint32_t n = 0; n < r.len;) { ssize_t w = pwrite(fd, (r.kind ? buf : zero) + n, r.len - n, r.at + n); if (w <= 0) die("write"); n += w; }
    next += r.len;
    if (!(next % (1ull << 30))) { fdatasync(fd); fprintf(out, "%llu MB\n", (unsigned long long)(next >> 20)); }
  }
  if (next != size) die("image is incomplete");
  if (fsync(fd)) die("fsync");
  fprintf(out, "OK %s: %llu MB, %llu MB of it data\n", base, (unsigned long long)(size >> 20), (unsigned long long)(data >> 20));
  fclose(out); return 0;
}
