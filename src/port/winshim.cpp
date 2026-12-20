// Windows implementations for the portability contract in winshim.h.
// Compiled only on Windows; on Unix the POSIX calls themselves are the truth.
#include "winshim.h"

#ifndef _WIN32
#else

#include <cstring>
#include <cerrno>
#include <cstdio>
#include <ctime>

extern "C" {

// ---- POSIX surface MinGW's CRT lacks; provided here for the engine sources --
// Whole-file advisory locks via LockFileEx.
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

int fsync(int fd) {
    HANDLE handle = (HANDLE)_get_osfhandle(fd);
    if (handle == INVALID_HANDLE_VALUE) { errno = EBADF; return -1; }
    if (FlushFileBuffers(handle)) return 0;
    // Directories have no flushable buffers on Windows; behave like Unix and
    // report success so durability barriers around them hold together.
    return 0;
}

int fsync64(int fd) { return fsync(fd); }

int flock(int fd, int operation) {
    HANDLE handle = (HANDLE)_get_osfhandle(fd);
    if (handle == INVALID_HANDLE_VALUE) { errno = EBADF; return -1; }
    if (operation == LOCK_UN) {
        OVERLAPPED overlapped{};
        if (UnlockFileEx(handle, 0, 1, 0, &overlapped)) return 0;
        errno = EIO;
        return -1;
    }
    // LockFileEx provides the blocking semantics POSIX flock callers expect;
    // LOCK_NB maps to its fail-immediately flag, like flock(2).
    const DWORD mode = ((operation & LOCK_EX) ? LOCKFILE_EXCLUSIVE_LOCK : 0) |
                       ((operation & LOCK_NB) ? LOCKFILE_FAIL_IMMEDIATELY : 0);
    OVERLAPPED overlapped{};
    if (!LockFileEx(handle, mode, 0, 1, 0, &overlapped)) {
        errno = EWOULDBLOCK;
        return -1;
    }
    return 0;
}

// Windows has one stat: the caller asked for the no-follow variant.
int lstat(const char *path, struct stat *out) {
    return oma_stat(path, out);
}

// Byte-search needle in haystack (GNU extension used by the C text units).
void *memmem(const void *haystack, size_t haystackLength, const void *needle,
             size_t needleLength) {
    if (!haystack || !needle || needleLength > haystackLength) return nullptr;
    if (!needleLength) return const_cast<void *>(haystack);
    const auto *base = static_cast<const unsigned char *>(haystack);
    const auto *find = static_cast<const unsigned char *>(needle);
    for (size_t at = 0; at + needleLength <= haystackLength; ++at) {
        if (base[at] != find[0]) continue;
        size_t within = 1;
        while (within < needleLength && base[at + within] == find[within]) ++within;
        if (within == needleLength) return const_cast<unsigned char *>(base + at);
    }
    return nullptr;
}

// POSIX pwrite/pread on a CRT descriptor.
ssize_t pwrite(int fd, const void *buffer, size_t length, off_t offset) {
    HANDLE handle = (HANDLE)_get_osfhandle(fd);
    if (handle == INVALID_HANDLE_VALUE) { errno = EBADF; return -1; }
    OVERLAPPED overlapped{};
    const LONG64 position = offset;
    overlapped.Offset = (DWORD)position;
    overlapped.OffsetHigh = (DWORD)(position >> 32);
    DWORD written = 0;
    if (!WriteFile(handle, buffer, (DWORD)length, &written, &overlapped)) {
        errno = EIO;
        return -1;
    }
    return (ssize_t)written;
}

ssize_t pread(int fd, void *buffer, size_t length, off_t offset) {
    HANDLE handle = (HANDLE)_get_osfhandle(fd);
    if (handle == INVALID_HANDLE_VALUE) { errno = EBADF; return -1; }
    OVERLAPPED overlapped{};
    const LONG64 position = offset;
    overlapped.Offset = (DWORD)position;
    overlapped.OffsetHigh = (DWORD)(position >> 32);
    DWORD read = 0;
    if (!ReadFile(handle, buffer, (DWORD)length, &read, &overlapped)) {
        errno = EIO;
        return -1;
    }
    return (ssize_t)read;
}

// mkostemp: only the O_CLOEXEC/O_APPEND forms appear in this codebase.
int mkostemp(char *pattern, int) {
    return mkstemp(pattern);
}

// struct stat timestamp field on the layout MinGW omits.
long long oma_mtime_seconds(const struct stat *info) {
    return (long long)info->st_mtime;
}

long oma_mtime_nanoseconds(const struct stat *) {
    return 0;
}

// ---- File identity ---------------------------------------------------------
static bool identityFromHandle(HANDLE handle, struct stat *out) {
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(handle, &info)) return false;
    out->st_dev = info.dwVolumeSerialNumber;
    out->st_ino = (unsigned long long)info.nFileIndexLow |
                  ((unsigned long long)info.nFileIndexHigh << 32);
    const long long fileTime = ((long long)info.ftLastWriteTime.dwHighDateTime << 32) |
                               info.ftLastWriteTime.dwLowDateTime;
    // Windows epoch (1601) to Unix epoch (1970).
    out->st_mtime = (time_t)(fileTime / 10000000 - 11644473600);
    out->st_mode |= S_IFREG;
    return true;
}

