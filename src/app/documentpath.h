#pragma once
#include <QFile>
#include <QFileInfo>
#include <sys/stat.h>
#if defined(_WIN32)
#include "../port/winshim.h"
#endif

namespace DocumentPath {
inline bool same(const QString &a, const QString &b) {
    if (a.isEmpty() || b.isEmpty()) return false;
    if (QFileInfo(a).absoluteFilePath() == QFileInfo(b).absoluteFilePath()) return true;
    // Also catch symbolic links and different directory entries for one inode.
    struct stat left{}, right{};
#if defined(_WIN32)
    return !oma_stat(QFile::encodeName(a).constData(), &left) &&
           !oma_stat(QFile::encodeName(b).constData(), &right) &&
           left.st_dev == right.st_dev && left.st_ino == right.st_ino;
#else
    return !::stat(QFile::encodeName(a).constData(), &left) &&
           !::stat(QFile::encodeName(b).constData(), &right) &&
           left.st_dev == right.st_dev && left.st_ino == right.st_ino;
#endif
}

// What a reopen record trusts: the same inode, size and modification time,
// in the engine's oma_docs_source_identity format. The content is not hashed;
// that full read is what the record avoids. No device number: a Btrfs
// subvolume's can change across the reboot that usually precedes recovery.
inline QString sourceIdentity(const QString &path) {
    struct stat info{};
#if defined(_WIN32)
    if(oma_stat(QFile::encodeName(path).constData(),&info) || !S_ISREG(info.st_mode) || info.st_size<=0)return {};
#else
    if(::stat(QFile::encodeName(path).constData(),&info) || !S_ISREG(info.st_mode) || info.st_size<=0)return {};
#endif
    return QStringLiteral("%1:%2:%3.%4").arg(quint64(info.st_ino)).arg(qint64(info.st_size))
        .arg(oma_mtime_seconds(&info)).arg(oma_mtime_nanoseconds(&info),9,10,QChar('0'));
}
} // namespace DocumentPath
