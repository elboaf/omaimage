#include "documentpath.h"
#include "sessionrecovery.h"
#include "typography.h"
#include <cmath>
#include "colourpipeline.h"
#include "resourcemodel.h"
#include "../core/api/bridge.h"
#include "../core/api/toolstack.h"
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QEvent>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QGuiApplication>
#include <QJSValue>
#include <QLockFile>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSettings>
#include <QStandardPaths>
#include <QStorageInfo>
#include <QUuid>
#include <QUrl>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <climits>

namespace {
const QRegularExpression sessionName(QStringLiteral("^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$"));
const QRegularExpression snapshotName(QStringLiteral("^document-[0-9a-f-]{36}\\.psb$"));
// Snapshots from builds before PSD-only recovery. Nothing reads XCF any more,
// so a session holding them can never restore; they are only ever removed.
const QRegularExpression legacySnapshotName(QStringLiteral("^document-[0-9a-f-]{36}\\.xcf$"));
const QRegularExpression resourceName(QStringLiteral("^resource-[0-9a-f-]{36}\\.(vbr|gbr|gih|ggr|pat|rgba)$"));
const QRegularExpression shapeName(QStringLiteral("^shape-[0-9a-f-]{36}\\.json$"));
const QRegularExpression trimapName(QStringLiteral("^trimap-[0-9a-f-]{36}\\.bin$"));
const QRegularExpression digestText(QStringLiteral("^[0-9a-f]{64}$"));
// inode:size:mtime. Older sessions also led with the device number; those
// still parse, and simply no longer match, so their files are not reopened.
const QRegularExpression identityText(QStringLiteral("^([0-9]{1,20}:)?[0-9]{1,20}:[0-9]{1,20}:-?[0-9]{1,20}\\.[0-9]{9}$"));
QJsonObject smartSourceState(int index) {
    const int owner=oma_docs_smart_owner(index);
    const QString key=QString::fromUtf8(oma_docs_smart_key(index));
    return owner>=0 && !key.isEmpty() ? QJsonObject{{"owner",owner},{"key",key}} : QJsonObject{};
}
using DocumentPath::sourceIdentity;
bool reopenPath(const QString &path,const QString &root);
constexpr auto privateDirectory=QFileDevice::ReadOwner|QFileDevice::WriteOwner|QFileDevice::ExeOwner;
constexpr qint64 maximumManifest=1024*1024;
constexpr qint64 maximumShape=8*1024*1024;
bool validTextState(const QJsonObject &,int document,const QString &revision);
bool validPenState(const QJsonObject &,int document,const QString &revision);
bool validCropState(const QJsonObject &,int document,const QString &revision);
bool validTransformState(const QJsonObject &,int document,const QString &revision);
bool validPolygonState(const QJsonObject &,int document,const QString &revision);
bool validForegroundState(const QJsonObject &,int document,const QString &revision,bool requireBlob);
QString foregroundCapsuleToken(QJsonObject capsule);
bool validFilterState(const QJsonObject &,int document,const QString &revision);
bool validStyleState(const QJsonObject &,int document,const QString &revision);
QString compactToken(const QJsonObject &);
QString uuid() { return QUuid::createUuid().toString(QUuid::WithoutBraces); }
QString stamp() { return QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs); }
bool ownedDirectory(const QString &path) {
    const QFileInfo info(path);
#if defined(Q_OS_UNIX)
    return info.isDir() && !info.isSymLink() && info.ownerId()==getuid();
#else
    return info.isDir() && !info.isSymLink();
#endif
}
bool syncDirectory(const QString &path) {
#if defined(Q_OS_UNIX)
    const int fd=::open(QFile::encodeName(path).constData(),O_RDONLY|O_DIRECTORY|O_CLOEXEC);
    if(fd<0)return false;
    const bool ok=::fsync(fd)==0;::close(fd);return ok;
#else
    // Windows cannot flush a directory entry itself; the files in it are
    // flushed individually and the rename journal carries the rest.
    return true;
#endif
}
QByteArray digest(const QString &path,bool durable=false) {
    if(QFileInfo(path).isSymLink())return {};
    QFile file(path);if(!file.open(QIODevice::ReadOnly))return {};
    QCryptographicHash hash(QCryptographicHash::Sha256);
    if(!hash.addData(&file) || (durable && ::fsync(file.handle())))return {};
    return hash.result().toHex();
}
QSet<QString> referencedResourceFiles(const QJsonObject &object) {
    QSet<QString> files;
    for(auto it=object.begin();it!=object.end();++it) {
        if(it.value().isObject())files.unite(referencedResourceFiles(it.value().toObject()));
        else if((it.key()=="native" || it.key()=="original" || it.key()=="file") && it.value().isString())files.insert(it.value().toString());
    }
    return files;
}
QSet<QString> journalFiles(const QJsonArray &documents,const QJsonArray &resources,const QJsonObject &staged) {
    QSet<QString> files;
    for(const auto &value:documents) {
        // A reopen record names the user's own file, never a recovery file.
        if(value.toObject()["reopen"].toBool())continue;
        files.insert(value.toObject()["file"].toString());
        if(value.toObject().contains("foreground"))files.insert(value.toObject()["foreground"].toObject()["blob"].toObject()["file"].toString());
    }
    for(const auto &value:resources)for(const auto &blob:value.toObject()["blobs"].toArray())files.insert(blob.toObject()["file"].toString());
    for(const auto &key:staged.keys())for(const auto &blob:staged[key].toObject()["blobs"].toArray())files.insert(blob.toObject()["file"].toString());
    return files;
}
qint64 resourceBytes(const QJsonArray &resources) {
    qint64 total=0;
    for(const auto &value:resources)for(const auto &blob:value.toObject()["blobs"].toArray())total+=blob.toObject()["bytes"].toVariant().toLongLong();
    return total;
}
qint64 stagedBytes(const QJsonObject &staged) {
    qint64 total=0;
    for(const auto &key:staged.keys())for(const auto &blob:staged[key].toObject()["blobs"].toArray())total+=blob.toObject()["bytes"].toVariant().toLongLong();
    return total;
}
QJsonObject filteredResource(QJsonObject item,const QJsonObject &tokens) {
    auto state=item["state"].toObject(),drafts=state["drafts"].toObject();
    auto ui=item["ui"].toObject(),dialogs=ui["dialogs"].toObject();
    auto saved=item["tokens"].toObject();
    for(const auto &key:saved.keys())if(saved[key]!=tokens[key]) {saved.remove(key);drafts.remove(key);dialogs.remove(key);}
    // A frame editor belongs to its parent pipe, never to a later brush.
    if(drafts.value("bitmap").toObject()["parameters"].toObject()["pipeFrame"].toBool() && !drafts.contains("pipe")) {
        saved.remove("bitmap");drafts.remove("bitmap");dialogs.remove("bitmap");
    }
    if(drafts.isEmpty())return {};
    const auto files=referencedResourceFiles(drafts);QJsonArray names,blobs;
    for(const auto &name:state["files"].toArray())if(files.contains(name.toString()))names.append(name);
    for(const auto &blob:item["blobs"].toArray())if(files.contains(blob.toObject()["file"].toString()))blobs.append(blob);
    state["drafts"]=drafts;state["files"]=names;ui["dialogs"]=dialogs;
    item["state"]=state;item["ui"]=ui;item["tokens"]=saved;item["blobs"]=blobs;
    return item;
}
bool validResources(const QJsonArray &resources,const QString &directory,QSet<QString> &allFiles) {
    if(resources.size()>3)return false;
    QSet<int> kinds;
    for(const auto &value:resources) {
        const auto item=value.toObject();const int kind=item["kind"].toInt(-1);
        const auto state=item["state"].toObject(),tokens=item["tokens"].toObject(),drafts=state["drafts"].toObject();
        const auto ui=item["ui"].toObject();
        if(kind<0 || kind>2 || kinds.contains(kind) || state["kind"].toInt(-1)!=kind || state["version"].toInt()!=1 ||
           drafts.isEmpty() || drafts.keys()!=tokens.keys() || ui["version"].toInt()!=1 || ui["dialogs"].toObject().keys()!=drafts.keys() ||
           !state["files"].isArray() || state["files"].toArray().size()>8 || !item["blobs"].isArray())return false;
        for(const auto &key:tokens.keys()) {
            const bool supported=kind==0 ? (key=="generated" || key=="bitmap" || key=="pipe") : kind==1 ? key=="pattern" : key=="gradient";
            if(!supported || !sessionName.match(tokens[key].toString()).hasMatch())return false;
        }
        QSet<QString> names;
        for(const auto &file:state["files"].toArray()) {
            const QString name=file.toString();
            if(!resourceName.match(name).hasMatch() || names.contains(name) || allFiles.contains(name))return false;
            names.insert(name);allFiles.insert(name);
        }
        if(names!=referencedResourceFiles(drafts) || item["blobs"].toArray().size()!=names.size())return false;
        for(const auto &blob:item["blobs"].toArray()) {
            const auto record=blob.toObject();const QString name=record["file"].toString();const QFileInfo file(directory+"/"+name);
            if(!names.remove(name) || !digestText.match(record["sha256"].toString()).hasMatch() || !file.isFile() || file.isSymLink() ||
               file.size()<=0 || file.size()>qint64(512)*1024*1024 || file.size()!=record["bytes"].toVariant().toLongLong())return false;
        }
        kinds.insert(kind);
    }
    return true;
}
bool validStaged(const QJsonObject &staged,bool requireBlobs=true) {
    if(staged.size()>2)return false;
    for(auto it=staged.begin();it!=staged.end();++it) {
        const auto item=it.value().toObject(),state=item["state"].toObject();
        if(!sessionName.match(item["token"].toString()).hasMatch() || state["version"].toInt()!=1 ||
           QJsonDocument(state).toJson(QJsonDocument::Compact).size()>65536)return false;
        if(it.key()=="pressure") {
            if(!state["curves"].isArray() || state["curves"].toArray().size()!=2 || item.contains("blobs"))return false;
        } else if(it.key()=="shape") {
            if(!state["capture"].isBool() || !state["name"].isString() || !state["errors"].isArray() ||
               state.contains("geometry") || state.contains("sources") || !item["revision"].isString() ||
               item["revision"].toString().isEmpty() || item["revision"].toString().size()>32)return false;
            if(!requireBlobs && !item.contains("blobs"))continue;
            if(!item["blobs"].isArray() || item["blobs"].toArray().size()!=1)return false;
            const auto blob=item["blobs"].toArray().first().toObject();
            const double bytes=blob["bytes"].toDouble();
            if(!shapeName.match(blob["file"].toString()).hasMatch() || !digestText.match(blob["sha256"].toString()).hasMatch() ||
               bytes<=0 || bytes>maximumShape || bytes!=qint64(bytes))return false;
        } else return false;
    }
    return true;
}
QJsonObject readManifest(const QString &directory) {
    if(!ownedDirectory(directory))return {};
    QFile file(directory+"/session.json");
    if(QFileInfo(file).isSymLink() || file.size()>maximumManifest || !file.open(QIODevice::ReadOnly))return {};
    QJsonParseError error;
    const auto doc=QJsonDocument::fromJson(file.read(maximumManifest+1),&error);
    if(error.error!=QJsonParseError::NoError || !doc.isObject())return {};
    const auto root=doc.object();
    const int version=root["version"].toInt();
    if(version<1 || version>11 || !root["documents"].isArray() || root["documents"].toArray().size()>256 ||
       (version>=2 && !root["resources"].isArray()) || (version==1 && root.contains("resources")) ||
       (version>=3 && !root["staged"].isObject()) || (version<3 && root.contains("staged")) ||
       (version<4 && root["staged"].toObject().contains("shape")))return {};
    QSet<QString> files;QSet<int> ids;QHash<int,int> smartOwners;int textCount=0,penCount=0,cropCount=0,transformCount=0,polygonCount=0,foregroundCount=0;
    for(const auto &value:root["documents"].toArray()) {
        const auto item=value.toObject();const auto name=item["file"].toString();
        // An unedited document is only a reference to its own file: nothing of
        // it lives here, and its path may not lead back into recovery storage.
        // Whether the file is still the same one is decided at restore, per
        // document, so a moved original never blocks the edited ones.
        if(item.contains("reopen")) {
            if(version<10 || item["reopen"]!=QJsonValue(true) || !item["original"].isString() ||
               (item.contains("input") && (!item["input"].isString() || item["input"].toString().isEmpty() ||
                                           item["input"].toString().size()>256)) ||
               !reopenPath(item["original"].toString(),QFileInfo(directory).absolutePath()) ||
               !identityText.match(item["source"].toString()).hasMatch() || !item["revision"].isString() ||
               item["id"].toInt(-1)<0 || ids.contains(item["id"].toInt()))return {};
            for(const char *key:{"file","bytes","sha256","smartSource","text","pen","crop","transform","polygon","foreground","filter","style"})
                if(item.contains(QLatin1String(key)))return {};
            ids.insert(item["id"].toInt());continue;
        }
        const QFileInfo info(directory+"/"+name);
        if(!snapshotName.match(name).hasMatch() || files.contains(name) ||
           !item["original"].isString() || item["original"].toString().size()>16384 ||
           item["id"].toInt(-1)<0 || ids.contains(item["id"].toInt()) ||
           !digestText.match(item["sha256"].toString()).hasMatch() ||
           !info.isFile() || info.isSymLink() || info.size()<=0 ||
           info.size()!=item["bytes"].toVariant().toLongLong())return {};
        files.insert(name);ids.insert(item["id"].toInt());
        if(item.contains("smartSource")) {
            const auto source=item["smartSource"].toObject();
            if(version<9 || !item["smartSource"].isObject() || source["owner"].toInt(-1)<0 ||
                source["owner"].toInt()==item["id"].toInt() || !sessionName.match(source["key"].toString()).hasMatch())return {};
            smartOwners.insert(item["id"].toInt(),source["owner"].toInt());
        }
        if(item.contains("text") && (version<5 || ++textCount>1 || !item["text"].isObject() ||
            root["current"].toInt(-1)!=item["id"].toInt() ||
            !validTextState(item["text"].toObject(),item["id"].toInt(),item["revision"].toString())))return {};
        // The pen holds one path in one document, so at most one capsule, and
        // only on the document that was current when it was captured.
        if(item.contains("pen") && (version<6 || ++penCount>1 || !item["pen"].isObject() ||
            root["current"].toInt(-1)!=item["id"].toInt() ||
            !validPenState(item["pen"].toObject(),item["id"].toInt(),item["revision"].toString())))return {};
        // One tool is active at a time, so at most one pending crop, on the
        // document that was current when it was captured.
        if(item.contains("crop") && (version<7 || ++cropCount>1 || !item["crop"].isObject() ||
            root["current"].toInt(-1)!=item["id"].toInt() ||
            !validCropState(item["crop"].toObject(),item["id"].toInt(),item["revision"].toString())))return {};
        // One tool at a time, so a crop and a transform can never both be
        // pending; the reader still checks each on its own terms.
        if(item.contains("transform") && (version<7 || ++transformCount>1 || !item["transform"].isObject() ||
            cropCount>0 || root["current"].toInt(-1)!=item["id"].toInt() ||
            !validTransformState(item["transform"].toObject(),item["id"].toInt(),item["revision"].toString())))return {};
        if(item.contains("polygon") && (version<7 || ++polygonCount>1 || !item["polygon"].isObject() ||
            cropCount>0 || transformCount>0 || root["current"].toInt(-1)!=item["id"].toInt() ||
            !validPolygonState(item["polygon"].toObject(),item["id"].toInt(),item["revision"].toString())))return {};
        // A trimap is one tool's state too, and it carries its own file.
        if(item.contains("foreground")) {
            if(version<8 || ++foregroundCount>1 || !item["foreground"].isObject() ||
               cropCount>0 || transformCount>0 || polygonCount>0 || root["current"].toInt(-1)!=item["id"].toInt() ||
               !validForegroundState(item["foreground"].toObject(),item["id"].toInt(),item["revision"].toString(),true))return {};
            const auto blob=item["foreground"].toObject()["blob"].toObject();const QString blobName=blob["file"].toString();
            const QFileInfo blobInfo(directory+"/"+blobName);
            if(files.contains(blobName) || !blobInfo.isFile() || blobInfo.isSymLink() ||
               blobInfo.size()<=0 || blobInfo.size()!=qint64(blob["bytes"].toDouble()))return {};
            files.insert(blobName);
        }
        // Effect sessions: at most one of each, on the current document.
        if(item.contains("filter") && (version<8 || !item["filter"].isObject() || root["current"].toInt(-1)!=item["id"].toInt() ||
            !validFilterState(item["filter"].toObject(),item["id"].toInt(),item["revision"].toString())))return {};
        if(item.contains("style") && (version<8 || !item["style"].isObject() || item.contains("filter") || root["current"].toInt(-1)!=item["id"].toInt() ||
            !validStyleState(item["style"].toObject(),item["id"].toInt(),item["revision"].toString())))return {};
    }
    for(auto it=smartOwners.begin();it!=smartOwners.end();++it) {
        QSet<int> visited;int id=it.key();
        while(smartOwners.contains(id)) {if(visited.contains(id))return {};visited.insert(id);id=smartOwners.value(id);}
    }
    if(!validResources(root["resources"].toArray(),directory,files))return {};
    if(!validStaged(root["staged"].toObject()))return {};
    const auto staged=root["staged"].toObject();
    for(const auto &key:staged.keys())for(const auto &value:staged[key].toObject()["blobs"].toArray()) {
        const auto blob=value.toObject();const auto name=blob["file"].toString();const QFileInfo file(directory+"/"+name);
        if(files.contains(name) || !file.isFile() || file.isSymLink() ||
           file.size()!=blob["bytes"].toVariant().toLongLong())return {};
        files.insert(name);
    }
    return root;
}
bool stagedStates(const QJsonObject &staged,const QString &directory,QJsonObject &states) {
    for(const auto &key:staged.keys()) {
        const auto record=staged[key].toObject();auto state=record["state"].toObject();
        if(key=="shape") {
            const auto blob=record["blobs"].toArray().first().toObject();QFile file(directory+"/"+blob["file"].toString());
            if(QFileInfo(file).isSymLink() || !file.open(QIODevice::ReadOnly))return false;
            const auto data=file.read(maximumShape+1);
            if(data.size()!=blob["bytes"].toVariant().toLongLong() ||
               QCryptographicHash::hash(data,QCryptographicHash::Sha256).toHex()!=blob["sha256"].toString().toLatin1())return false;
            QJsonParseError error;const auto geometry=QJsonDocument::fromJson(data,&error).object();
            if(error.error!=QJsonParseError::NoError || geometry["version"].toInt()!=1 ||
               !geometry["sources"].isArray() || !geometry["geometry"].isObject())return false;
            state["sources"]=geometry["sources"];state["geometry"]=geometry["geometry"];
        }
        states[key]=state;
    }
    return true;
}
int indexOf(int id) {
    for(int i=0;i<oma_docs_count();++i)if(oma_docs_id(i)==id)return i;
    return -1;
}
bool isWithin(const QString &path,const QString &root) {
    return path==root || path.startsWith(root+"/");
}
// A reopenable original: absolute and already clean (the engine receives it
// byte for byte), with no link resolving into recovery storage.
bool reopenPath(const QString &path,const QString &root) {
    if(!QDir::isAbsolutePath(path) || QDir::cleanPath(path)!=path || path.contains(QChar(0)) ||
       path.toUtf8().size()>=PATH_MAX || isWithin(path,root))return false;
    const QString canonical=QFileInfo(path).canonicalFilePath();
    return canonical.isEmpty() || !isWithin(canonical,root);
}
// Empty unless the document can be remembered by its file alone: unedited
// by the engine's own measure, a real file, and no tool or source state.
QString reopenSource(int index,const QString &root,bool controls) {
    const QString path=QString::fromUtf8(oma_docs_path(index));
    if(controls || oma_docs_is_dirty(index) || oma_docs_needs_save_as(index) || oma_docs_is_untitled(index) ||
       !smartSourceState(index).isEmpty() || !reopenPath(path,root) || !*oma_docs_open_input(index))return {};
    // The identity the engine took before it read (or after it saved) the
    // file: if the file has been replaced since, these pixels exist only here.
    const QString opened=QString::fromUtf8(oma_docs_source_identity(index));
    return !opened.isEmpty() && sourceIdentity(path)==opened ? opened : QString();
}
QString resolvedSaveLocation(const QString &path) {
    // A destination may not exist yet. Resolve each actual symlink before
    // handling '..', including dangling links that canonicalFilePath omits.
    QString absolute=QDir::isAbsolutePath(path) ? path : QDir::currentPath()+"/"+path;
    QStringList pending=absolute.split('/',Qt::SkipEmptyParts);
    QString resolved="/";int links=0;
    while(!pending.isEmpty()) {
        const QString part=pending.takeFirst();
        if(part==".")continue;
        if(part=="..") {resolved=QFileInfo(resolved).absolutePath();continue;}
        const QString candidate=QDir(resolved).filePath(part);
        if(QFileInfo(candidate).isSymLink()) {
            if(++links>40)return {};
            const QString destination=QFileInfo(candidate).symLinkTarget();
            if(destination.isEmpty())return {};
            resolved=QDir::isAbsolutePath(destination)?destination:QDir(resolved).filePath(destination);
            pending=destination.split('/',Qt::SkipEmptyParts)+pending;
        } else resolved=candidate;
    }
    return resolved;
}
}

