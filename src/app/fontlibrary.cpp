#include "pythonpath.h"
#include "fontlibrary.h"
#include "appresources.h"
#include "../core/api/bridge.h"
#include <QSettings>
#include <QJsonDocument>
#include <QJsonObject>
#include <QFileInfo>
#include <QDir>
#include <QMap>
#include <QRegularExpression>
#include <QTimer>
#include <algorithm>
#include <fontconfig/fontconfig.h>

static QVariantMap groups() { return QSettings().value("fonts/collections").toMap(); }
static QString str(const char *s) { return QString::fromUtf8(s?s:""); }
FontLibrary::FontLibrary(QObject *parent):QObject(parent) {
    QSettings settings;
    m_specimen=settings.value("fonts/specimen",tr("The quick brown fox jumps over the lazy dog.\nABCDEFGHIJKLMNOPQRSTUVWXYZ\nabcdefghijklmnopqrstuvwxyz 0123456789")).toString();
    m_size=qBound(8,settings.value("fonts/specimenSize",36).toInt(),144);
    connect(&m_process,&QProcess::finished,this,&FontLibrary::finished);
    connect(&m_process,&QProcess::errorOccurred,this,[this](QProcess::ProcessError error) {
        if(error==QProcess::FailedToStart)fail(tr("The font helper could not start. Check that Python 3 is installed."));
    });
}
QString FontLibrary::libraryRoot() const {
    return QDir::homePath()+"/.local/share/fonts";
}
QStringList FontLibrary::collections() const { return groups().keys(); }
bool FontLibrary::fail(const QString &text) {m_status=text;emit changed();return false;}
void FontLibrary::setSpecimen(const QString &text) {
    m_specimen=text.left(4000);QSettings().setValue("fonts/specimen",m_specimen);++m_revision;emit changed();
}
void FontLibrary::setSpecimenSize(int size) {
    m_size=qBound(8,size,144);QSettings().setValue("fonts/specimenSize",m_size);++m_revision;emit changed();
}
// A multi-file open can activate several documents before the event loop runs.
// Offer repair when each tab first comes forward, keyed by ID across reordering.
int FontLibrary::missingPrompt() const {
    const int id=oma_docs_id(oma_docs_current());
    return m_pendingFonts.contains(id) ? id : -1;
}
void FontLibrary::offerMissing() {
    if(m_missing.isEmpty())return;
    m_pendingFonts.insert(oma_docs_id(oma_docs_current()));
    emit changed();
}
void FontLibrary::dismissMissing(int document) {
    if(m_pendingFonts.remove(document))emit changed();
}
void FontLibrary::prepareReplacement() {
    // Browsing for a substitute only needs the installed catalogue. Do not
    // start file operations or preselect a face from an earlier document.
    m_status.clear();
    m_selected.clear();
    rebuild();
}
QVariantMap FontLibrary::suggestedReplacement(const QString &required) const {
    if(required.isEmpty())return {};
    const auto name=required.toUtf8();
    QString family=str(oma_font_lookup_field(name.constData(),2));
    QString style=str(oma_font_lookup_field(name.constData(),3));
    if(family.isEmpty())family=required;
    // PSD often supplies only a PostScript name, e.g. Family-BoldItalic.
    // Pass it as data, never as a Fontconfig expression from the document.
    if(style.isEmpty()) {
        static const QRegularExpression suffix(
            QStringLiteral("[- ](Regular|Roman|Medium|Light|Bold|SemiBold|Black|Italic|Oblique|BoldItalic|BoldOblique)(?:MT)?$"),
            QRegularExpression::CaseInsensitiveOption);
        const auto match=suffix.match(family);
        if(match.hasMatch()){style=match.captured(1);family.truncate(match.capturedStart());}
        if(family.endsWith("PSMT"))family.chop(4);
        else if(family.endsWith("MT"))family.chop(2);
    }
    FcPattern *pattern=FcPatternCreate();
    if(!pattern)return {};
    FcPatternAddString(pattern,FC_FAMILY,reinterpret_cast<const FcChar8*>(family.toUtf8().constData()));
    FcPatternAddBool(pattern,FC_SCALABLE,FcTrue);
    int weight=FC_WEIGHT_REGULAR;
    if(style.contains("SemiBold",Qt::CaseInsensitive))weight=FC_WEIGHT_SEMIBOLD;
    else if(style.contains("Bold",Qt::CaseInsensitive))weight=FC_WEIGHT_BOLD;
    else if(style.contains("Black",Qt::CaseInsensitive))weight=FC_WEIGHT_BLACK;
    else if(style.contains("Medium",Qt::CaseInsensitive))weight=FC_WEIGHT_MEDIUM;
    else if(style.contains("Light",Qt::CaseInsensitive))weight=FC_WEIGHT_LIGHT;
    FcPatternAddInteger(pattern,FC_WEIGHT,weight);
    if(style.contains("Italic",Qt::CaseInsensitive))FcPatternAddInteger(pattern,FC_SLANT,FC_SLANT_ITALIC);
    else if(style.contains("Oblique",Qt::CaseInsensitive))FcPatternAddInteger(pattern,FC_SLANT,FC_SLANT_OBLIQUE);
    FcConfigSubstitute(nullptr,pattern,FcMatchPattern);
    FcDefaultSubstitute(pattern);
    FcResult result;
    FcPattern *match=FcFontMatch(nullptr,pattern,&result);
    FcPatternDestroy(pattern);
    if(!match)return {};
    FcChar8 *file=nullptr;
    int index=0;
    FcPatternGetInteger(match,FC_INDEX,0,&index);
    const QString path=FcPatternGetString(match,FC_FILE,0,&file)==FcResultMatch
        ? str(reinterpret_cast<const char*>(file)) : QString();
    FcPatternDestroy(match);
    // Offer a concrete, installed face from the editor's own catalogue. This
    // also distinguishes different faces sharing the same font collection.
    if(path.isEmpty() || !QFileInfo(path).isFile())return {};
    for(const auto &row:m_families)for(const auto &entry:row.toMap().value("faces").toList()) {
        const auto face=entry.toMap();
        if(face.value("path")!=path || face.value("index").toInt()!=index || face.value("source")=="Disabled")continue;
        const auto listed=face.value("name").toString();
        if(str(oma_font_lookup_field(qPrintable(listed),1))!=listed)return face;
    }
    return {};
}
void FontLibrary::open() {
    if(m_staged.isEmpty())m_status.clear();
    rebuild();updateUsage();
    if(!busy())request({{"action","list"}});
}
bool FontLibrary::refresh() {
    if(busy())return fail(tr("Wait for the font operation to finish."));
    if(m_guard){const auto error=m_guard();if(!error.isEmpty())return fail(error);}
    if(oma_fonts_refresh())return fail(tr("Finish or cancel the current text or canvas edit before refreshing fonts."));
    rebuild();updateUsage();emit refreshed();
    m_status=tr("System and user fonts refreshed.");
    return request({{"action","list"}});
}
void FontLibrary::rebuild() {
    QMap<QString,QVariantList> map;
    const QStringList fav=QSettings().value("fonts/favourites").toStringList();
    for(int i=0,n=oma_text_font_count();i<n;i++) {
        const QString name=str(oma_text_font_name_at(i)),path=str(oma_text_font_field_at(i,2));
        QString family=str(oma_text_font_field_at(i,0));if(family.isEmpty())family=name;
        const QString source=path.startsWith(libraryRoot()+"/")?"User":"System";
        QVariantMap face{{"family",family},{"name",name},{"style",str(oma_text_font_field_at(i,1))},
            {"path",path},{"index",oma_text_font_face_at(i)},{"source",source},{"fullname",str(oma_text_font_field_at(i,3))}};
        map[family].append(face);
    }
    for(const auto &v:m_disabled) {
        const auto item=v.toMap();
        for(const auto &f:item.value("faces").toList()) {
            auto face=f.toMap();face["path"]=item["path"];face["source"]="Disabled";face["token"]=item["token"];
            face["name"]=face["fullname"];map[face["family"].toString()].append(face);
        }
    }
    m_families.clear();
    for(auto i=map.begin();i!=map.end();++i) {
        auto faces=i.value();
        std::stable_sort(faces.begin(),faces.end(),[](const QVariant&a,const QVariant&b){return a.toMap().value("style").toString().localeAwareCompare(b.toMap().value("style").toString())<0;});
        bool favourite=fav.contains(i.key());QStringList sources;
        for(const auto &f:faces) {auto face=f.toMap();favourite|=fav.contains(face["name"].toString());if(!sources.contains(face["source"].toString()))sources<<face["source"].toString();}
        m_families.append(QVariantMap{{"family",i.key()},{"faces",faces},{"favourite",favourite},{"sources",sources}});
    }
    if(!m_selected.isEmpty() && m_selected.value("source")!="Preview") {
        const auto old=m_selected;m_selected.clear();
        for(const auto &v:m_families)for(const auto &f:v.toMap().value("faces").toList()) {
            const auto face=f.toMap();
            if(face["path"]!=old["path"] || face["index"]!=old["index"])continue;
            // A generic alias such as Serif can use the very same file and
            // face as the chosen family. Keep the exact choice across refresh.
            if(face["name"]==old["name"] || (m_selected.isEmpty() && !old["path"].toString().isEmpty()
                && face["family"]==old["family"] && face["style"]==old["style"]))m_selected=face;
        }
    }
    ++m_revision;emit changed();
}
void FontLibrary::select(const QVariantMap &face) { if(busy())return;m_selected=face;++m_revision;emit changed(); }
bool FontLibrary::request(const QVariantMap &request,bool mutation) {
    if(busy())return fail(tr("Wait for the font operation to finish."));
    if(mutation) {
        if(m_guard){const auto error=m_guard();if(!error.isEmpty())return fail(error);}
        if(!oma_fonts_can_refresh())return fail(tr("Finish or cancel the current text or canvas edit before changing font files."));
    }
    m_action=request.value("action").toString();
    const QString helper=omaResourcePath("fonts/fontfiles.py",QFileInfo(QString::fromUtf8(__FILE__)).absolutePath()+"/../fonts/fontfiles.py");
    m_process.setProgram(pythonInterpreter());m_process.setArguments({helper});
    m_process.start();m_process.write(QJsonDocument(QJsonObject::fromVariantMap(request)).toJson(QJsonDocument::Compact));m_process.closeWriteChannel();
    emit changed();return true;
}
bool FontLibrary::stage(const QList<QUrl> &urls) {
    if(!m_token.isEmpty())return fail(tr("Install or cancel the current font preview first."));
    QStringList paths;
    for(const auto &url:urls){if(!url.isLocalFile())return fail(tr("Choose font files or folders on this computer."));paths<<url.toLocalFile();}
    m_status=tr("Reading font files…");return request({{"action","stage"},{"paths",paths}});
}
bool FontLibrary::install() {
    if(m_token.isEmpty())return fail(tr("Choose fonts to preview first."));
    m_status=tr("Installing into your shared user library…");return request({{"action","install"},{"token",m_token}},true);
}
bool FontLibrary::cancelStage() {
    if(m_token.isEmpty())return true;
    return request({{"action","cancel"},{"token",m_token}});
}
bool FontLibrary::changeFile(const QString &action) {
    const QString source=m_selected.value("source").toString(),path=m_selected.value("path").toString();
    if(action=="enable" && source=="Disabled")return request({{"action",action},{"token",m_selected.value("token")}},true);
    if((action!="disable" && action!="remove") || source!="User")return fail(tr("System fonts are read-only. Select a font in your shared user library."));
    QVariantList usage;
    oma_fonts_usage([](int doc,int,const char *layer,const char *,const char *file,int,void *u){
        static_cast<QVariantList*>(u)->append(QVariantMap{{"doc",doc},{"layer",str(layer)},{"path",str(file)}});
    },&usage);
    for(const auto &v:usage)if(v.toMap().value("path").toString()==path)
        return fail(tr("This font is used by an open document. Replace it or close that document before changing the file."));
    return request({{"action",action},{"path",path}},true);
}
void FontLibrary::finished(int code,QProcess::ExitStatus exitStatus) {
    const auto output=m_process.readAllStandardOutput();
    const auto result=QJsonDocument::fromJson(output).object();
    const QString action=m_action;
    if(exitStatus!=QProcess::NormalExit || code || !result.value("ok").toBool()) {
        if(action=="install" || action=="disable" || action=="enable" || action=="remove") { oma_fonts_refresh(); emit refreshed(); }
        rebuild();updateUsage();fail(result.value("error").toString(tr("The font operation failed. Refresh the library to check its current state.")));return;
    }
    if(action=="stage") {
        m_token=result.value("token").toString();m_staged.clear();
        for(const auto &v:result.value("entries").toVariant().toList()) {
            const auto item=v.toMap();
            for(const auto &f:item.value("faces").toList()) {auto face=f.toMap();face["path"]=item["path"];face["source"]="Preview";face["name"]=face["fullname"];m_staged.append(face);}
        }
        if(!m_staged.isEmpty())m_selected=m_staged.first().toMap();
        m_status=tr("Preview these fonts, then install them for all your apps.");
    } else if(action=="cancel") {
        m_token.clear();m_staged.clear();m_selected.clear();m_status=tr("Font preview cancelled.");
    } else if(action=="list") {
        m_disabled=result.value("entries").toVariant().toList();rebuild();
    } else {
        if(action=="install"){m_token.clear();m_staged.clear();m_selected.clear();}
        const QString warning=result.value("warning").toString();
        m_status=warning.isEmpty()?tr("Shared font library updated. Other apps may need to reopen their font list."):warning;
        if(oma_fonts_refresh())m_status+=tr(" Finish the current edit, then press Refresh in OmaImage.");
        rebuild();updateUsage();emit refreshed();
        request({{"action","list"}});
    }
    ++m_revision;emit changed();
}
void FontLibrary::updateUsage() {
    QVariantList missingFaces;
    oma_fonts_usage([](int doc,int layer,const char *layerName,const char *font,const char *,int missing,void *u){
        if(missing && doc==oma_docs_current())static_cast<QVariantList*>(u)->append(QVariantMap{{"layer",layer},{"layerName",str(layerName)},{"font",str(font)}});
    },&missingFaces);
    if(missingFaces!=m_missing) {
        m_missing=std::move(missingFaces);
        emit missingChanged();
    }
    if(!m_pendingFonts.isEmpty()) {
        QSet<int> open;
        for(int i=0;i<oma_docs_count();++i)open.insert(oma_docs_id(i));
        m_pendingFonts.intersect(open);
        if(m_missing.isEmpty())m_pendingFonts.remove(oma_docs_id(oma_docs_current()));
    }
    emit changed();
}
bool FontLibrary::replaceMissing(const QString &required) {
    if(busy())return false;
    if(m_guard){const auto error=m_guard();if(!error.isEmpty())return fail(error);}
    const auto source=m_selected.value("source").toString();
    if(source!="User" && source!="System")return fail(tr("Select an installed replacement font first."));
    int result=oma_fonts_replace(required.toUtf8().constData(),m_selected.value("name").toString().toUtf8().constData());
    if(result<=0)return fail(result==-2?tr("Unlock the affected text layers or their parent groups before replacing this font."):
        tr("Could not replace this font. Finish any active edits and check that the replacement is installed."));
    m_status=result==1 ? tr("Replaced the font on one text layer. Undo restores the previous font.")
                       : tr("Replaced the font on %1 text layers. Undo restores the previous font.").arg(result);
    updateUsage();emit documentChanged();return true;
}
void FontLibrary::favourite(const QString &family,bool on) {
    QSettings settings;auto names=settings.value("fonts/favourites").toStringList();
    if(on && !names.contains(family))names<<family;
    if(!on){names.removeAll(family);for(const auto &v:m_families)if(v.toMap()["family"]==family)for(const auto &f:v.toMap()["faces"].toList())names.removeAll(f.toMap()["name"].toString());}
    settings.setValue("fonts/favourites",names);rebuild();emit favouritesChanged();
}
bool FontLibrary::addCollection(const QString &name) {
    auto all=groups();const QString clean=name.trimmed();
    if(clean.isEmpty() || clean.size()>80 || all.contains(clean))return fail(tr("Choose a new collection name of 1–80 characters."));
    all[clean]=QStringList{};QSettings().setValue("fonts/collections",all);++m_revision;emit changed();return true;
}
bool FontLibrary::removeCollection(const QString &name) {auto all=groups();all.remove(name);QSettings().setValue("fonts/collections",all);++m_revision;emit changed();return true;}
bool FontLibrary::inCollection(const QString &family,const QString &name) const {return groups().value(name).toStringList().contains(family);}
void FontLibrary::collect(const QString &family,const QString &name,bool on) {
    auto all=groups();if(!all.contains(name))return;auto members=all[name].toStringList();
    if(on && !members.contains(family))members<<family;if(!on)members.removeAll(family);
    all[name]=members;QSettings().setValue("fonts/collections",all);++m_revision;emit changed();
}
QImage FontLibrary::preview(const QSize &requested) const {
    const QSize size(qBound(100,requested.width()>0?requested.width():620,2048),qBound(80,requested.height()>0?requested.height():240,1024));
    QImage image(size,QImage::Format_ARGB32_Premultiplied);image.fill(Qt::transparent);
    const QString source=m_selected.value("source").toString();
    const QByteArray name=m_selected.value("name").toString().toUtf8(),file=(source=="Preview" || source=="Disabled")?m_selected.value("path").toString().toUtf8():QByteArray{};
    if(!m_selected.isEmpty())oma_font_preview(name.constData(),file.constData(),m_selected.value("index").toInt(),m_specimen.toUtf8().constData(),m_size,size.width(),size.height(),image.bits());
    return image;
}