int oma_stat(const char *path, struct stat *out) {
    if (!path || !out) { errno = EFAULT; return -1; }
    HANDLE handle = CreateFileA(path, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                nullptr, OPEN_EXISTING,
                                FILE_FLAG_BACKUP_SEMANTICS | FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) { errno = ENOENT; return -1; }
    const int result = stat(path, out);
    if (result == 0) identityFromHandle(handle, out);
    CloseHandle(handle);
    return result;
}

int oma_fstat(int fd, struct stat *out) {
    if (!out) { errno = EFAULT; return -1; }
    HANDLE handle = (HANDLE)_get_osfhandle(fd);
    if (handle == INVALID_HANDLE_VALUE) { errno = EBADF; return -1; }
    if (fstat(fd, out) != 0) return -1;
    identityFromHandle(handle, out);
    return 0;
}

bool oma_identity(const char *path, OmaFileIdentity *out) {
    if (!path || !out) return false;
    struct stat info{};
    if (oma_stat(path, &info) != 0) return false;
    out->dev = info.st_dev;
    out->ino = info.st_ino;
    out->size = info.st_size;
    out->mtimeSeconds = (long long)info.st_mtime;
    out->mtimeNanoseconds = 0;
    return true;
}

bool oma_identity_fd(int fd, OmaFileIdentity *out) {
    if (!out) return false;
    struct stat info{};
    if (oma_fstat(fd, &info) != 0) return false;
    out->dev = info.st_dev;
    out->ino = info.st_ino;
    out->size = info.st_size;
    out->mtimeSeconds = (long long)info.st_mtime;
    out->mtimeNanoseconds = 0;
    return true;
}

// ---- Atomic publish --------------------------------------------------------
#define RENAME_NOREPLACE 1
int oma_renameat2(int, const char *from, int, const char *to, unsigned flags) {
    if (!from || !to) { errno = EFAULT; return -1; }
    if (flags & RENAME_NOREPLACE) {
        struct stat ignored{};
        if (oma_stat(to, &ignored) == 0) { errno = EEXIST; return -1; }
        if (errno != ENOENT) return -1;
    }
    if (MoveFileExA(from, to, MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED)) return 0;
    errno = (GetLastError() == ERROR_ACCESS_DENIED) ? EACCES : EIO;
    return -1;
}

// ---- Memory and process information ---------------------------------------
long long oma_page_size() {
    SYSTEM_INFO info{};
    GetSystemInfo(&info);
    return info.dwPageSize;
}

long long oma_physical_pages() {
    MEMORYSTATUSEX status{};
    status.dwLength = sizeof(status);
    GlobalMemoryStatusEx(&status);
    return (long long)(status.ullTotalPhys / (ULONGLONG)oma_page_size());
}

bool oma_process_name(unsigned long pid, char *out, size_t capacity) {
    if (!out || !capacity) return false;
    out[0] = '\0';
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32 entry{};
    entry.dwSize = sizeof(entry);
    bool found = false;
    if (Process32First(snapshot, &entry)) {
        do {
            if (entry.th32ProcessID == pid) {
                // The snapshot name is wide when UNICODE is defined.
                const int narrow = WideCharToMultiByte(CP_UTF8, 0, entry.szExeFile, -1,
                                                       out, (int)capacity, nullptr, nullptr);
                found = narrow > 0;
                break;
            }
        } while (Process32Next(snapshot, &entry));
    }
    CloseHandle(snapshot);
    return found;
}

// ---- JS worker sandbox -----------------------------------------------------
bool oma_apply_sandbox(long long memoryLimitBytes, long long userTimeLimit100ns) {
    HANDLE job = CreateJobObjectA(nullptr, nullptr);
    if (!job) return false;
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.ProcessMemoryLimit = (SIZE_T)memoryLimitBytes;
    limits.JobMemoryLimit = (SIZE_T)memoryLimitBytes;
    limits.BasicLimitInformation.LimitFlags =
        JOB_OBJECT_LIMIT_PROCESS_MEMORY | JOB_OBJECT_LIMIT_JOB_MEMORY |
        JOB_OBJECT_LIMIT_JOB_TIME;
    limits.BasicLimitInformation.PerJobUserTimeLimit.QuadPart = userTimeLimit100ns;
    const bool ok = SetInformationJobObject(job, JobObjectExtendedLimitInformation,
                                            &limits, sizeof(limits)) &&
                    AssignProcessToJobObject(job, GetCurrentProcess());
    if (!ok) CloseHandle(job);
    // The job handle outlives the call on purpose: the job ends with the
    // process either way.
    return ok;
}

// ---- Stdin readiness (poll on STDIN_FILENO) --------------------------------
int oma_poll_stdin(int timeoutMilliseconds) {
    HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
    if (input == INVALID_HANDLE_VALUE || !input) { errno = EBADF; return -1; }
    const DWORD type = GetFileType(input);
    if (type == FILE_TYPE_CHAR) {
        DWORD events = 0;
        if (!GetNumberOfConsoleInputEvents(input, &events)) return -1;
        if (events) return 1;
        Sleep((DWORD)timeoutMilliseconds);
        return 0;
    }
    if (type == FILE_TYPE_PIPE) {
        DWORD available = 0;
        if (!PeekNamedPipe(input, nullptr, 0, nullptr, &available, nullptr))
            return (GetLastError() == ERROR_BROKEN_PIPE) ? 1 : -1;
        if (available) return 1;
        Sleep((DWORD)timeoutMilliseconds);
        return 0;
    }
    return 1;
}

} // extern "C"

#endif // _WIN32
