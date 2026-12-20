#include <QDebug>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <fcntl.h>
#include <cstdio>
#include <cerrno>

/* Synchronous engine codecs run behind the same document-operation guard as
 * saves. Temporary full exports provide truthful codec previews and sizes. */
QVariantMap DocumentActions::exportInfo() const {
    const QFileInfo source(QString::fromUtf8(oma_doc_path()));
    const QString folder=oma_docs_is_untitled(oma_docs_current()) ? QStandardPaths::writableLocation(QStandardPaths::DocumentsLocation) : source.absolutePath();
    QVariantList boards;
    std::function<void(int)> collect=[&](int id) {
        OmaArtboardInfo info{};
        if(!oma_artboard_get(id,&info))boards.append(QVariantMap{{"id",id},{"name",QString::fromUtf8(oma_layer_name(id))},
            {"width",info.width},{"height",info.height}});
        for(int i=0;i<oma_layer_child_count(id);++i)collect(oma_layer_child_at(id,i));
    };
    for(int i=0;i<oma_layer_top_count();++i)collect(oma_layer_top_at(i));
    std::unique_ptr<char,decltype(&std::free)> json(oma_layer_comps_json(),&std::free);
    const auto comps=QJsonDocument::fromJson(json ? json.get() : "{}").object().value("comps").toVariant().toList();
    return {{"id",oma_docs_id(oma_docs_current())},{"width",oma_doc_width()},{"height",oma_doc_height()},
        {"boards",boards},{"comps",comps},{"psdDepth",oma_doc_psd_depth()},
        {"revision",QString::number(oma_docs_revision(oma_docs_current()))},
        {"suggested",QUrl::fromLocalFile(QDir(folder).filePath(source.completeBaseName()+" export.png"))}};
}
bool DocumentActions::beginExport(int documentId,const QString &path,const QVariantMap &options) {
    if(active())return false;
    m_error=ColourPipeline::instance()->exportOptionsError(path,options);
    if(m_error.isEmpty() && (documentId<0 || documentId!=oma_docs_id(oma_docs_current())))
        m_error=tr("This document is no longer active. Reopen Export for the image you want to export.");
    if(m_error.isEmpty())m_error=m_prepare(false);
    if(!m_error.isEmpty()) {emit changed();emit blocked(m_error);return false;}
    m_operation=Export;emit changed();return true;
}
void DocumentActions::finishExport() {
    m_operation=None;emit changed();if(!m_error.isEmpty())emit blocked(m_error);
}
QVariantMap DocumentActions::previewExport(int documentId,const QString &format,const QVariantMap &options) {
    if(!QStringList{"png","jpg","webp","tif","exr","psd"}.contains(format))return {};
    if(!beginExport(documentId,"preview."+format,options))return {};
    QVariantMap result;
    QTemporaryDir temporary(QDir::tempPath()+"/omaimage-export-XXXXXX");
    const QString path=temporary.filePath("preview."+format);
    auto *colour=ColourPipeline::instance();
    if(!temporary.isValid())m_error=tr("Could not create a private export preview folder.");
    else if(colour->exportFile(path,options))m_error=colour->error();
    else {
        const QImage preview=colour->exportPreviewFile(path);
        QByteArray png;QBuffer buffer(&png);buffer.open(QIODevice::WriteOnly);
        if(preview.isNull() || !preview.save(&buffer,"PNG"))m_error=tr("The exported file could not be displayed as a preview.");
        else {
            const int board=options.value("boardId").toInt();
            OmaArtboardInfo info{};
            if(board)oma_artboard_get(board,&info);
            result={{"image",QStringLiteral("data:image/png;base64,")+QString::fromLatin1(png.toBase64())},
                {"bytes",QFileInfo(path).size()},{"width",board ? info.width : oma_doc_width()},
                {"height",board ? info.height : oma_doc_height()},
                {"id",documentId},{"revision",QString::number(oma_docs_revision(oma_docs_current()))}};
        }
    }
    finishExport();return result;
}
bool DocumentActions::exportImage(int documentId,const QUrl &target,const QVariantMap &options) {
    if(active())return false;
    m_error.clear();
    QUrl url=target;
    // A sequence writes one design at a time. The directory comes from a
    // folder picker. Build the basename here, never from an untrusted URL.
    const bool sequence=options.contains("sequenceNumber");
    std::unique_ptr<QTemporaryDir> privateOutput;
    if(sequence) {
        const int number=options.value("sequenceNumber").toInt();
        const int board=options.value("boardId").toInt();
        const uint comp=options.value("compId").toUInt();
        const QStringList extensions{"png","jpg","webp","tif","exr"};
        const auto suffix=extensions.value(options.value("format",-1).toInt());
        const auto folder=QFileInfo(target.toLocalFile());
        if(!target.isLocalFile() || !folder.isDir() || !folder.isWritable() || folder.canonicalFilePath().isEmpty())
            m_error=tr("Choose a writable export folder.");
        else if(number<1 || (!board && !comp) || suffix.isEmpty())
            m_error=tr("Choose a design and a flat image format.");
        else if(documentId!=oma_docs_id(oma_docs_current()) ||
                options.value("sequenceRevision").toString()!=QString::number(oma_docs_revision(oma_docs_current())))
            m_error=tr("The document changed. Reopen Export As to start again.");
        if(!m_error.isEmpty()) {emit changed();return false;}
        QStringList labels;
        const auto info=exportInfo();
        for(const auto &v:info["boards"].toList())if(v.toMap()["id"].toInt()==board)labels<<v.toMap()["name"].toString();
        for(const auto &v:info["comps"].toList())if(v.toMap()["id"].toUInt()==comp)labels<<v.toMap()["name"].toString();
        QString title=labels.join(" - ").simplified();
        title.replace(QRegularExpression(QStringLiteral(R"([^\p{L}\p{N}._ -])")),"_");
        const auto codepoints=title.toUcs4();
        title=QString::fromUcs4(codepoints.constData(),std::min<qsizetype>(54,codepoints.size()));
        const QString file=QStringLiteral("%1 - %2.%3").arg(number,3,10,QChar('0')).arg(title,suffix);
        url=QUrl::fromLocalFile(QDir(folder.canonicalFilePath()).filePath(file));
    }
    if(!url.isLocalFile())m_error=tr("Choose a local export destination.");
    if(m_error.isEmpty())m_error=destinationError(url);
    const QFileInfo destination(url.toLocalFile());
    if(sequence && (destination.exists() || destination.isSymLink()))
        m_error=tr("Already exists — %1").arg(destination.fileName());
    if(!m_error.isEmpty()) {emit changed();emit blocked(m_error);return false;}
    if(sequence) {
        privateOutput=std::make_unique<QTemporaryDir>(destination.absolutePath()+"/.omaimage-export-XXXXXX");
        if(!privateOutput->isValid()) {m_error=tr("Could not stage this design in the export folder.");emit changed();return false;}
    }
    if(!beginExport(documentId,destination.filePath(),options))return false;
    const uint64_t revision=oma_docs_revision(oma_docs_current());
    QTemporaryDir temporary(QDir::tempPath()+"/omaimage-export-XXXXXX");
    const QString path=temporary.filePath("output."+destination.suffix());
    if(!temporary.isValid())m_error=tr("Could not create a private export folder.");
    else {
        const QByteArray finalPath=destination.absoluteFilePath().toUtf8();
        struct DestinationScope {
            void *context;
            ~DestinationScope() {oma_doc_export_destination_end(context);}
        } context{oma_doc_export_destination_begin(finalPath.constData())};
        const int failed=ColourPipeline::instance()->exportFile(path,options);
        if(failed)m_error=ColourPipeline::instance()->error();
    }
    if(m_error.isEmpty()) {
        QFile encoded(path);QSaveFile output(sequence ? privateOutput->filePath("encoded") : destination.filePath());
        output.setDirectWriteFallback(false);
        if(!encoded.open(QIODevice::ReadOnly) || !output.open(QIODevice::WriteOnly))m_error=tr("Could not open the export destination. The existing file has been kept.");
        else {
            const QByteArray finalPath=destination.absoluteFilePath().toUtf8();
            struct PublicationScope {
                void *context;
                ~PublicationScope() {oma_doc_export_publish_end(context);}
            } progress{oma_doc_export_publish_begin(finalPath.constData())};
            const qint64 total=encoded.size();
            qint64 copied=0;
            const auto step=[&]() {
                if(total<=0)m_error=tr("Could not read the encoded export. The existing file has been kept.");
                else if(!progress.context)m_error=tr("Another operation interrupted the export. The existing file has been kept.");
                else if(!oma_doc_export_publish_step(progress.context,uint64_t(copied),uint64_t(total)))
                    m_error=tr("Export cancelled. The existing file has been kept.");
                else if(documentId!=oma_docs_id(oma_docs_current()) || revision!=oma_docs_revision(oma_docs_current()))
                    m_error=tr("The document changed during export. The existing file has been kept.");
                return m_error.isEmpty();
            };
            while(step() && copied<total) {
                const QByteArray chunk=encoded.read(std::min<qint64>(1024*1024,total-copied));
                if(chunk.isEmpty() || output.write(chunk)!=chunk.size())m_error=tr("Could not finish writing the export. The existing file has been kept.");
                else copied+=chunk.size();
                if(!m_error.isEmpty())break;
            }
            // The last guarded step observes Escape/Cancel before the atomic
            // commit. No event dispatch occurs inside the synchronous commit.
            bool committed=false;
            if(m_error.isEmpty()) {
                SaveTraceScope trace("public.atomic-commit",uint64_t(total));
                committed=output.commit();
                if(!committed)m_error=tr("Could not finish the export. The existing file has been kept.");
#if defined(Q_OS_UNIX)
                else if(sequence && ::renameat2(AT_FDCWD,QFile::encodeName(output.fileName()).constData(),
                                                AT_FDCWD,QFile::encodeName(destination.absoluteFilePath()).constData(),
                                                RENAME_NOREPLACE)) {
#else
                else if(sequence && oma_renameat2(0,QFile::encodeName(output.fileName()).constData(),
                                                0,QFile::encodeName(destination.absoluteFilePath()).constData(),
                                                RENAME_NOREPLACE)) {
#endif
                    committed=false;
                    m_error=errno==EEXIST ? tr("Already exists — %1").arg(destination.fileName())
                                          : tr("Could not publish %1. No existing file was replaced.").arg(destination.fileName());
                }
            }
            if(committed) {
                // Late cancellation cannot undo a published destination. Keep
                // the existing input/timer shield through staging cleanup.
                oma_doc_export_publish_committed(progress.context);
                const uint64_t cleanupTrace=oma_save_trace_begin("public.temp-cleanup",uint64_t(total));
                encoded.close();
                temporary.setAutoRemove(false);
                const bool removed=temporary.remove();
                oma_save_trace_end(cleanupTrace,removed ? 1:0);
                if(!removed)qWarning("Export was published, but private staging cleanup failed.");
                oma_doc_export_publish_committed(progress.context);
            } else if(!m_error.isEmpty())output.cancelWriting();
        }
    }
    finishExport();return m_error.isEmpty();
}
