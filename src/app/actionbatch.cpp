#include "actionbatch.h"
#include "actions.h"
#include "../core/api/bridge.h"
#include <QCoreApplication>
#include <QTimer>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include "../port/winshim.h"
#include <stdio.h>

namespace {
const QStringList formats{"png","jpg","tif","webp","psd","psb","exr"};
bool validAffix(const QString &s) {
    return s.size()<=64 && !s.contains(QRegularExpression("[/\\\\\\x00-\\x1f\\x7f]"));
}
}

ActionBatch::ActionBatch(Actions &actions, Guard guard) : m_actions(actions), m_guard(std::move(guard)) {
    connect(&m_process,&QProcess::errorOccurred,this,[this](QProcess::ProcessError e) {
        if(e==QProcess::FailedToStart)finish(tr("Could not start the batch worker."));
    });
    connect(&m_process,&QProcess::finished,this,[this](int code,QProcess::ExitStatus status) {
        if(status!=QProcess::NormalExit)finish(tr("Worker interrupted."));
        else if(code==2)finish(tr("Could not open this input."));
        else if(code==3)finish(tr("The action is incompatible with this document or layer."));
        else if(code)finish(tr("Could not write the requested format."));
        else finish({});
    });
}

ActionBatch::~ActionBatch() {
    m_process.disconnect(this);
    if(m_process.state()!=QProcess::NotRunning) {m_process.kill();m_process.waitForFinished();}
}

// No QML window, user settings, recovery session or open editor documents in
// this process. All exports go to the same fixed name in a fresh private cwd.
int ActionBatch::processFile(Actions &actions,const QString &input,const QString &format,const QString &destination) {
    if(!formats.contains(format) || !QFileInfo(input).isAbsolute())return 1;
    QFile preset("action.json");
    if(!preset.open(QIODevice::ReadOnly) || preset.size()>4*1024*1024)return 1;
    const auto action=QJsonDocument::fromJson(preset.readAll()).object().toVariantMap();
    if(!Actions::validPreset(action))return 3;
    if(oma_doc_open(qPrintable(input)))return 2;
    if(!actions.playPreset(action))return 3;
    const auto dest=QFile::encodeName(QDir::current().filePath("result."+format));
    if(QFileInfo::exists(dest) || QFileInfo(dest).isSymLink())return 1;
    if(format!="psd" && format!="psb")return oma_doc_export(dest.constData());
    // The parent publishes the staged file one directory higher. Resolve
    // linked artwork relative to the final file, even during encoding.
    if(!QFileInfo(destination).isAbsolute())return 1;
    auto *context=oma_doc_export_destination_begin(qPrintable(destination));
    const int result=oma_doc_save_copy(dest.constData());
    oma_doc_export_destination_end(context);
    return result;
}

bool ActionBatch::start(int index,const QUrl &input,const QUrl &output,
                        const QString &prefix,const QString &suffix,const QString &format) {
    if(m_running)return false;
    m_files.clear();m_errors.clear();m_done=m_written=0;
    auto fail=[this](const QString &message) {m_status=message;emit changed();return false;};
    if(m_actions.recording() || m_actions.running() || index<0 || index>=m_actions.presets().size())
        return fail(tr("Choose a saved action and finish recording first."));
    if(!formats.contains(format) || !validAffix(prefix) || !validAffix(suffix))
        return fail(tr("Choose an output format and use simple names without path separators."));
    const QFileInfo from(input.toLocalFile()),to(output.toLocalFile());
    if(!input.isLocalFile() || !from.isDir() || !from.isReadable() || !output.isLocalFile() || !to.isDir() || !to.isWritable())
        return fail(tr("Choose a readable input folder and a writable destination."));
    m_output=to.canonicalFilePath();
    if(m_output.isEmpty() || from.canonicalFilePath()==m_output)
        return fail(tr("Use a separate output folder to protect the originals."));
    const auto blocked=m_guard(QUrl::fromLocalFile(QDir(m_output).filePath("result."+format)));
    if(!blocked.isEmpty())return fail(blocked);
    const auto entries=QDir(from.absoluteFilePath()).entryInfoList(QDir::Files|QDir::NoSymLinks,QDir::Name);
    for(const auto &file:entries) {
        const auto ext=file.suffix().toLower();
        if(formats.contains(ext) || ext=="jpeg" || ext=="tiff" || ext=="bmp")m_files<<file.absoluteFilePath();
    }
    if(m_files.isEmpty())return fail(tr("No supported images in this folder."));
    m_prefix=prefix;m_suffix=suffix;m_format=format;
    m_preset=QJsonDocument::fromVariant(m_actions.presets().at(index)).toJson(QJsonDocument::Compact);
    m_running=true;m_cancel=false;
    next();
    return true;
}

