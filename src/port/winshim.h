// Windows implementations of the handful of POSIX interfaces the engine and
// the interface rely on. Unix builds never see this file; every entry point
// keeps the POSIX name where that is safe and an oma_ prefix where the
// semantics had to change. Nothing here depends on Qt.
#pragma once

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <tlhelp32.h>
#include <io.h>
#include <fcntl.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <stdint.h>
#include <stddef.h>

extern "C" {

// ---- POSIX surface MinGW's CRT lacks ---------------------------------------
// Flags without Windows equivalents are accepted and ignored.
#ifndef O_DIRECTORY
#define O_DIRECTORY 0
#endif
#ifndef O_NOFOLLOW
#define O_NOFOLLOW 0
#endif
#ifndef O_CLOEXEC
#define O_CLOEXEC 0
#endif
#ifndef O_TMPFILE
#define O_TMPFILE 0
#endif
#ifndef O_NONBLOCK
#define O_NONBLOCK 0
#endif

// Durability: FlushFileBuffers on a CRT descriptor; directories succeed.
int fsync(int fd);

// Whole-file advisory locks with POSIX blocking semantics.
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
int flock(int fd, int operation);

// Byte-search needle in haystack (the GNU memmem extension).
void *memmem(const void *haystack, size_t haystackLength, const void *needle,
             size_t needleLength);

// stat() that does not follow symlinks is not distinct on Windows; the
// identity still comes from the file itself.
int lstat(const char *path, struct stat *out);

// Positioned I/O on CRT descriptors.
ssize_t pwrite(int fd, const void *buffer, size_t length, off_t offset);
ssize_t pread(int fd, void *buffer, size_t length, off_t offset);

// mkostemp: only the O_CLOEXEC form appears in this codebase.
int mkostemp(char *pattern, int flags);

// struct stat timestamp access: MinGW has no st_mtim; second precision only.
long long oma_mtime_seconds(const struct stat *info);
long oma_mtime_nanoseconds(const struct stat *info);

// ---- File identity ---------------------------------------------------------
// Windows stat() does not populate st_ino/st_dev. oma_stat fills them from
// GetFileInformationByHandle so the same-file checks keep working.
struct OmaFileIdentity {
    unsigned long long dev = 0, ino = 0;
    long long size = 0;
    long long mtimeSeconds = 0;
    long mtimeNanoseconds = 0;
};

// Returns 0 on success, -1 with errno set on failure (like ::stat).
int oma_stat(const char *path, struct stat *out);
int oma_fstat(int fd, struct stat *out);
bool oma_identity(const char *path, OmaFileIdentity *out);
bool oma_identity_fd(int fd, OmaFileIdentity *out);

// ---- Atomic publish --------------------------------------------------------
// renameat2 with RENAME_NOREPLACE: no Windows call offers an atomic no-clobber
// rename, so the existence check runs first and the race window is accepted
// (documented in docs/windows-port.md). flags 0 behaves like rename().
#define RENAME_NOREPLACE 1
int oma_renameat2(int fromDir, const char *from, int toDir, const char *to,
                  unsigned flags);

// ---- Memory and process information ---------------------------------------
// Replaces sysconf(_SC_PHYS_PAGES) and sysconf(_SC_PAGE_SIZE).
long long oma_physical_pages();
long long oma_page_size();
// Replaces reads of /proc/<pid>/comm: the image base name of another process.
bool oma_process_name(unsigned long pid, char *out, size_t capacity);

// ---- JS worker sandbox -----------------------------------------------------
// RLIMIT_CPU/RLIMIT_AS equivalents through a Job Object: a memory cap and a
// user processor time limit for the calling process.
bool oma_apply_sandbox(long long memoryLimitBytes, long long userTimeLimit100ns);

// ---- Stdin readiness (poll on STDIN_FILENO) --------------------------------
// Returns 1 when stdin has bytes ready, 0 on timeout, -1 on error.
int oma_poll_stdin(int timeoutMilliseconds);

} // extern "C"

#endif // _WIN32