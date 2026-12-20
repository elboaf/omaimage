// Timestamp accessors for struct stat, shared by every platform. On Unix the
// POSIX nanosecond field is read directly; on Windows the shim provides
// second-precision equivalents (see winshim.h).
#pragma once

#if defined(_WIN32)
#include "../port/winshim.h"
#else
inline long long oma_mtime_seconds(const struct stat *info) { return (long long)info->st_mtim.tv_sec; }
inline long oma_mtime_nanoseconds(const struct stat *info) { return (long)info->st_mtim.tv_nsec; }
#endif