void ActionBatch::next() {
    if(m_cancel || done()==total()) {
        m_running=false;
        m_status=(m_cancel ? tr("Cancelled. %1 of %2 files saved.") : tr("%1 of %2 files saved.")).arg(m_written).arg(total());
        emit changed();return;
    }
    const QFileInfo file(m_files[m_done]);
    m_destination=QDir(m_output).filePath(m_prefix+file.completeBaseName()+m_suffix+"."+m_format);
    m_status=tr("%1 of %2 · %3").arg(m_done+1).arg(total()).arg(file.fileName());
    if(QFileInfo::exists(m_destination) || QFileInfo(m_destination).isSymLink())
        return finish(tr("Output already exists."));
    if(!file.isFile() || file.isSymLink())return finish(tr("The input file changed or is missing."));
    const auto blocked=m_guard(QUrl::fromLocalFile(m_destination));
    if(!blocked.isEmpty())return finish(blocked);
    m_scratch=std::make_unique<QTemporaryDir>(QDir(m_output).filePath(".omaimage-batch-XXXXXX"));
    if(!m_scratch->isValid())return finish(tr("Cannot create a temporary folder here."));
    QFile action(m_scratch->filePath("action.json"));
    if(!action.open(QIODevice::NewOnly|QIODevice::WriteOnly) || action.write(m_preset)!=m_preset.size() || !action.flush())
        return finish(tr("Cannot stage the action."));
    action.close();
    auto env=QProcessEnvironment::systemEnvironment();
    env.insert("QT_QPA_PLATFORM","offscreen");env.insert("QT_QPA_PLATFORMTHEME","generic");
    env.insert("OMA_GPU_BACKEND","cpu");
    for(const char *key:{"GIMP3_DIRECTORY","OMAIMAGE_GIMP_DIR","GIMP3_CACHEDIR","OMAIMAGE_CACHE_DIR","XDG_CACHE_HOME","XDG_CONFIG_HOME"})
        env.insert(key,m_scratch->filePath("profile"));
    m_process.setProcessEnvironment(env);
    m_process.setWorkingDirectory(m_scratch->path());
    m_process.start(QCoreApplication::applicationFilePath(),{"--action-worker",file.absoluteFilePath(),m_format,m_destination});
    emit changed();
}

void ActionBatch::finish(const QString &error) {
    QString reason=error;
    if(!m_cancel) {
        if(reason.isEmpty()) {
            // Commit in one operation. A file created while the worker ran
            // wins the race, even if it is a dangling symlink.
            const auto temp=QFile::encodeName(m_scratch->filePath("result."+m_format));
#if defined(Q_OS_UNIX)
            if(::renameat2(AT_FDCWD,temp.constData(),AT_FDCWD,QFile::encodeName(m_destination).constData(),RENAME_NOREPLACE))
#else
            if(oma_renameat2(0,temp.constData(),0,QFile::encodeName(m_destination).constData(),RENAME_NOREPLACE))
#endif
                reason=QString::fromLocal8Bit(std::strerror(errno));
            else ++m_written;
        }
        if(!reason.isEmpty())m_errors<<QFileInfo(m_files[m_done]).fileName()+" — "+reason;
        ++m_done;
    }
    m_scratch.reset();
    QTimer::singleShot(0,this,&ActionBatch::next);
}
void ActionBatch::cancel() {
    if(!m_running)return;
    m_cancel=true;
    if(m_process.state()!=QProcess::NotRunning)m_process.kill();
}
