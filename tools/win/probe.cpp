// Feature probe for the MSYS2 UCRT64 toolchain. Prints 1/0 per feature.
#include <sys/stat.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/file.h>
#include <cstdio>
#include <cmath>

#ifdef LOCK_EX
int flock_macro = 1;
#else
int flock_macro = 0;
#endif
#ifdef O_TMPFILE
int o_tmpfile = 1;
#else
int o_tmpfile = 0;
#endif
#ifdef O_DIRECTORY
int o_directory = 1;
#else
int o_directory = 0;
#endif
#ifdef O_NOFOLLOW
int o_nofollow = 1;
#else
int o_nofollow = 0;
#endif
#ifdef O_CLOEXEC
int o_cloexec = 1;
#else
int o_cloexec = 0;
#endif

int main() {
    struct stat s{};
    struct stat *ps = &s;
    printf("pi=%d\n", int(M_PI > 3.0));
    printf("flock_macro=%d\n", flock_macro);
    printf("o_tmpfile=%d\n", o_tmpfile);
    printf("o_directory=%d\n", o_directory);
    printf("o_nofollow=%d\n", o_nofollow);
    printf("o_cloexec=%d\n", o_cloexec);
    printf("fstat64=%d\n", int(&_fstat64 != nullptr));
    return int(ps != nullptr);
}
