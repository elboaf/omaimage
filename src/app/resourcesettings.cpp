#include "../core/surface.h"
#include "resourcesettings.h"
#include "../core/api/bridge.h"
#include <QTemporaryFile>
#include <QDesktopServices>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QLocale>
#include <QSettings>
#include <QStorageInfo>
#include <QUrl>
#include <algorithm>
#include <memory>
#include <vector>
#include <cerrno>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#if defined(_WIN32)
#include "../port/winshim.h"
#include <windows.h>
// Windows has no directory-descriptor API; the scan uses FindFirstFile and
// plain-name deletion, accepting the weaker race guarantees documented in
// docs/windows-port.md.
struct DirGuard { HANDLE handle; DirGuard(HANDLE h):handle(h){} ~DirGuard(){ if(handle!=INVALID_HANDLE_VALUE) FindClose(handle);} };
#endif

namespace {
struct Entry {QByteArray name; struct stat identity; bool legacy=false;};
struct Scan {
    int fd=-1;
    qint64 used=0,free=-1;
    QString error;
    std::vector<Entry> files;
    bool legacy=false;
    ~Scan() {if(fd>=0)::close(fd);}
};
// legacy: an XCF source from builds before PSD-only working files. Nothing
// reads XCF any more, so those are counted and always removed first.
bool cacheName(QByteArray name,bool *legacy=nullptr) {
    if(legacy)*legacy=false;
    if(name.startsWith("raw-")) {
        if(!name.endsWith(".psd") && !name.endsWith(".xcf"))return false;
        name.remove(0,4);
    }
    const bool source=name.size()==68 && name.endsWith(".psd");
    const bool old=name.size()==68 && name.endsWith(".xcf");
    const bool filterCache=name.size()==69 && name.endsWith(".feid");
    if(!source && !old && !filterCache)return false;
    for(int i=0;i<64;++i)if(!((name[i]>='0' && name[i]<='9') || (name[i]>='a' && name[i]<='f')))return false;
    if(legacy)*legacy=old;
    return true;
}
std::shared_ptr<Scan> scanCache(const QString &path) {
    auto result=std::make_shared<Scan>();
#if defined(Q_OS_UNIX)
    // A held directory descriptor and no-follow stat/unlink keep cleanup
    // inside this cache even if a path is renamed or replaced during a scan.
    result->fd=::open(QFile::encodeName(path).constData(),O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    if(result->fd>=0) {
        const int copy=dup(result->fd);
        DIR *dir=copy>=0 ? fdopendir(copy) : nullptr;
        if(!dir) {
            result->error=QString::fromLocal8Bit(strerror(errno));
            if(copy>=0)::close(copy);
        }
        else {
            for(;;) {
                errno=0;
                auto *entry=readdir(dir);
                if(!entry) {
                    if(errno)result->error=QString::fromLocal8Bit(strerror(errno));
                    break;
                }
                bool legacy=false;
                if(!cacheName(entry->d_name,&legacy))continue;
                struct stat st{};
                if(!fstatat(result->fd,entry->d_name,&st,AT_SYMLINK_NOFOLLOW) && S_ISREG(st.st_mode)) {
                    result->files.push_back({entry->d_name,st,legacy});result->used+=st.st_size;
                    result->legacy=result->legacy || legacy;
                }
            }
            closedir(dir);
        }
    } else if(errno!=ENOENT)result->error=QString::fromLocal8Bit(strerror(errno));
#else
    const QDir source(path);
    WIN32_FIND_DATAA find{};
    DirGuard guard{FindFirstFileA(QFile::encodeName(source.absoluteFilePath("*")).constData(),&find)};
    if(guard.handle==INVALID_HANDLE_VALUE) {
        const DWORD code=GetLastError();
        if(code!=ERROR_FILE_NOT_FOUND && code!=ERROR_PATH_NOT_FOUND)
            result->error=QString::fromLocal8Bit(strerror(ENOENT));
    } else do {
        bool legacy=false;
        const QByteArray name=find.cFileName;
        if(!cacheName(name,&legacy))continue;
        struct stat st{};
        st.st_size=LONG64(find.nFileSizeHigh)<<32|find.nFileSizeLow;
        st.st_ino=0;st.st_dev=0; // FindFirstFile carries no file id
        const long long fileTime=(long long)find.ftLastWriteTime.dwHighDateTime<<32|find.ftLastWriteTime.dwLowDateTime;
        st.st_mtime=time_t(fileTime/10000000-11644473600);
        if(!(find.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
            result->files.push_back({name,st,legacy});
            result->used+=st.st_size;
            result->legacy=result->legacy || legacy;
        }
    } while(FindNextFileA(guard.handle,&find));
#endif
    std::sort(result->files.begin(),result->files.end(),[](const Entry &a,const Entry &b) {
        if(a.legacy!=b.legacy)return a.legacy;
#if defined(Q_OS_UNIX)
        return a.identity.st_mtim.tv_sec==b.identity.st_mtim.tv_sec ?
            a.identity.st_mtim.tv_nsec<b.identity.st_mtim.tv_nsec : a.identity.st_mtim.tv_sec<b.identity.st_mtim.tv_sec;
#else
        return oma_mtime_seconds(&a.identity)<oma_mtime_seconds(&b.identity);
#endif
    });
    QStorageInfo volume(QFileInfo(path).absolutePath());
    if(volume.isValid() && volume.isReady())result->free=volume.bytesAvailable();
    return result;
}
bool otherEditorRunning() {
    // Older builds predate the reader lease. Conservatively leave their
    // caches alone too, even when their profile cannot be inspected.
#if defined(Q_OS_UNIX)
    for(const QString &pid:QDir("/proc").entryList(QDir::Dirs|QDir::NoDotAndDotDot)) {
        bool numeric=false;const auto id=pid.toLongLong(&numeric);
        if(!numeric || id==getpid())continue;
        QFile comm("/proc/"+pid+"/comm");
        if(comm.open(QIODevice::ReadOnly) && comm.readAll().trimmed()=="omaimage")return true;
    }
    return false;
#else
    HANDLE snapshot=CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS,0);
    if(snapshot==INVALID_HANDLE_VALUE)return false;
    const bool found=[&] {
        PROCESSENTRY32W entry{};
        entry.dwSize=sizeof(entry);
        if(!Process32FirstW(snapshot,&entry))return false;
        do {
            if(entry.th32ProcessID==GetCurrentProcessId())continue;
            const QString name=QString::fromWCharArray(entry.szExeFile);
            if(name.compare("omaimage.exe",Qt::CaseInsensitive)==0)return true;
        } while(Process32NextW(snapshot,&entry));
        return false;
    }();
    CloseHandle(snapshot);
    return found;
#endif
}
}

ResourceSettings::ResourceSettings(QObject *parent):QObject(parent) {
    QSettings settings;
    m_scratch=settings.value("performance/scratchFolders").toStringList();
    configureScratch();
    const int saved=settings.value("performance/memoryMiB",settings.value("prefs/tileCacheMb",0)).toInt();
    m_memoryMiB=saved==0 ? 0 : qBound(64,saved,maximumMemoryMiB());
    m_diskGiB=qBound(1,settings.value("performance/diskCacheGiB",4).toInt(),1024);
    oma_prefs_set_tile_cache_mb(m_memoryMiB ? m_memoryMiB : automaticMemoryMiB());
    m_pool.setMaxThreadCount(1);m_timer.setInterval(30000);
    connect(&m_timer,&QTimer::timeout,this,&ResourceSettings::refreshCache);
}
void ResourceSettings::configureScratch() {
    std::vector<std::string> paths;
    for(const auto &folder:m_scratch)
        if(QDir::isAbsolutePath(folder))paths.push_back(folder.toStdString());
    const auto fallback=cachePath().toStdString();
    if(std::find(paths.begin(),paths.end(),fallback)==paths.end())paths.push_back(fallback);
    oma::core::setTileSwapDirectories(paths);
}
QString ResourceSettings::scratchFolder(const QUrl &url) const {
    if(!url.isLocalFile())return {};
    const QFileInfo info(url.toLocalFile());
    return info.isDir() && info.isWritable() ? info.canonicalFilePath() : QString();
}
QString ResourceSettings::scratchInfo(const QString &folder) const {
    if(!QFileInfo(folder).isDir())return tr("Unavailable");
    const QStorageInfo disk(folder);
    if(!disk.isValid() || !disk.isReady() || disk.isReadOnly())return tr("Unavailable");
    return tr("%1 free").arg(QLocale().formattedDataSize(disk.bytesAvailable()));
}
QString ResourceSettings::setScratchFolders(const QStringList &folders) {
    if(folders==m_scratch)return {};
    QStringList clean;
    for(const auto &folder:folders) {
        const auto path=scratchFolder(QUrl::fromLocalFile(folder));
        // A saved removable disk can be offline during a reorder.
        if(path.isEmpty() && m_scratch.contains(folder)) {clean<<folder;continue;}
        if(path.isEmpty() || clean.contains(path))return tr("Choose distinct, writable scratch folders.");
        QTemporaryFile probe(QDir(path).filePath(".omaimage-test-XXXXXX"));
        if(!probe.open() || probe.write("test")!=4 || !probe.flush())
            return tr("Cannot write to %1. Choose another scratch folder.").arg(path);
        clean<<path;
    }
    QSettings settings;
    settings.setValue("performance/scratchFolders",clean);
    settings.sync();
    if(settings.status()!=QSettings::NoError)return tr("Could not save scratch preferences.");
    m_scratch=clean;configureScratch();emit scratchChanged();
    return {};
}
ResourceSettings::~ResourceSettings() {m_timer.stop();m_pool.waitForDone();}
int ResourceSettings::systemMemoryMiB() const {return oma_prefs_system_memory_mb();}
int ResourceSettings::maximumMemoryMiB() const {return oma_prefs_max_memory_mb();}
int ResourceSettings::automaticMemoryMiB() const {return qBound(64,systemMemoryMiB()/4,qMin(8192,maximumMemoryMiB()));}
int ResourceSettings::effectiveMemoryMiB() const {return oma_prefs_get_tile_cache_mb();}
QString ResourceSettings::cachePath() const {return QString::fromUtf8(oma_prefs_cache_path());}
QString ResourceSettings::cacheUsage() const {
    if(m_used<0)return tr("Calculating cache usage…");
    const QString used=QLocale().formattedDataSize(m_used);
    return m_free<0 ? tr("%1 used").arg(used) : tr("%1 used · %2 free on disk").arg(used,QLocale().formattedDataSize(m_free));
}
void ResourceSettings::apply(int memoryMiB,int diskGiB) {
    m_memoryMiB=memoryMiB==0 ? 0 : qBound(64,memoryMiB,maximumMemoryMiB());
    m_diskGiB=qBound(1,diskGiB,1024);
    oma_prefs_set_tile_cache_mb(m_memoryMiB ? m_memoryMiB : automaticMemoryMiB());
    QSettings s;s.setValue("performance/memoryMiB",m_memoryMiB);s.setValue("performance/diskCacheGiB",m_diskGiB);
    emit memoryChanged();emit cacheChanged();refreshCache();
}
void ResourceSettings::startMaintenance() {m_timer.start();refreshCache();}
void ResourceSettings::refreshCache() {maintain(false);}
void ResourceSettings::clearCache() {maintain(true);}
void ResourceSettings::revealCache() {QDir().mkpath(cachePath());QDesktopServices::openUrl(QUrl::fromLocalFile(cachePath()));}
void ResourceSettings::maintain(bool clear) {
    if(m_busy) {m_again=true;m_clearPending|=clear;return;}
    m_busy=true;emit cacheChanged();
    const QString path=cachePath();
    m_pool.start([this,path,clear] {
        auto scan=scanCache(path);
        QMetaObject::invokeMethod(this,[this,scan,clear,path] {
            const qint64 limit=clear ? 0 : qint64(m_diskGiB)<<30;
            int removed=0,remaining=int(scan->files.size());bool deferred=false;
            if(scan->error.isEmpty() && (clear ? remaining>0 : scan->used>limit || scan->legacy)) {
                // The decision and deletion stay on the engine's main thread.
                // No document can open between this check and releasing the
                // exclusive lease; background scanning never deletes a file.
                if(otherEditorRunning() || !oma_cache_cleanup_begin())deferred=true;
                else {
                    for(const auto &entry:scan->files) {
                        if((!clear && !entry.legacy && scan->used<=limit) || removed==128)break;
#if defined(Q_OS_UNIX)
                        struct stat st{};
                        if(fstatat(scan->fd,entry.name.constData(),&st,AT_SYMLINK_NOFOLLOW) ||
                           !S_ISREG(st.st_mode) || st.st_ino!=entry.identity.st_ino || st.st_dev!=entry.identity.st_dev ||
                           st.st_size!=entry.identity.st_size || st.st_mtim.tv_sec!=entry.identity.st_mtim.tv_sec ||
                           st.st_mtim.tv_nsec!=entry.identity.st_mtim.tv_nsec)continue;
                        if(!unlinkat(scan->fd,entry.name.constData(),0)) {scan->used-=st.st_size;++removed;--remaining;}
#else
                        // No identity re-check: deletion is by name only (the
                        // race-hardened descriptor pattern has no Windows twin).
                        if(QFile::remove(path + "/" + QString::fromUtf8(entry.name))) {
                            scan->used-=entry.identity.st_size;++removed;--remaining;
                        }
#endif
                    }
                    oma_cache_cleanup_end();
                }
            }
            m_used=scan->used;m_free=scan->free;m_busy=false;
            if(removed) {
                QStorageInfo volume(QFileInfo(cachePath()).absolutePath());
                if(volume.isValid() && volume.isReady())m_free=volume.bytesAvailable();
            }
            const bool more=clear ? remaining>0 : scan->used>limit;
            m_status=!scan->error.isEmpty() ? tr("Could not read the cache: %1").arg(scan->error) :
                deferred ? tr("Cache still in use by a document, copied layers or another OmaImage window. Try again after closing them or on the next launch.") :
                more ? tr("Some cache files could not be removed. Close any apps using them and try again.") :
                clear ? tr("Disk cache cleared. Reusable images will rebuild when needed.") :
                removed ? tr("Removed %1 older cache files.").arg(removed) : QString();
            emit cacheChanged();
            // Bound each main-thread deletion batch. A clear request retries
            // only while making progress, never indefinitely against open work.
            if(removed==128 && more) {m_again=true;m_clearPending|=clear;}
            if(m_again) {const bool nextClear=m_clearPending;m_again=m_clearPending=false;maintain(nextClear);}
        },Qt::QueuedConnection);
    });
}
