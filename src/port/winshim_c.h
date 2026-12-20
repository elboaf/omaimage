// C-visible portion of the Windows portability shim, for translation units
// compiled as C. The C++ units receive winshim.h instead, which includes this
// contract through plain declarations.
#pragma once

#ifndef _WIN32
#else

#include <sys/types.h>
#include <sys/stat.h>
#include <stdint.h>
#include <stddef.h>

#ifndef O_DIRECTORY
#define O_DIRECTORY 0
#endif
#ifndef O_NOFOLLOW
#define O_NOFOLLOW 0
#endif
#ifndef O_CLOEXEC
#define O_CLOEXEC 0
#endif
#ifndef LOCK_SH
#define LOCK_SH 1
#endif
#ifndef LOCK_EX
#define LOCK_EX 2
#endif
#ifndef LOCK_UN
#define LOCK_UN 8
#endif
#ifndef LOCK_NB
#define LOCK_NB 4
#endif

int fsync(int fd);
int flock(int fd, int operation);
int lstat(const char *path, struct stat *out);
void *memmem(const void *haystack, size_t haystackLength, const void *needle, size_t needleLength);
ssize_t pwrite(int fd, const void *buffer, size_t length, off_t offset);
ssize_t pread(int fd, void *buffer, size_t length, off_t offset);
int mkostemp(char *pattern, int flags);
long long oma_mtime_seconds(const struct stat *info);
long oma_mtime_nanoseconds(const struct stat *info);

#endif // _WIN32
