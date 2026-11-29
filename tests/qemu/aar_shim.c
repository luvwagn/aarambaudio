/*
 * The few AAR calls the command-line mode uses, on Linux, so the A32 code
 * (same flags as the AAR build) can run under qemu-arm and be compared with
 * the host build. Not a runtime: files, time, console only.
 * SPDX-License-Identifier: MIT
 */
#include <fcntl.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>
#include "aar/app.h"

int aar_file_open(const char *path, uint32_t flags)
{
    int f = (flags & AAR_FILE_WRITE) ? O_RDWR : O_RDONLY;
    if (flags & AAR_FILE_CREATE) f |= O_CREAT;
    if (flags & AAR_FILE_TRUNCATE) f |= O_TRUNC;
    int fd = open(path, f, 0644);
    return fd < 0 ? AAR_E_NOENT : fd;
}
int aar_file_close(int fd) { close(fd); return AAR_OK; }
int aar_file_read(int fd, void *buf, uint32_t len, uint32_t *n)
{ ssize_t r = read(fd, buf, len); if (r < 0) return AAR_E_IO; *n = (uint32_t)r; return AAR_OK; }
int aar_file_write(int fd, const void *buf, uint32_t len, uint32_t *n)
{ ssize_t r = write(fd, buf, len); if (r < 0) return AAR_E_IO; *n = (uint32_t)r; return AAR_OK; }
int aar_file_seek(int fd, int64_t off, int whence, int64_t *pos)
{
    off_t r = lseek(fd, (off_t)off, whence == AAR_SEEK_END ? SEEK_END : whence == AAR_SEEK_CUR ? SEEK_CUR : SEEK_SET);
    if (r < 0) return AAR_E_INVAL; *pos = r; return AAR_OK;
}
uint64_t aar_time_us(void)
{ struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000u + (uint64_t)t.tv_nsec / 1000u; }
void aar_yield(void) {}
int aar_should_stop(void) { return 0; }
int main(int argc, char **argv) { return aar_main(argc, argv); }
/* Service mode is not run here; these only satisfy the link. */
int aar_msg_send(const void *m) { (void)m; return AAR_E_BUSY; }
int aar_msg_poll(void *m) { (void)m; return 0; }
int aar_msg_wait(uint32_t us) { (void)us; return AAR_E_TIMEDOUT; }
int aar_shared_alloc(uint64_t b, uint32_t a, uint32_t f, aar_shared *o) { (void)b; (void)a; (void)f; (void)o; return AAR_E_NOSYS; }
int aar_shared_free(void *p) { (void)p; return AAR_OK; }
int aar_publish(const void *p, uint64_t b) { (void)p; (void)b; return AAR_OK; }
int aar_acquire(const void *p, uint64_t b) { (void)p; (void)b; return AAR_OK; }
int aar_get_info(aar_info *i) { (void)i; return AAR_OK; }
int aar_get_heap_info(aar_heap_info *i) { (void)i; return AAR_OK; }
