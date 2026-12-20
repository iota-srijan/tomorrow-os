#ifndef TIMEFS_FUSE_H
#define TIMEFS_FUSE_H
/* Answer the kernel's questions until the file system is unmounted. */
void fuse_serve(int fuse_fd, int read_only);
#endif