struct SessionRecovery::Handoff {
    std::unique_ptr<QLockFile> lock;
    QJsonObject manifest;
    QHash<int,int> documents; // new native ID -> earlier session ID
    std::array<QJsonObject,3> resourceTokens; // tokens assigned to restored editors
    QJsonObject stagedTokens;
    QHash<int,QString> textEpochs; // restored document ID -> editor lifetime
    QHash<int,QString> penTokens;  // restored document ID -> pen state at restore
    QHash<int,QString> cropTokens; // restored document ID -> crop rectangle at restore
    QHash<int,QString> transformTokens; // restored document ID -> transform at restore
    QHash<int,QString> polygonTokens;   // restored document ID -> polygon vertices at restore
    QHash<int,QString> foregroundTokens; // restored document ID -> trimap capsule at restore
    QHash<int,QString> filterTokens;     // restored document ID -> filter session at restore
    QHash<int,QString> styleTokens;      // restored document ID -> style session at restore
};

SessionRecovery::SessionRecovery(ColourPipeline &colour,std::function<QString()> ready,
                                 std::function<void()> refresh,QObject *parent)
    :QObject(parent),m_colour(colour),m_ready(std::move(ready)),m_refresh(std::move(refresh)) {
    connect(&m_timer,&QTimer::timeout,this,&SessionRecovery::poll);
}
SessionRecovery::~SessionRecovery() = default;
void SessionRecovery::setPolicy(const Policy &policy) {
    if(!m_started && policy.intervalMs>=0 && policy.idleMs>=0 && policy.pollMs>0 && policy.maximumBytes>0)m_policy=policy;
}
bool SessionRecovery::fail(const QString &message) {
    const bool different=m_error!=message;m_error=message;emit changed();
    if(different)emit problem(message);
    return false;
}
bool SessionRecovery::start(const QString &root,bool automatic) {
    if(m_started)return true;
    m_root=QDir::cleanPath(root.isEmpty() ? QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation)+"/recovery" : QFileInfo(root).absoluteFilePath());
    if(!QDir().mkpath(m_root) || !ownedDirectory(m_root) || !QFile::setPermissions(m_root,privateDirectory))
        return fail(tr("Recovery storage could not be opened. Save your documents to keep your work."));
    m_root=QFileInfo(m_root).canonicalFilePath();
    m_directory=m_root+"/"+uuid();
    if(!QDir().mkdir(m_directory) || !QFile::setPermissions(m_directory,privateDirectory))
        return fail(tr("A private recovery session could not be created."));
    m_lock=std::make_unique<QLockFile>(m_directory+"/session.lock");
    m_lock->setStaleLockTime(0);
    if(!m_lock->tryLock())return fail(tr("The recovery session could not be locked."));
    m_started=true;m_automatic=automatic;m_input.start();m_clock.start();
    QCoreApplication::instance()->installEventFilter(this);
    m_timer.start(m_policy.pollMs);rescan();emit changed();return true;
}
void SessionRecovery::setAutomatic(bool enabled) {
    m_automatic=enabled;QSettings().setValue("recovery/enabled",enabled);emit changed();
}
bool SessionRecovery::eventFilter(QObject *,QEvent *event) {
    switch(event->type()) {
    case QEvent::KeyPress: case QEvent::MouseButtonPress: case QEvent::MouseButtonRelease:
    case QEvent::MouseMove: case QEvent::Wheel: case QEvent::TabletPress:
    case QEvent::TabletMove: case QEvent::TabletRelease: case QEvent::TouchBegin:
    case QEvent::TouchUpdate: case QEvent::TouchEnd: m_input.restart();break;
    default:break;
    }
    return false;
}
QString SessionRecovery::savePathError(const QUrl &url) const {
    if(m_root.isEmpty() || !url.isLocalFile())return {};
    const QFileInfo file(url.toLocalFile());
    const QString resolved=resolvedSaveLocation(url.toLocalFile());
    if(resolved.isEmpty())return tr("This destination contains an unresolved file link. Choose another location.");
    if(isWithin(QDir::cleanPath(file.absoluteFilePath()),m_root) || isWithin(resolved,m_root))
        return tr("Choose a permanent folder outside recovery storage for this document.");
    return {};
}
QJsonObject SessionRecovery::viewState() const {
    return {{"config",m_colour.configPath()==ColourPipeline::defaultConfigPath() ? "oma://colour/1" : m_colour.configPath()},
            {"display",m_colour.display()},{"view",m_colour.view()},{"exposure",m_colour.exposure()},
            {"input",m_colour.inputSpace()},{"output",m_colour.outputSpace()}};
}
bool SessionRecovery::publish(const QJsonArray &records,const QJsonArray &resources,const QJsonObject &staged) {
    if(QFileInfo(m_directory+"/session.json").isSymLink())
        return fail(tr("The recovery manifest was replaced by a link. Earlier snapshots have been kept."));
    QJsonArray ordered;
    for(int i=0;i<oma_docs_count();++i)for(const auto &value:records)
        if(value.toObject()["id"].toInt()==oma_docs_id(i))ordered.append(value);
    // Version11 stores PSB checkpoints; older builds must leave
    // these sessions intact instead of interpreting them as native snapshots.
    const int version=11;
    const auto data=QJsonDocument(QJsonObject{{"version",version},{"updated",stamp()},
        {"current",oma_docs_id(oma_docs_current())},{"colour",viewState()},{"documents",ordered},{"resources",resources},{"staged",staged}}).toJson(QJsonDocument::Compact);
    if(data.size()>maximumManifest)return fail(tr("Too many documents for the recovery manifest. Earlier snapshots are still available."));
    QSaveFile file(m_directory+"/session.json");
    if(!file.open(QIODevice::WriteOnly) || !file.setPermissions(QFileDevice::ReadOwner|QFileDevice::WriteOwner) ||
       file.write(data)!=data.size() || !file.commit())
        return fail(tr("The recovery manifest could not be saved. Earlier snapshots are still available."));
    // QSaveFile syncs the file before rename; sync the directory entry too.
    // After commit the new manifest owns its files even if directory sync fails.
    m_records=ordered;m_resources=resources;m_staged=staged;m_publishedView=viewState();m_publishedCurrent=oma_docs_id(oma_docs_current());
    if(!syncDirectory(m_directory))return fail(tr("Recovery storage could not be synchronized. Save your documents to keep your work."));
    m_error.clear();
    if(ordered.isEmpty() && resources.isEmpty() && !staged.isEmpty())
        m_status=tr("Editor drafts copied at %1.").arg(QTime::currentTime().toString("HH:mm:ss"));
    return true;
}
void SessionRecovery::cleanFiles(const QString &directory,const QSet<QString> &keep) {
    if(!ownedDirectory(directory))return;
    for(const QFileInfo &file:QDir(directory).entryInfoList(QDir::Files|QDir::NoDotAndDotDot)) {
        if(file.isSymLink() || (!snapshotName.match(file.fileName()).hasMatch() && !legacySnapshotName.match(file.fileName()).hasMatch() &&
           !resourceName.match(file.fileName()).hasMatch() && !shapeName.match(file.fileName()).hasMatch() && !trimapName.match(file.fileName()).hasMatch()) ||
           keep.contains(file.fileName()))continue;
        bool artwork=false;
        for(int i=0;i<oma_docs_count();++i) {
            const QFileInfo source(QString::fromUtf8(oma_docs_path(i)));
            if(source.canonicalFilePath()==file.canonicalFilePath()) {artwork=true;break;}
        }
        if(!artwork)QFile::remove(file.absoluteFilePath());
    }
}
bool SessionRecovery::checkpoint(int index) {
    if(index<0 || index>=oma_docs_count())return true;
    const int id=oma_docs_id(index);const auto revision=QString::number(oma_docs_revision(index));
    const QString original=QString::fromUtf8(oma_docs_path(index));
    QString controlError;const auto text=textUi(index,controlError);if(!controlError.isEmpty())return fail(controlError);
    const auto pen=penUi(index,controlError);if(!controlError.isEmpty())return fail(controlError);
    const auto crop=cropUi(index,controlError);if(!controlError.isEmpty())return fail(controlError);
    const auto transform=transformUi(index,controlError);if(!controlError.isEmpty())return fail(controlError);
    const auto polygon=polygonUi(index,controlError);if(!controlError.isEmpty())return fail(controlError);
    auto foreground=foregroundUi(index,controlError);if(!controlError.isEmpty())return fail(controlError);
    const auto filter=filterUi(index,controlError);if(!controlError.isEmpty())return fail(controlError);
    const auto style=styleUi(index,controlError);if(!controlError.isEmpty())return fail(controlError);
    const auto smartSource=smartSourceState(index);
    // An unedited document with its own file is remembered by that file: a
    // full snapshot of a large original stalls the window for no work.
    const QString source=reopenSource(index,m_root,!text.isEmpty() || !pen.isEmpty() || !crop.isEmpty() || !transform.isEmpty() ||
        !polygon.isEmpty() || !foreground.isEmpty() || !filter.isEmpty() || !style.isEmpty());
    bool stale=false;
    // The trimap file is written before either manifest path below; a path
    // that then fails leaves it for cleanFiles, which removes what no
    // manifest references.
    QString trimapFile;
    if(!foreground.isEmpty() && !foreground.contains("blob") && !attachForegroundBlob(foreground,trimapFile))return false;
    auto dropTrimap=[&] {if(!trimapFile.isEmpty()) {QFile::remove(m_directory+"/"+trimapFile);m_foregroundBlob={};m_foregroundBlobToken.clear();}};
    for(const auto &value:m_records) {
        const auto item=value.toObject();
        if(item["id"].toInt()==id && item["revision"].toString()==revision &&
           item["original"].toString()==original) {
            // A reference holds only while nothing was added and the file is
            // still the one opened. Otherwise these pixels exist only here.
            if(item["reopen"].toBool()) {
                if(!source.isEmpty() && item["source"].toString()==source)return true;
                stale=true;break;
            }
            auto updated=item;
            if(text.isEmpty())updated.remove("text");else updated["text"]=text;
            if(pen.isEmpty())updated.remove("pen");else updated["pen"]=pen;
            if(crop.isEmpty())updated.remove("crop");else updated["crop"]=crop;
            if(transform.isEmpty())updated.remove("transform");else updated["transform"]=transform;
            if(polygon.isEmpty())updated.remove("polygon");else updated["polygon"]=polygon;
            if(foreground.isEmpty())updated.remove("foreground");else updated["foreground"]=foreground;
            if(filter.isEmpty())updated.remove("filter");else updated["filter"]=filter;
            if(style.isEmpty())updated.remove("style");else updated["style"]=style;
            if(smartSource.isEmpty())updated.remove("smartSource");else updated["smartSource"]=smartSource;
            if(updated==item)return true;
            QJsonArray records;for(const auto &record:m_records)records.append(record.toObject()["id"].toInt()==id ? updated : record.toObject());
            if(!publish(records,m_resources,m_staged)) {dropTrimap();return false;}
            cleanFiles(m_directory,journalFiles(m_records,m_resources,m_staged));
            settleHandoffs();
            const auto at=QTime::currentTime().toString("HH:mm:ss");
            m_status=!text.isEmpty() ? tr("Text editor controls copied at %1.").arg(at)
                    :!pen.isEmpty()  ? tr("Unfinished path copied at %1.").arg(at)
                    :!crop.isEmpty() ? tr("Unfinished crop copied at %1.").arg(at)
                    :!transform.isEmpty() ? tr("Unfinished transform copied at %1.").arg(at)
                    :!polygon.isEmpty() ? tr("Unfinished selection copied at %1.").arg(at)
                    :!foreground.isEmpty() ? tr("Unfinished foreground selection copied at %1.").arg(at)
                    :!filter.isEmpty() ? tr("Open filter copied at %1.").arg(at)
                    :!style.isEmpty() ? tr("Open Layer Style dialog copied at %1.").arg(at)
                                     : tr("Recovery details updated at %1.").arg(at);
            return true;
        }
    }
    if(!source.isEmpty() && !stale) {
        QJsonArray records;for(const auto &value:m_records)if(value.toObject()["id"].toInt()!=id)records.append(value);
        if(records.size()>=256)return fail(tr("Too many documents for the recovery manifest. Earlier snapshots are still available."));
        records.append(QJsonObject{{"id",id},{"revision",revision},{"reopen",true},{"original",original},{"source",source},
            {"input",QString::fromUtf8(oma_docs_open_input(index))},{"captured",stamp()}});
        if(!publish(records,m_resources,m_staged))return false;
        cleanFiles(m_directory,journalFiles(m_records,m_resources,m_staged));
        settleHandoffs();
        m_error.clear();m_status=tr("%1 has no unsaved changes; recovery will reopen it from its file.").arg(QFileInfo(original).fileName());
        emit changed();return true;
    }
    const QStorageInfo storage(m_directory);
    if(storage.isValid() && storage.bytesAvailable()<64*1024*1024)
        {dropTrimap();return fail(tr("Recovery storage has less than 64 MB free. Earlier snapshots have been kept."));}
    QElapsedTimer elapsed;elapsed.start();
    const QString name="document-"+uuid()+".psb",path=m_directory+"/"+name;
    char error[2048]={};
    if(oma_docs_checkpoint_edits(index,path.toUtf8().constData(),error,sizeof(error)))
        {dropTrimap();return fail(tr("Could not save a recovery snapshot: %1").arg(QString::fromUtf8(error)));}
    const int current=indexOf(id);
    if(current<0 || QString::number(oma_docs_revision(current))!=revision || QString::fromUtf8(oma_docs_path(current))!=original ||
       textUi(current,controlError)!=text || !controlError.isEmpty() ||
       penUi(current,controlError)!=pen || !controlError.isEmpty() ||
       cropUi(current,controlError)!=crop || !controlError.isEmpty() ||
       transformUi(current,controlError)!=transform || !controlError.isEmpty() ||
       polygonUi(current,controlError)!=polygon || !controlError.isEmpty() ||
       foregroundUi(current,controlError)!=foreground || !controlError.isEmpty() ||
       filterUi(current,controlError)!=filter || !controlError.isEmpty() ||
       styleUi(current,controlError)!=style || !controlError.isEmpty()) {
        QFile::remove(path);dropTrimap();return fail(tr("The document changed while its recovery copy was being made. The earlier copy has been kept."));
    }
    const auto hash=digest(path,true);
    const qint64 bytes=QFileInfo(path).size();
    if(hash.isEmpty() || !syncDirectory(m_directory)) {
        QFile::remove(path);dropTrimap();return fail(tr("The recovery snapshot could not be verified. Earlier snapshots have been kept."));
    }
    QJsonArray records;qint64 total=bytes+resourceBytes(m_resources)+stagedBytes(m_staged);
    if(!foreground.isEmpty())total+=qint64(foreground["blob"].toObject()["bytes"].toDouble());
    for(const auto &value:m_records)if(value.toObject()["id"].toInt()!=id) {
        records.append(value);total+=value.toObject()["bytes"].toVariant().toLongLong();
        if(value.toObject().contains("foreground"))total+=qint64(value.toObject()["foreground"].toObject()["blob"].toObject()["bytes"].toDouble());
    }
    if(total>m_policy.maximumBytes || records.size()>=256) {
        QFile::remove(path);dropTrimap();return fail(tr("This session exceeds the recovery storage limit (%1 MB). Save your documents; earlier snapshots have been kept.").arg(m_policy.maximumBytes/(1024*1024)));
    }
    QJsonObject record{{"id",id},{"revision",revision},{"file",name},{"bytes",bytes},
        {"sha256",QString::fromLatin1(hash)},{"original",original},{"captured",stamp()}};
    if(!text.isEmpty())record["text"]=text;
    if(!pen.isEmpty())record["pen"]=pen;
    if(!crop.isEmpty())record["crop"]=crop;
    if(!transform.isEmpty())record["transform"]=transform;
    if(!polygon.isEmpty())record["polygon"]=polygon;
    if(!foreground.isEmpty())record["foreground"]=foreground;
    if(!filter.isEmpty())record["filter"]=filter;
    if(!style.isEmpty())record["style"]=style;
    if(!smartSource.isEmpty())record["smartSource"]=smartSource;
    records.append(record);
    if(!publish(records,m_resources,m_staged)) {
        bool adopted=false;for(const auto &value:m_records)if(value.toObject()["file"].toString()==name)adopted=true;
        if(!adopted) {QFile::remove(path);dropTrimap();}
        return false;
    }
    cleanFiles(m_directory,journalFiles(m_records,m_resources,m_staged));
    settleHandoffs();
    m_savedAt[id]=m_clock.elapsed();m_saveDuration[id]=elapsed.nsecsElapsed()/1e6;
    m_error.clear();m_status=tr("Recovery snapshot saved at %1 (%2 ms).").arg(QTime::currentTime().toString("HH:mm:ss")).arg(qRound(m_saveDuration[id]));
    emit changed();return true;
}
bool SessionRecovery::checkpointNow() {
    if(!m_started)return fail(tr("Recovery storage is not available."));
    if(m_busy)return false;
    const auto reason=m_ready();if(!reason.isEmpty())return fail(reason);
    QString error;const auto ui=resourceUi(error);if(!error.isEmpty())return fail(error);
    const auto staged=stagedUi(error);if(!error.isEmpty())return fail(error);
    m_busy=true;emit changed();reconcile();
    bool ok=true;
    for(int i=0;i<oma_docs_count() && ok;++i)ok=checkpoint(i);
    for(int kind=0;kind<3 && ok;++kind)ok=checkpointResource(kind,ui);
    if(ok)ok=checkpointStaged(staged);
    if(ok) {m_metadataAttemptedAt=-1;settleHandoffs();}
    m_busy=false;emit changed();return ok;
}
void SessionRecovery::reconcile() {
    if(!m_started || m_restoringDrafts)return;
    for(auto it=m_savedAt.begin();it!=m_savedAt.end();)it=indexOf(it.key())<0 ? m_savedAt.erase(it) : ++it;
    for(auto it=m_attemptedAt.begin();it!=m_attemptedAt.end();)it=indexOf(it.key())<0 ? m_attemptedAt.erase(it) : ++it;
    for(auto it=m_saveDuration.begin();it!=m_saveDuration.end();)it=indexOf(it.key())<0 ? m_saveDuration.erase(it) : ++it;
    QJsonArray remaining;
    for(const auto &value:m_records)if(indexOf(value.toObject()["id"].toInt())>=0) {
        auto record=value.toObject();const auto source=smartSourceState(indexOf(record["id"].toInt()));
        // A reference cannot carry a source binding; the next poll snapshots it.
        if(record.value("reopen").toBool() && !source.isEmpty())continue;
        if(source.isEmpty())record.remove("smartSource");else record["smartSource"]=source;
        remaining.append(currentStyleRecord(currentFilterRecord(currentForegroundRecord(currentPolygonRecord(currentTransformRecord(currentCropRecord(currentPenRecord(currentTextRecord(record)))))))));
    }
    const auto resources=currentResources(m_resources);
    const auto staged=currentStaged(m_staged);
    if((remaining!=m_records || resources!=m_resources || staged!=m_staged) && publish(remaining,resources,staged)) {
        cleanFiles(m_directory,journalFiles(m_records,m_resources,m_staged));
    }
    settleHandoffs();
    emit changed();
}
QJsonObject SessionRecovery::diagnosticState() const {
    const qint64 now=m_clock.isValid() ? m_clock.elapsed():0;
    QJsonArray documents;
    for(int i=0;i<oma_docs_count();++i) {
        const int id=oma_docs_id(i);const QString revision=QString::number(oma_docs_revision(i));
        QString savedRevision;for(const auto &record:m_records)
            if(record.toObject()["id"].toInt()==id)savedRevision=record.toObject()["revision"].toString();
        documents.append(QJsonObject{{"id",id},{"revision",revision},{"savedRevision",savedRevision},
            {"lastSaveDurationMs",m_saveDuration.value(id)},
            {"automaticIdleRequiredMs",qMin(60000.0,qMax(double(m_policy.idleMs),m_saveDuration.value(id)*20))},
            {"savedAgoMs",m_savedAt.contains(id) ? now-m_savedAt.value(id):qint64(-1)},
            {"attemptedAgoMs",m_attemptedAt.contains(id) ? now-m_attemptedAt.value(id):qint64(-1)}});
    }
    return QJsonObject{{"started",m_started},{"automatic",m_automatic},{"busy",m_busy},
        {"idleMs",m_input.isValid() ? m_input.elapsed():qint64(-1)},
        {"intervalMs",m_policy.intervalMs},{"minimumIdleMs",m_policy.idleMs},{"pollMs",m_policy.pollMs},
        {"notReadyReason",m_ready()},{"status",m_status},{"error",m_error},{"documents",documents}};
}
void SessionRecovery::poll() {
    if(!m_started || !m_automatic || m_busy || m_input.elapsed()<m_policy.idleMs || !m_ready().isEmpty())return;
    reconcile();
    // The expensive native walk is synchronous and cannot safely move to a
    // legacy worker. Do at most one changed image between event-loop turns.
    for(int i=0;i<oma_docs_count();++i) {
        const int id=oma_docs_id(i);
        QString textError;const auto text=textUi(i,textError);if(!textError.isEmpty())continue;
        const auto pen=penUi(i,textError);if(!textError.isEmpty())continue;
        const auto crop=cropUi(i,textError);if(!textError.isEmpty())continue;
        const auto transform=transformUi(i,textError);if(!textError.isEmpty())continue;
        const auto polygon=polygonUi(i,textError);if(!textError.isEmpty())continue;
        const auto foreground=foregroundUi(i,textError);if(!textError.isEmpty())continue;
        const auto filter=filterUi(i,textError);if(!textError.isEmpty())continue;
        const auto style=styleUi(i,textError);if(!textError.isEmpty())continue;
        bool needsSnapshot=true,needsControls=false;
        for(const auto &value:m_records)if(value.toObject()["id"].toInt()==id &&
           value.toObject()["revision"].toString()==QString::number(oma_docs_revision(i))) {
            needsSnapshot=false;
            needsControls=value.toObject()["text"].toObject()!=text || value.toObject()["pen"].toObject()!=pen ||
                          value.toObject()["crop"].toObject()!=crop ||
                          value.toObject()["transform"].toObject()!=transform ||
                          value.toObject()["polygon"].toObject()!=polygon ||
                          value.toObject()["foreground"].toObject()!=foreground ||
                          value.toObject()["filter"].toObject()!=filter ||
                          value.toObject()["style"].toObject()!=style ||
                          value.toObject()["smartSource"].toObject()!=smartSourceState(i);
            // A file replaced or removed under an unedited document leaves its
            // pixels only here, as does any tool state started on it.
            if(value.toObject()["reopen"].toBool() && value.toObject()["source"].toString()!=reopenSource(i,m_root,
               !text.isEmpty() || !pen.isEmpty() || !crop.isEmpty() || !transform.isEmpty() || !polygon.isEmpty() ||
               !foreground.isEmpty() || !filter.isEmpty() || !style.isEmpty()))needsSnapshot=true;
        }
        if((!needsSnapshot && !needsControls) || (needsSnapshot && m_savedAt.contains(id) && m_clock.elapsed()-m_savedAt[id]<m_policy.intervalMs))continue;
        if(m_attemptedAt.contains(id) && m_clock.elapsed()-m_attemptedAt[id]<qMax(1000,m_policy.intervalMs))continue;
        if(needsSnapshot && m_input.elapsed()<qMin(60000.0,qMax(double(m_policy.idleMs),m_saveDuration.value(id)*20)))continue;
        m_attemptedAt[id]=m_clock.elapsed();
        m_busy=true;emit changed();if(checkpoint(i))m_attemptedAt.remove(id);m_busy=false;emit changed();return;
    }
    QString error;const auto ui=resourceUi(error);if(!error.isEmpty())return;
    for(int kind=0;kind<3;++kind) {
        if(!m_resourceModels[kind] || !m_resourceModels[kind]->hasDraft())continue;
        QJsonObject saved;
        for(const auto &value:m_resources)if(value.toObject()["kind"].toInt()==kind)saved=value.toObject();
        const bool pixelsChanged=saved["revision"].toString()!=QString::number(m_resourceRevision[kind]) ||
                                 saved["tokens"].toObject()!=m_resourceTokens[kind];
        if(pixelsChanged && m_resourceSavedAt[kind]>=0 && m_clock.elapsed()-m_resourceSavedAt[kind]<m_policy.intervalMs)continue;
        if(m_resourceAttemptedAt[kind]>=0 && m_clock.elapsed()-m_resourceAttemptedAt[kind]<qMax(1000,m_policy.intervalMs))continue;
        // A name or dialog edit republishes metadata and reuses the saved resource blobs.
        if(pixelsChanged && m_input.elapsed()<qMin(60000.0,qMax(double(m_policy.idleMs),m_resourceDuration[kind]*20)))continue;
        QJsonObject dialogs;
        const auto all=ui["dialogs"].toObject();for(const auto &key:m_resourceTokens[kind].keys())dialogs[key]=all[key];
        if(!pixelsChanged && saved["ui"].toObject()["dialogs"].toObject()==dialogs)continue;
        m_resourceAttemptedAt[kind]=m_clock.elapsed();m_busy=true;emit changed();
        const bool ok=checkpointResource(kind,ui);if(ok)m_resourceAttemptedAt[kind]=-1;
        m_busy=false;emit changed();return;
    }
    const auto staged=stagedUi(error);if(!error.isEmpty())return;
    if(m_metadataAttemptedAt>=0 && m_clock.elapsed()-m_metadataAttemptedAt<qMax(1000,m_policy.intervalMs))return;
    if(hasWork() && (staged!=m_staged || m_publishedView!=viewState() || m_publishedCurrent!=oma_docs_id(oma_docs_current()))) {
        m_metadataAttemptedAt=m_clock.elapsed();
        m_busy=true;
        if(checkpointStaged(staged)) {m_metadataAttemptedAt=-1;settleHandoffs();}
        m_busy=false;emit changed();
    }
}
void SessionRecovery::rescan() {
    if(!m_started)return;
    QVariantList sessions;
    for(const auto &file:QDir(m_root).entryInfoList(QDir::Dirs|QDir::NoDotAndDotDot,QDir::Name)) {
        if(file.absoluteFilePath()==m_directory || file.isSymLink() || !sessionName.match(file.fileName()).hasMatch())continue;
        QLockFile lock(file.absoluteFilePath()+"/session.lock");lock.setStaleLockTime(0);
        if(!lock.tryLock())continue; // A live application owns this session.
        const auto manifest=readManifest(file.absoluteFilePath());
        if(manifest.isEmpty() && !QDir(file.absoluteFilePath()).entryList({QStringLiteral("document-*.xcf")},QDir::Files).isEmpty()) {
            // A pre-PSD session: unreadable, so it is never listed; remove it
            // rather than leave invisible files behind for good.
            removeSession(file.fileName());continue;
        }
        const auto records=manifest["documents"].toArray();
        const auto resources=manifest["resources"].toArray();
        const auto staged=manifest["staged"].toObject();
        if(records.isEmpty() && resources.isEmpty() && staged.isEmpty())continue;
        QStringList names;for(const auto &value:records)names<<QFileInfo(value.toObject()["original"].toString()).fileName();
        int textCount=0;for(const auto &value:records)if(value.toObject().contains("text")) {names<<tr("Unfinished text");++textCount;}
        for(const auto &value:records)if(value.toObject().contains("pen")) {names<<tr("Unfinished path");++textCount;}
        for(const auto &value:records)if(value.toObject().contains("crop")) {names<<tr("Unfinished crop");++textCount;}
        for(const auto &value:records)if(value.toObject().contains("transform")) {names<<tr("Unfinished transform");++textCount;}
        for(const auto &value:records)if(value.toObject().contains("polygon")) {names<<tr("Unfinished selection");++textCount;}
        for(const auto &value:records)if(value.toObject().contains("foreground")) {names<<tr("Unfinished foreground selection");++textCount;}
        for(const auto &value:records)if(value.toObject().contains("filter")) {names<<tr("Open filter: %1").arg(value.toObject()["filter"].toObject()["title"].toString());++textCount;}
        for(const auto &value:records)if(value.toObject().contains("style")) {names<<tr("Open Layer Style dialog");++textCount;}
        if(staged.contains("pressure"))names<<tr("Pressure curves");
        if(staged.contains("shape")) {
            const auto name=staged["shape"].toObject()["state"].toObject()["name"].toString();
            names<<(name.isEmpty() ? tr("Untitled shape draft") : name);
        }
        int resourceCount=0;
        for(const auto &value:resources) {
            const auto dialogs=value.toObject()["ui"].toObject()["dialogs"].toObject();
            for(const auto &key:dialogs.keys()) {
                if(key=="bitmap" && dialogs.contains("pipe"))continue;
                const auto name=dialogs[key].toObject()["name"].toString();
                names<<(name.isEmpty() ? tr("Untitled resource draft") : name);++resourceCount;
            }
        }
        sessions.append(QVariantMap{{"id",file.fileName()},{"updated",manifest["updated"].toString()},
            {"names",names},{"count",records.size()},{"resourceCount",resourceCount},{"stagedCount",staged.size()+textCount},{"restored",m_restored.contains(file.fileName())}});
    }
    m_sessions=sessions;emit sessionsChanged();
}
bool SessionRecovery::removeSession(const QString &id) {
    if(!sessionName.match(id).hasMatch() || m_root+"/"+id==m_directory)return false;
    const QString directory=m_root+"/"+id;
    if(!ownedDirectory(directory))return false;
    // Caller holds this session's lock. Remove the manifest first: orphaned
    // files are harmless; a manifest referring to removed files is not.
    if(QFile::exists(directory+"/session.json") && !QFile::remove(directory+"/session.json"))return false;
    cleanFiles(directory);syncDirectory(directory);return true;
}
void SessionRecovery::settleHandoffs(bool closingAll) {
    for(auto it=m_handoffs.begin();it!=m_handoffs.end();) {
        auto &handoff=*it->second;
        QJsonArray remaining;bool protectedAgain=true;
        for(const auto &value:handoff.manifest["documents"].toArray()) {
            const int oldId=value.toObject()["id"].toInt();
            int currentId=-1;
            for(auto doc=handoff.documents.cbegin();doc!=handoff.documents.cend();++doc)if(doc.value()==oldId)currentId=doc.key();
            if(closingAll || indexOf(currentId)<0)continue; // The user deliberately closed this restored tab.
            auto retained=value.toObject();
            const bool textStillOpen=handoff.textEpochs.contains(currentId) && currentId==oma_docs_id(oma_docs_current()) &&
                handoff.textEpochs.value(currentId)==textEpoch();
            if(!textStillOpen)retained.remove("text");
            const bool penStillOpen=handoff.penTokens.contains(currentId) && currentId==oma_docs_id(oma_docs_current()) &&
                handoff.penTokens.value(currentId)==penToken();
            if(!penStillOpen)retained.remove("pen");
            const bool cropStillOpen=handoff.cropTokens.contains(currentId) && currentId==oma_docs_id(oma_docs_current()) &&
                handoff.cropTokens.value(currentId)==cropToken();
            if(!cropStillOpen)retained.remove("crop");
            const bool transformStillOpen=handoff.transformTokens.contains(currentId) && currentId==oma_docs_id(oma_docs_current()) &&
                handoff.transformTokens.value(currentId)==transformToken();
            if(!transformStillOpen)retained.remove("transform");
            const bool polygonStillOpen=handoff.polygonTokens.contains(currentId) && currentId==oma_docs_id(oma_docs_current()) &&
                handoff.polygonTokens.value(currentId)==polygonToken();
            if(!polygonStillOpen)retained.remove("polygon");
            const bool foregroundStillOpen=handoff.foregroundTokens.contains(currentId) && currentId==oma_docs_id(oma_docs_current()) &&
                handoff.foregroundTokens.value(currentId)==foregroundToken();
            if(!foregroundStillOpen)retained.remove("foreground");
            const bool filterStillOpen=handoff.filterTokens.contains(currentId) && currentId==oma_docs_id(oma_docs_current()) &&
                handoff.filterTokens.value(currentId)==filterToken();
            if(!filterStillOpen)retained.remove("filter");
            const bool styleStillOpen=handoff.styleTokens.contains(currentId) && currentId==oma_docs_id(oma_docs_current()) &&
                handoff.styleTokens.value(currentId)==styleToken();
            if(!styleStillOpen)retained.remove("style");
            remaining.append(retained);
            bool copied=false;for(const auto &record:m_records)if(record.toObject()["id"].toInt()==currentId &&
                (!textStillOpen || record.toObject()["text"].toObject()["native"].toObject()["epoch"].toString()==handoff.textEpochs.value(currentId)) &&
                (!penStillOpen || QString::fromUtf8(QJsonDocument(record.toObject()["pen"].toObject()).toJson(QJsonDocument::Compact))==handoff.penTokens.value(currentId)) &&
                (!cropStillOpen || QString::fromUtf8(QJsonDocument(record.toObject()["crop"].toObject()).toJson(QJsonDocument::Compact))==handoff.cropTokens.value(currentId)) &&
                (!transformStillOpen || QString::fromUtf8(QJsonDocument(record.toObject()["transform"].toObject()).toJson(QJsonDocument::Compact))==handoff.transformTokens.value(currentId)) &&
                (!polygonStillOpen || QString::fromUtf8(QJsonDocument(record.toObject()["polygon"].toObject()).toJson(QJsonDocument::Compact))==handoff.polygonTokens.value(currentId)) &&
                (!foregroundStillOpen || foregroundCapsuleToken(record.toObject()["foreground"].toObject())==handoff.foregroundTokens.value(currentId)) &&
                (!filterStillOpen || compactToken(record.toObject()["filter"].toObject())==handoff.filterTokens.value(currentId)) &&
                (!styleStillOpen || compactToken(record.toObject()["style"].toObject())==handoff.styleTokens.value(currentId)))copied=true;
            if(!copied)protectedAgain=false;
        }
        QJsonArray resources;
        for(const auto &value:handoff.manifest["resources"].toArray()) {
            const auto item=value.toObject();const int kind=item["kind"].toInt();
            QJsonObject keepTokens;const auto oldTokens=item["tokens"].toObject();
            for(const auto &key:oldTokens.keys())if(!closingAll &&
                m_resourceTokens[kind].value(key)==handoff.resourceTokens[kind].value(key) && handoff.resourceTokens[kind].contains(key))keepTokens[key]=oldTokens[key];
            const auto retained=filteredResource(item,keepTokens);if(retained.isEmpty())continue;
            resources.append(retained);
            for(const auto &key:retained["tokens"].toObject().keys()) {
                bool copied=false;
                for(const auto &current:m_resources)if(current.toObject()["kind"].toInt()==kind &&
                    current.toObject()["tokens"].toObject()[key]==handoff.resourceTokens[kind].value(key))copied=true;
                if(!copied)protectedAgain=false;
            }
        }
        QJsonObject staged;
        const auto oldStaged=handoff.manifest["staged"].toObject();
        for(const auto &key:oldStaged.keys()) {
            if(closingAll || !handoff.stagedTokens.contains(key) || m_stagedTokens.value(key)!=handoff.stagedTokens.value(key))continue;
            staged[key]=oldStaged.value(key);
            if(m_staged.value(key).toObject()["token"]!=handoff.stagedTokens.value(key))protectedAgain=false;
        }
        const QString directory=m_root+"/"+it->first;
        if((remaining.isEmpty() && resources.isEmpty() && staged.isEmpty()) || protectedAgain) {
            if(removeSession(it->first)) {
                handoff.lock->unlock();QDir().rmdir(directory);it=m_handoffs.erase(it);continue;
            }
        } else if(remaining!=handoff.manifest["documents"].toArray() || resources!=handoff.manifest["resources"].toArray() || staged!=oldStaged) {
            auto manifest=handoff.manifest;manifest["documents"]=remaining;manifest["updated"]=stamp();
            if(manifest["version"].toInt()>=2)manifest["resources"]=resources;
            if(manifest["version"].toInt()>=3)manifest["staged"]=staged;
            const auto data=QJsonDocument(manifest).toJson(QJsonDocument::Compact);
            QSaveFile file(directory+"/session.json");
            if(!QFileInfo(file.fileName()).isSymLink() && file.open(QIODevice::WriteOnly) &&
               file.setPermissions(QFileDevice::ReadOwner|QFileDevice::WriteOwner) &&
               file.write(data)==data.size() && file.commit()) {
                handoff.manifest=manifest;
                if(syncDirectory(directory)) {
                    cleanFiles(directory,journalFiles(remaining,resources,staged));
                }
            } else fail(tr("An earlier recovery session could not be updated. Its files have been kept."));
        }
        ++it;
    }
}
bool SessionRecovery::discard(const QString &id) {
    if(!m_started || m_busy || !sessionName.match(id).hasMatch() || m_root+"/"+id==m_directory)return false;
    const QString directory=m_root+"/"+id;
    if(!ownedDirectory(directory))return false;
    QLockFile lock(directory+"/session.lock");lock.setStaleLockTime(0);
    if(!lock.tryLock())return fail(tr("That recovery session is in use by another running application."));
    if(!removeSession(id))return fail(tr("The recovery session could not be removed."));
    lock.unlock();QDir().rmdir(directory);rescan();return true;
}
bool SessionRecovery::restore(const QString &id) {
    if(!m_started || m_busy || m_restored.contains(id) || !sessionName.match(id).hasMatch() || m_root+"/"+id==m_directory)return false;
    const auto reason=m_ready();if(!reason.isEmpty())return fail(reason);
    if(oma_text_edit_hidden()>=0)return fail(tr("Finish the open text editor before restoring another session."));
    if(oma_pen_active() || oma_pen_dragging())return fail(tr("Finish or cancel the open path before restoring another session."));
    if(oma_ts_edit_pending())return fail(tr("Finish or cancel the pending canvas operation before restoring another session."));
    if(oma_filter_active() || oma_style_active())return fail(tr("Apply or cancel the open effect editor before restoring another session."));
    const QString directory=m_root+"/"+id;
    if(!ownedDirectory(directory))return fail(tr("That recovery session is no longer available."));
    auto lock=std::make_unique<QLockFile>(directory+"/session.lock");lock->setStaleLockTime(0);
    if(!lock->tryLock())return fail(tr("That recovery session is in use by another running application."));
    const auto manifest=readManifest(directory);const auto records=manifest["documents"].toArray();
    const auto resources=manifest["resources"].toArray();
    const auto staged=manifest["staged"].toObject();
    if(records.isEmpty() && resources.isEmpty() && staged.isEmpty())return fail(tr("The recovery manifest is incomplete or invalid. Its files have been kept."));
    if(!m_stagedTokens.isEmpty() || (m_window && m_window->property("stagedEditorOpen").toBool()))
        return fail(tr("Save, apply or close the open draft editor before restoring this session."));
    if(records.size()+oma_docs_count()>256)return fail(tr("Close some documents before restoring this session."));
    bool hasText=false;for(const auto &value:records)hasText=hasText || value.toObject().contains("text");
    if(!resources.isEmpty() || !staged.isEmpty() || hasText) {
        if(!m_resourceModels[0] || !m_window)return fail(tr("The draft editors are unavailable."));
        for(auto *model:m_resourceModels)if(model->hasDraft())return fail(tr("Save or cancel the open resource editor before restoring this session."));
    }
    // An unedited document reopens from its file only while that file is the
    // one it was opened from. A changed or missing file is another document,
    // not this one, so it is left for the user to open; it held no unsaved
    // work, so the rest of the session still restores. A file already open
    // here stays where it is rather than being edited twice in two tabs.
    QSet<int> reopen;QStringList notReopened;int alreadyOpen=0;
    for(const auto &value:records) {
        const auto item=value.toObject();
        if(item["reopen"].toBool()) {
            const QString original=item["original"].toString(),canonical=QFileInfo(original).canonicalFilePath();
            bool twice=false;
            for(int i=0;i<oma_docs_count() && !canonical.isEmpty();++i)twice=twice || QFileInfo(QString::fromUtf8(oma_docs_path(i))).canonicalFilePath()==canonical;
            if(sourceIdentity(original)!=item["source"].toString())notReopened<<QFileInfo(original).fileName();
            else if(twice)++alreadyOpen;
            else reopen.insert(item["id"].toInt());
            continue;
        }
        if(digest(directory+"/"+item["file"].toString())!=item["sha256"].toString().toLatin1())
            return fail(tr("A recovery snapshot is damaged. Its files have been kept; no documents were replaced."));
    }
    for(const auto &value:resources)for(const auto &blob:value.toObject()["blobs"].toArray()) {
        const auto item=blob.toObject();
        if(digest(directory+"/"+item["file"].toString())!=item["sha256"].toString().toLatin1())
            return fail(tr("A resource recovery file is damaged. Its files have been kept; no editors were replaced."));
    }
    for(const auto &value:records)if(value.toObject().contains("foreground")) {
        const auto blob=value.toObject()["foreground"].toObject()["blob"].toObject();
        if(digest(directory+"/"+blob["file"].toString())!=blob["sha256"].toString().toLatin1())
            return fail(tr("A mask recovery file is damaged. Its files have been kept; no documents were replaced."));
    }
    QJsonObject states;
    if(!stagedStates(staged,directory,states))return fail(tr("A shape recovery file is damaged. Its files have been kept; no editors were replaced."));
    if(!states.isEmpty()) {
        QVariant result;
        if(!m_window || !QMetaObject::invokeMethod(m_window,"canRestoreStagedUi",Q_RETURN_ARG(QVariant,result),Q_ARG(QVariant,states.toVariantMap())) || !result.toBool())
            return fail(tr("The staged editor controls are incomplete or invalid. The earlier session has been kept."));
    }
    const auto view=manifest["colour"].toObject(),previousView=viewState();
    auto applyView=[&](const QJsonObject &state) {
        const QString config=state["config"].toString();
        return m_colour.configure(config=="oma://colour/1" ? ColourPipeline::defaultConfigPath() : config,
            state["display"].toString(),state["view"].toString(),state["exposure"].toDouble(),false,state["input"].toString(),state["output"].toString());
    };
    // A file decodes under the input space in force when it opens, so the
    // session's own applies before any original is read again.
    // Each reopened file decodes under the input it was first decoded with
    // (recorded per document), not merely the one in force at the crash.
    m_busy=true;emit changed();
    QJsonObject appliedView=previousView;
    auto useView=[&](const QJsonObject &state) {
        if(state["config"]==appliedView["config"] && state["input"]==appliedView["input"])return true;
        appliedView=state;return applyView(state);
    };
    const int previous=oma_docs_id(oma_docs_current());QVector<int> opened;
    auto unwind=[&] {
        for(int openedId:opened)oma_docs_close(indexOf(openedId));
        if(indexOf(previous)>=0)oma_docs_select(indexOf(previous));
        useView(previousView);
    };
    int selected=-1,reopened=0;QHash<int,int> restoredIds;
    for(const auto &value:records) {
        const auto item=value.toObject();
        if(item["reopen"].toBool()) {
            // The ordinary open path: a clean document whose Save target is its
            // own file. One that no longer decodes held no unsaved work either.
            if(!reopen.contains(item["id"].toInt()))continue;
            QJsonObject decode=view;
            if(item.contains("input"))decode["input"]=item["input"];
            if(!useView(decode)) {notReopened<<QFileInfo(item["original"].toString()).fileName();continue;}
            if(oma_doc_open(item["original"].toString().toUtf8().constData())) {notReopened<<QFileInfo(item["original"].toString()).fileName();continue;}
            ++reopened;
        } else if(oma_doc_open_recovery((directory+"/"+item["file"].toString()).toUtf8().constData(),item["original"].toString().toUtf8().constData())) {
            unwind();
            m_busy=false;m_refresh();return fail(tr("A recovery document could not be opened. The session has been kept."));
        }
        opened<<oma_docs_id(oma_docs_current());
        restoredIds.insert(opened.last(),item["id"].toInt());
        if(item["id"].toInt()==manifest["current"].toInt(-1))selected=opened.last();
    }
    int orphanedSources=0;
    QHash<int,int> newIds;for(auto it=restoredIds.begin();it!=restoredIds.end();++it)newIds.insert(it.value(),it.key());
    for(const auto &value:records) {
        const auto item=value.toObject(),source=item["smartSource"].toObject();
        if(source.isEmpty())continue;
        const int sourceIndex=indexOf(newIds.value(item["id"].toInt(),-1));
        const int owner=newIds.value(source["owner"].toInt(),-1);
        if(owner<0 || oma_docs_smart_bind(sourceIndex,owner,source["key"].toString().toUtf8().constData()))++orphanedSources;
    }
    if(indexOf(selected)>=0)oma_docs_select(indexOf(selected));
    QJsonObject textState;
    for(const auto &value:records)if(value.toObject().contains("text")) {
        textState=value.toObject()["text"].toObject();auto native=textState["native"].toObject();
        native["document"]=selected;textState["native"]=native;
    }
    QJsonObject penCapsule,cropCapsule;
    for(const auto &value:records)if(value.toObject().contains("pen")) {
        penCapsule=value.toObject()["pen"].toObject();auto native=penCapsule["native"].toObject();
        native["document"]=selected;penCapsule["native"]=native;
    }
    for(const auto &value:records)if(value.toObject().contains("crop")) {
        cropCapsule=value.toObject()["crop"].toObject();auto native=cropCapsule["native"].toObject();
        native["document"]=selected;cropCapsule["native"]=native;
    }
    QJsonObject transformCapsule,polygonCapsule,foregroundCapsule,filterCapsule,styleCapsule;
    for(const auto &value:records)if(value.toObject().contains("transform")) {
        transformCapsule=value.toObject()["transform"].toObject();auto native=transformCapsule["native"].toObject();
        native["document"]=selected;transformCapsule["native"]=native;
    }
    for(const auto &value:records)if(value.toObject().contains("polygon")) {
        polygonCapsule=value.toObject()["polygon"].toObject();auto native=polygonCapsule["native"].toObject();
        native["document"]=selected;polygonCapsule["native"]=native;
    }
    for(const auto &value:records)if(value.toObject().contains("foreground")) {
        foregroundCapsule=value.toObject()["foreground"].toObject();auto native=foregroundCapsule["native"].toObject();
        native["document"]=selected;foregroundCapsule["native"]=native;
    }
    for(const auto &value:records)if(value.toObject().contains("filter")) {
        filterCapsule=value.toObject()["filter"].toObject();auto native=filterCapsule["native"].toObject();
        native["document"]=selected;filterCapsule["native"]=native;
    }
    for(const auto &value:records)if(value.toObject().contains("style")) {
        styleCapsule=value.toObject()["style"].toObject();auto native=styleCapsule["native"].toObject();
        native["document"]=selected;styleCapsule["native"]=native;
    }
    if(!textState.isEmpty()) {
        QVariant result;
        if(!m_window || !QMetaObject::invokeMethod(m_window,"canRestoreTextRecovery",Q_RETURN_ARG(QVariant,result),Q_ARG(QVariant,textState.toVariantMap())) || !result.toBool()) {
            unwind();
            m_busy=false;m_refresh();return fail(tr("The text controls do not match their document snapshot. The earlier session has been kept."));
        }
    }
    QString resourceError;m_restoringDrafts=true;
    bool stagedFocused=false;
    for(const auto &key:states.keys())stagedFocused=stagedFocused || states[key].toObject()["focused"].toBool();
    // Opening another popup can commit a resource's pending ValueField. Restore
    // the family containing the focused editor last, after other popups exist.
    const bool textFocused=textState.value("focused").toBool();
    bool restored=textFocused || restoreText(textState,resourceError);
    if(restored)restored=stagedFocused
        ? restoreResources(resources,directory,resourceError) && restoreStaged(states,resourceError)
        : restoreStaged(states,resourceError) && restoreResources(resources,directory,resourceError);
    if(restored && textFocused)restored=restoreText(textState,resourceError);
    // Last: raising the pen ends any open text edit, and a text capsule and a
    // pen capsule can never both be present (switching tools ends the pen).
    if(restored)restored=restorePen(penCapsule,resourceError);
    // A pending crop and a pending path both need their own tool raised, so
    // only one of them can be restored; capture never produces both.
    if(restored)restored=restoreCrop(cropCapsule,resourceError);
    if(restored)restored=restoreTransform(transformCapsule,resourceError);
    if(restored)restored=restorePolygon(polygonCapsule,resourceError);
    if(restored)restored=restoreForeground(foregroundCapsule,directory,resourceError);
    // Effect dialogs last: they sit on top of whatever the canvas holds.
    if(restored)restored=restoreStyle(styleCapsule,resourceError);
    if(restored)restored=restoreFilter(filterCapsule,resourceError);
    if(!restored) {
        rollbackFilter();
        rollbackStyle();
        rollbackForeground();
        rollbackPolygon();
        rollbackTransform();
        rollbackCrop();
        rollbackPen();
        if(oma_text_edit_hidden()>=0)rollbackText();
        rollbackStaged();
        rollbackResources(resources);
        unwind();
        m_restoringDrafts=false;m_busy=false;m_refresh();return fail(resourceError);
    }
    m_restoringDrafts=false;
    const bool viewOk=applyView(view);
    m_restored.insert(id);m_busy=false;m_refresh();
    // Only retire the old files after every restored document and editor has a durable
    // snapshot in this running session. Failure leaves the old session intact.
    const bool protectedAgain=checkpointNow();
    if(protectedAgain && removeSession(id)) {lock->unlock();QDir().rmdir(directory);}
    else {
        auto handoff=std::make_unique<Handoff>();handoff->lock=std::move(lock);
        handoff->manifest=manifest;handoff->documents=restoredIds;
        handoff->resourceTokens=m_resourceTokens;
        handoff->stagedTokens=m_stagedTokens;
        if(!textState.isEmpty() && !textEpoch().isEmpty())handoff->textEpochs.insert(selected,textEpoch());
        if(!penCapsule.isEmpty() && !penToken().isEmpty())handoff->penTokens.insert(selected,penToken());
        if(!cropCapsule.isEmpty() && !cropToken().isEmpty())handoff->cropTokens.insert(selected,cropToken());
        if(!transformCapsule.isEmpty() && !transformToken().isEmpty())handoff->transformTokens.insert(selected,transformToken());
        if(!polygonCapsule.isEmpty() && !polygonToken().isEmpty())handoff->polygonTokens.insert(selected,polygonToken());
        if(!foregroundCapsule.isEmpty() && !foregroundToken().isEmpty())handoff->foregroundTokens.insert(selected,foregroundToken());
        if(!filterCapsule.isEmpty() && !filterToken().isEmpty())handoff->filterTokens.insert(selected,filterToken());
        if(!styleCapsule.isEmpty() && !styleToken().isEmpty())handoff->styleTokens.insert(selected,styleToken());
        m_handoffs.emplace(id,std::move(handoff));
    }
    if(protectedAgain)m_status=resources.isEmpty() && staged.isEmpty() && textState.isEmpty() && penCapsule.isEmpty() && cropCapsule.isEmpty() && transformCapsule.isEmpty() && polygonCapsule.isEmpty() && foregroundCapsule.isEmpty() && filterCapsule.isEmpty() && styleCapsule.isEmpty() ? tr("Recovered %1 documents. Use Save As to keep permanent copies.").arg(opened.size())
        : tr("Recovered %1 documents and %2 editor drafts. Save or apply them to keep your work.").arg(opened.size()).arg(resources.size()+staged.size()+(textState.isEmpty() ? 0 : 1)+(penCapsule.isEmpty() ? 0 : 1)+(cropCapsule.isEmpty() ? 0 : 1)+(transformCapsule.isEmpty() ? 0 : 1)+(polygonCapsule.isEmpty() ? 0 : 1)+(foregroundCapsule.isEmpty() ? 0 : 1)+(filterCapsule.isEmpty() ? 0 : 1)+(styleCapsule.isEmpty() ? 0 : 1));
    if(orphanedSources>0)m_status+=tr(" %1 contents documents are independent because their parent source was unavailable. Use Save As to keep them.").arg(orphanedSources);
    if(protectedAgain && reopened>0)m_status+=tr(" %1 unedited documents were reopened from their own files.").arg(reopened);
    if(alreadyOpen>0)m_status+=tr(" %1 unedited documents were already open and were left as they are.").arg(alreadyOpen);
    if(!viewOk)fail(tr("Documents were recovered, but their display configuration is unavailable. The current colour view has been kept."));
    if(!notReopened.isEmpty())fail(tr("Not reopened: %1. These documents had no unsaved changes, but their files have changed, moved or could not be read since the session ended, so they were not opened in their place. Open them again from their folders.").arg(notReopened.join(", ")));
    rescan();emit changed();return true;
}
void SessionRecovery::finishCleanly() {
    if(!m_started)return;
    m_timer.stop();
    settleHandoffs(true);
    if(QFile::exists(m_directory+"/session.json") && !QFile::remove(m_directory+"/session.json"))return;
    cleanFiles(m_directory);syncDirectory(m_directory);m_lock->unlock();QDir().rmdir(m_directory);
    m_started=false;m_records={};m_resources={};m_staged={};
}

QString SessionRecovery::prepareRestart() {
    if(!m_started)return {};
    m_timer.stop();
    // Best effort: a refusal (a drag still held, a Fade) keeps the earlier
    // snapshots, which is still a session worth handing over.
    checkpointNow();
    m_lock->unlock();
    m_started=false;
    return QFileInfo(m_directory).fileName();
}

#include "recoveryresources.inc"

#include "recoverytext.inc"

#include "recoverypen.inc"

#include "recoverycrop.inc"
#include "recoveryforeground.inc"
#include "recoveryeffects.inc"
