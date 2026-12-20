// omaimage — Phase 2 shell: canvas with zoom/pan/paint, undo, save.
#include <QGuiApplication>
#include <QPointer>
#include <QMimeData>
#include <QFileSystemWatcher>
#include <QSet>
#include <QStyleHints>
#include <QStandardPaths>
#include <QSettings>
#include <QClipboard>
#include <QPainter>
#include <QFontDatabase>
#include <QDir>
#include <QTemporaryDir>
#include <QFile>
#include <QQmlApplicationEngine>
#include "agentskill.h"
#include "../core/api/omaprojection.h"
#include <QQmlContext>
#include <cmath>
#include <algorithm>
#include <vector>
#include <cstring>
#include <thread>
#include <chrono>
#include <QQmlEngine>
#include <QAbstractItemModel>
#include <QQuickWindow>
#include <QTimer>
#include <QMouseEvent>
#include <QElapsedTimer>
#include <QKeyEvent>
#include <QPointerEvent>
#include <functional>
#include <QObject>
#include <QVariant>
#include <QUrl>
#include <QtMath>
#include <cstdio>
#include <QFileInfo>
#include <QQuickTextDocument>
#include <QTextDocument>
#include <QTextBlock>
#include <QTextCursor>
#include "../core/api/bridge.h"
#include "../core/api/toolstack.h"
#include "canvasview.h"
#include "navigatorview.h"
#include "layersmodel.h"
#include "resourcemodel.h"
#include "shapelibrary.h"
#include "fontlibrary.h"
#include "typography.h"
#include "editingworkspace.h"
#include "assistcontroller.h"
#include "localaisetup.h"
#include "selectionassist.h"
#include "upscalecontroller.h"
#include "textlibrary.h"
#include "actions.h"
#include "actionbatch.h"
#include "colourpipeline.h"
#include "previewrenderer.h"
#include "graphicsruntime.h"
#include "hdrpreview.h"
#include "automationstudio.h"
#include "frametimeline.h"
#include "documentactions.h"
#include "../core/openwork.h"
#include "documentpath.h"
#include "../core/scratcherror.h"
#include "appresources.h"
#include <oma/gpu/quick.h>
#include <QJsonDocument>
#include <QJsonObject>
#include <QCryptographicHash>
#include <QRegularExpression>
#include <QColorSpace>
#include <QBuffer>
#include "sessionrecovery.h"
#include "fillcontroller.h"
#include "rawcontroller.h"
#include "colorrange.h"
#include "selectmask.h"
#include "resourcesettings.h"

// See Engine::pumpProgress. Timer events are held back (they fire again
// later; a one-shot QTimer's underlying timer keeps ticking until its own
// timerEvent stops it) for QTimer and for every class of ours, and pass
// for Qt's own machinery (windows, the scene graph, animations).
class ProgressShield : public QObject {
public:
    std::function<void()> cancel;
    QRectF cancelRect;
    bool eventFilter(QObject *o, QEvent *e) override {
        if (e->isInputEvent()) {
            if (e->type() == QEvent::KeyPress && static_cast<QKeyEvent *>(e)->key() == Qt::Key_Escape) {
                if (cancel) cancel();
                return true;
            }
            if (e->isPointerEvent() && o->isWindowType()) {
                auto *pe = static_cast<QPointerEvent *>(e);
                if (!pe->points().isEmpty() && cancelRect.contains(pe->points().first().position())) return false;
            }
            return true;
        }
        if (e->type() == QEvent::ShortcutOverride || e->type() == QEvent::Shortcut ||
            e->type() == QEvent::DragEnter || e->type() == QEvent::Drop) return true;
        if (e->type() == QEvent::Timer) {
            if (o->isWindowType()) return false;
            const char *cls = o->metaObject()->className();
            return cls[0] != 'Q' || !strcmp(cls, "QTimer") || !strcmp(cls, "QSingleShotTimer");
        }
        return false;
    }
};

// Follows the desktop theme's ACCENT, and nothing else.
//
// Surfaces and text retain the fixed Oma tools palette. The desktop accent
// colours interactive chrome - buttons, selection and focus - while the canvas
// surround and panels keep their Oma colours. See the note atop ui/Theme.qml.
//
// Three things this has to survive, all of them theme update cases:
//   · a theme change REPLACES the `current` symlink, so a watcher armed on the
//     old target goes deaf - re-arm all three paths on every change;
//   · the path does not exist at all on plain Arch or in CI, where the app must
//     still look finished - hence the fallback to the fixed Oma accent;
//   · the value can be junk, so it is validated before it is believed.
class DesktopTheme : public QObject {
    Q_OBJECT
    Q_PROPERTY(QColor accent READ accent NOTIFY accentChanged)
    Q_PROPERTY(bool following READ following NOTIFY accentChanged)
public:
    explicit DesktopTheme(QObject *parent = nullptr) : QObject(parent) {
        connect(&m_watch, &QFileSystemWatcher::fileChanged, this, [this] { reload(); });
        connect(&m_watch, &QFileSystemWatcher::directoryChanged, this, [this] { reload(); });
        reload();
    }
    QColor accent() const { return m_accent; }
    bool following() const { return m_following; }
    static QColor fixedAccent() { return QColor(QStringLiteral("#27C2FF")); }
signals:
    void accentChanged();
private:
    static QString base() { return QDir::homePath() + QStringLiteral("/.local/state/omarchy/current"); }
    void rearm() {
        const QStringList had = m_watch.files() + m_watch.directories();
        if (!had.isEmpty()) m_watch.removePaths(had);
        for (const QString &p : { base(), base() + QStringLiteral("/theme"),
                                  base() + QStringLiteral("/theme/colors.toml") })
            if (QFileInfo::exists(p)) m_watch.addPath(p);
    }
    void reload() {
        rearm();
        const QColor found = read();
        const QColor want = found.isValid() ? found : fixedAccent();
        const bool follow = found.isValid();
        if (want == m_accent && follow == m_following) return;
        m_accent = want; m_following = follow;
        emit accentChanged();
    }
    // A twenty line reader beats a TOML dependency, and matches what the
    // other desktop applications do: skip blanks and comments, split on the
    // first '=', strip one layer of quotes, and validate before believing it.
    static QColor read() {
        QFile f(base() + QStringLiteral("/theme/colors.toml"));
        if (!f.open(QIODevice::ReadOnly | QIODevice::Text)) return {};
        while (!f.atEnd()) {
            const QByteArray line = f.readLine().trimmed();
            if (line.isEmpty() || line.startsWith('#')) continue;
            const int eq = line.indexOf('=');
            if (eq < 0 || line.left(eq).trimmed() != "accent") continue;
            QString v = QString::fromUtf8(line.mid(eq + 1).trimmed());
            if (v.size() >= 2 && (v.front() == QLatin1Char('"') || v.front() == QLatin1Char('\'')) &&
                v.back() == v.front())
                v = v.mid(1, v.size() - 2);
            const QColor c = QColor::fromString(v);
            return c.isValid() ? c : QColor();
        }
        return {};
    }
    QFileSystemWatcher m_watch;
    QColor m_accent = fixedAccent();
    bool m_following = false;
};

#include "panelwindows.h"

class Engine : public QObject {
    Q_OBJECT
    Q_PROPERTY(bool busy READ busy NOTIFY busyChanged)
    // Counts guide changes (add, move, remove, clear, undo): a binding that reads it follows guideCount().
    Q_PROPERTY(int guidesRevision READ guidesRevision NOTIFY guidesChanged)
    Q_PROPERTY(bool selectionPresent READ hasSelection NOTIFY selectionChanged)
    Q_PROPERTY(bool transformingSelection READ transformingSelection NOTIFY tsStateChanged)
    Q_PROPERTY(bool reselectAvailable READ canReselect NOTIFY selectionChanged)
    // Which path is picked, as a property. selectedPath() is an invokable, so
    // a binding that calls it tracks nothing and keeps a stale answer; pick a
    // different path and the menu or button gated on it does not notice.
    // pathsChanged already fires on selection - pathSelect goes through
    // pathsTouched - so the signal was there and simply was not being used.
    Q_PROPERTY(int selectedPathId READ selectedPath NOTIFY pathsChanged)
    Q_PROPERTY(QString version READ version CONSTANT)
    Q_PROPERTY(QString imagePath READ imagePath NOTIFY imageChanged)
    Q_PROPERTY(bool hasImage READ hasImage NOTIFY imageChanged)
    Q_PROPERTY(double brushSize READ brushSize WRITE setBrushSize NOTIFY brushChanged)
    Q_PROPERTY(double brushOpacity READ brushOpacity WRITE setBrushOpacity NOTIFY brushChanged)
    Q_PROPERTY(double brushFlow READ brushFlow WRITE setBrushFlow NOTIFY brushChanged)
    Q_PROPERTY(bool brushHasFlow READ brushHasFlow NOTIFY toolChanged)
    Q_PROPERTY(bool prefSpringLoaded READ prefSpringLoaded WRITE setPrefSpringLoaded NOTIFY prefsChanged)
    Q_PROPERTY(int prefSpringDelay READ prefSpringDelay WRITE setPrefSpringDelay NOTIFY prefsChanged)
    Q_PROPERTY(bool transformKeepRatio READ transformKeepRatio WRITE setTransformKeepRatio NOTIFY prefsChanged)
    Q_PROPERTY(double brushHardness READ brushHardness WRITE setBrushHardness NOTIFY brushChanged)
    Q_PROPERTY(double brushForce READ brushForce WRITE setBrushForce NOTIFY brushChanged)
    // Smoothing: on/off, samples averaged (1..100) and pen weight (3..1000)
    Q_PROPERTY(bool brushSmoothing READ brushSmoothing WRITE setBrushSmoothing NOTIFY brushChanged)
    // Ink nib: shape, aspect and angle; the nib size is the brush size
    Q_PROPERTY(int inkBlobType READ inkBlobType WRITE setInkBlobType NOTIFY brushChanged)
    Q_PROPERTY(double inkAspect READ inkAspect WRITE setInkAspect NOTIFY brushChanged)
    Q_PROPERTY(double inkAngle READ inkAngle WRITE setInkAngle NOTIFY brushChanged)
    Q_PROPERTY(int brushSmoothingQuality READ brushSmoothingQuality WRITE setBrushSmoothingQuality NOTIFY brushChanged)
    Q_PROPERTY(double brushSmoothingFactor READ brushSmoothingFactor WRITE setBrushSmoothingFactor NOTIFY brushChanged)
    Q_PROPERTY(double brushSpacing READ brushSpacing WRITE setBrushSpacing NOTIFY brushChanged)
    Q_PROPERTY(bool brushDynamics READ brushDynamics WRITE setBrushDynamics NOTIFY brushChanged)
    Q_PROPERTY(int brushPressure READ brushPressure WRITE setBrushPressure NOTIFY brushChanged)
    Q_PROPERTY(double brushMinSize READ brushMinSize WRITE setBrushMinSize NOTIFY brushChanged)
    Q_PROPERTY(QVariantList brushSizeCurve READ brushSizeCurve NOTIFY brushChanged)
    Q_PROPERTY(QVariantList brushOpacityCurve READ brushOpacityCurve NOTIFY brushChanged)
    Q_PROPERTY(double brushScatter READ brushScatter WRITE setBrushScatter NOTIFY brushChanged)
    Q_PROPERTY(double brushAngleJitter READ brushAngleJitter WRITE setBrushAngleJitter NOTIFY brushChanged)
    Q_PROPERTY(int brushBlendIndex READ brushBlendIndex WRITE setBrushBlendIndex NOTIFY brushChanged)
    // retouch brushes: Dodge/Burn (type, range, exposure) and Blur/Sharpen (type, rate)
    Q_PROPERTY(bool spongeSaturate READ spongeSaturate WRITE setSpongeSaturate NOTIFY retouchChanged)
    Q_PROPERTY(bool dodgeBurn READ dodgeBurn WRITE setDodgeBurn NOTIFY retouchChanged)
    Q_PROPERTY(int dodgeRange READ dodgeRange WRITE setDodgeRange NOTIFY retouchChanged)
    Q_PROPERTY(double dodgeExposure READ dodgeExposure WRITE setDodgeExposure NOTIFY retouchChanged)
    Q_PROPERTY(bool convolveSharpen READ convolveSharpen WRITE setConvolveSharpen NOTIFY retouchChanged)
    Q_PROPERTY(double convolveRate READ convolveRate WRITE setConvolveRate NOTIFY retouchChanged)
    Q_PROPERTY(QVariantMap wandOptions READ wandOptions NOTIFY wandOptionsChanged)
    Q_PROPERTY(double bucketTolerance READ bucketTolerance WRITE setBucketTolerance NOTIFY brushChanged)
    Q_PROPERTY(int gradientType READ gradientType WRITE setGradientType NOTIFY brushChanged)
    // Gradient tool colours: false = foreground to background, true = the
    // Gradients panel's pick. Paint Bucket: 0 foreground, 1 background,
    // 2 the Patterns panel's pick (Ctrl swaps 0/1 on the canvas).
    Q_PROPERTY(bool gradientLibrary READ gradientLibrary WRITE setGradientLibrary NOTIFY brushChanged)
    // Preferences (Edit > Preferences…): stored under prefs/ in the
    // settings file, applied to the engine / the chrome at once
    Q_PROPERTY(int prefHistoryStates READ prefHistoryStates WRITE setPrefHistoryStates NOTIFY prefsChanged)
    Q_PROPERTY(int prefInterpolation READ prefInterpolation WRITE setPrefInterpolation NOTIFY prefsChanged)
    Q_PROPERTY(int prefThreads READ prefThreads WRITE setPrefThreads NOTIFY prefsChanged)
    Q_PROPERTY(QString prefDensity READ prefDensity WRITE setPrefDensity NOTIFY prefsChanged)
    Q_PROPERTY(int prefCheckerSize READ prefCheckerSize WRITE setPrefCheckerSize NOTIFY prefsChanged)
    Q_PROPERTY(int prefCheckerTone READ prefCheckerTone WRITE setPrefCheckerTone NOTIFY prefsChanged)
    Q_PROPERTY(int prefRulerUnit READ prefRulerUnit WRITE setPrefRulerUnit NOTIFY prefsChanged)
    // Image server (sd.cpp /sdcpp/v1): remote URL + token, or a local server.
    Q_PROPERTY(QString serverUrl READ serverUrl WRITE setServerUrl NOTIFY prefsChanged)
    Q_PROPERTY(QString serverToken READ serverToken WRITE setServerToken NOTIFY prefsChanged)
    Q_PROPERTY(bool serverLocal READ serverLocal WRITE setServerLocal NOTIFY prefsChanged)
    Q_PROPERTY(QString serverCommand READ serverCommand WRITE setServerCommand NOTIFY prefsChanged)
    Q_PROPERTY(QString serverModels READ serverModels WRITE setServerModels NOTIFY prefsChanged)
    Q_PROPERTY(int bucketFillMode READ bucketFillMode WRITE setBucketFillMode NOTIFY brushChanged)
    // Shape tool: what the next drag makes (0 rectangle, 1 ellipse) and how
    Q_PROPERTY(bool penActive READ penActive NOTIFY pathsChanged)
    Q_PROPERTY(int shapeKind READ shapeKind WRITE setShapeKind NOTIFY shapeChanged)
    // View > Snap (master) and Snap To targets (bridge-owned flags)
    Q_PROPERTY(bool snap READ snap WRITE setSnap NOTIFY snapChanged)
    Q_PROPERTY(bool snapGuides READ snapGuides WRITE setSnapGuides NOTIFY snapChanged)
    Q_PROPERTY(bool snapGrid READ snapGrid WRITE setSnapGrid NOTIFY snapChanged)
    Q_PROPERTY(bool snapCanvas READ snapCanvas WRITE setSnapCanvas NOTIFY snapChanged)
    Q_PROPERTY(bool snapLayers READ snapLayers WRITE setSnapLayers NOTIFY snapChanged)
    Q_PROPERTY(bool snapPaths READ snapPaths WRITE setSnapPaths NOTIFY snapChanged)
    Q_PROPERTY(int gridSubdivisions READ gridSubdivisions WRITE setGridSubdivisions NOTIFY gridChanged)
    // the image grid: spacing and offset in px (View > Grid Settings…)
    Q_PROPERTY(double gridSpacingX READ gridSpacingX WRITE setGridSpacingX NOTIFY gridChanged)
    Q_PROPERTY(double gridSpacingY READ gridSpacingY WRITE setGridSpacingY NOTIFY gridChanged)
    Q_PROPERTY(double gridOffsetX READ gridOffsetX WRITE setGridOffsetX NOTIFY gridChanged)
    Q_PROPERTY(double gridOffsetY READ gridOffsetY WRITE setGridOffsetY NOTIFY gridChanged)
    Q_PROPERTY(bool shapeFill READ shapeFill WRITE setShapeFill NOTIFY shapeChanged)
    Q_PROPERTY(bool shapeStroke READ shapeStroke WRITE setShapeStroke NOTIFY shapeChanged)
    Q_PROPERTY(double shapeStrokeWidth READ shapeStrokeWidth WRITE setShapeStrokeWidth NOTIFY shapeChanged)
    // custom shapes: rounded-corner radius, polygon sides / star points, star inner ratio, line weight
    Q_PROPERTY(double shapeCornerRadius READ shapeCornerRadius WRITE setShapeCornerRadius NOTIFY shapeChanged)
    Q_PROPERTY(int shapeSides READ shapeSides WRITE setShapeSides NOTIFY shapeChanged)
    Q_PROPERTY(double shapeStarInner READ shapeStarInner WRITE setShapeStarInner NOTIFY shapeChanged)
    Q_PROPERTY(double shapeLineWeight READ shapeLineWeight WRITE setShapeLineWeight NOTIFY shapeChanged)
    Q_PROPERTY(QString textString READ textString WRITE setTextString NOTIFY textChanged)
    Q_PROPERTY(double textSize READ textSize WRITE setTextSize NOTIFY textChanged)
    Q_PROPERTY(bool textLayerSelected READ textLayerSelected NOTIFY textChanged)
    // on-canvas editing: true between a Type click and its commit
    Q_PROPERTY(bool textEditing READ textEditing NOTIFY textEditChanged)
    Q_PROPERTY(bool textUsesNative READ textUsesNative NOTIFY textChanged)
    Q_PROPERTY(QString textEditEpoch READ textEditEpoch NOTIFY textEditChanged)
    // Quick Mask (Q): true while the selection lives as the red channel;
    // undo/redo can flip it, and both fire docsChanged
    Q_PROPERTY(bool quickMask READ quickMask NOTIFY docsChanged)
    // Quick Mask Options: overlay colour (alpha = opacity) and whether the
    // colour marks the selected areas rather than the masked ones
    Q_PROPERTY(QColor quickMaskColor READ quickMaskColor WRITE setQuickMaskColor NOTIFY quickMaskOptionsChanged)
    Q_PROPERTY(bool quickMaskInverted READ quickMaskInverted WRITE setQuickMaskInverted NOTIFY quickMaskOptionsChanged)
    Q_PROPERTY(QColor textColor READ textColor WRITE setTextColor NOTIFY textChanged)
    Q_PROPERTY(QString textFont READ textFont WRITE setTextFont NOTIFY textChanged)
    Q_PROPERTY(int textJustify READ textJustify WRITE setTextJustify NOTIFY textChanged)
    Q_PROPERTY(bool filterActive READ filterActive NOTIFY filterChanged)
    Q_PROPERTY(QString filterTitle READ filterTitle NOTIFY filterChanged)
    // docsChanged fires on commit, undo/redo and stroke end — everything
    // that can create or kill the Fade stash — so the menu stays fresh
    Q_PROPERTY(QString fadeTitle READ fadeTitle NOTIFY docsChanged)
    Q_PROPERTY(bool filterFading READ filterFading NOTIFY filterChanged)
    // Layer ▸ New Adjustment Layer opened this session: the dialog starts
    // with its Smart choice on, so OK keeps the adjustment editable
    Q_PROPERTY(bool filterSmartRequested READ filterSmartRequested NOTIFY filterChanged)
    // Split view of the live preview, and the filters used most recently
    // Information panel: colour sample points (image coordinates, at most four)
    Q_PROPERTY(QVariantList samplePoints READ samplePoints NOTIFY samplePointsChanged)
    Q_PROPERTY(bool filterSplit READ filterSplit WRITE setFilterSplit NOTIFY filterSplitChanged)
    Q_PROPERTY(bool filterSplitVertical READ filterSplitVertical WRITE setFilterSplitVertical NOTIFY filterSplitChanged)
    Q_PROPERTY(QString lastFilterTitle READ lastFilterTitle NOTIFY filterChanged)
    Q_PROPERTY(QVariantList recentFilters READ recentFilters NOTIFY filterChanged)
    Q_PROPERTY(QVariantList filterProps READ filterProps NOTIFY filterChanged)
    Q_PROPERTY(bool filterEditing READ filterEditing NOTIFY filterChanged)
    Q_PROPERTY(bool filterNativePreview READ filterNativePreview NOTIFY filterChanged)
    Q_PROPERTY(QString filterOp READ filterOp NOTIFY filterChanged)
    Q_PROPERTY(int filterChannel READ filterChannel NOTIFY curveChanged)
    Q_PROPERTY(bool curveAvailable READ curveAvailable NOTIFY filterChanged)
    Q_PROPERTY(bool curvePointModel READ curvePointModel NOTIFY filterChanged)
    Q_PROPERTY(double filterOpacity READ filterOpacity WRITE setFilterOpacity NOTIFY filterBlendChanged)
    // Levels eyedroppers: 0 none, 1 black, 2 grey, 3 white point (armed
    // from the dialog; the canvas routes the next click here)
    Q_PROPERTY(int filterPickMode READ filterPickMode WRITE setFilterPickMode NOTIFY filterPickModeChanged)
    Q_PROPERTY(int filterBlendIndex READ filterBlendIndex WRITE setFilterBlendIndex NOTIFY filterBlendChanged)
    // Layer Style session (PSD Layer > Layer Style dialog)
    Q_PROPERTY(bool styleActive READ styleActive NOTIFY styleChanged)
    Q_PROPERTY(int styleFill READ styleFill NOTIFY styleChanged)
    Q_PROPERTY(QStringList styleNames READ styleNames CONSTANT)
    Q_PROPERTY(bool styleCanPaste READ styleCanPaste NOTIFY styleChanged)
    Q_PROPERTY(double textLetterSpacing READ textLetterSpacing WRITE setTextLetterSpacing NOTIFY textChanged)
    Q_PROPERTY(double textLineSpacing READ textLineSpacing WRITE setTextLineSpacing NOTIFY textChanged)
    // paragraph (fixed-box) text: the selected layer's box, or the mode
    // a Type drag will create with
    Q_PROPERTY(bool textBoxFixed READ textBoxFixed WRITE setTextBoxFixed NOTIFY textChanged)
    Q_PROPERTY(double textBoxWidth READ textBoxWidth WRITE setTextBoxWidth NOTIFY textChanged)
    Q_PROPERTY(double textBoxHeight READ textBoxHeight WRITE setTextBoxHeight NOTIFY textChanged)
    Q_PROPERTY(QColor brushColor READ brushColor WRITE setBrushColor NOTIFY brushChanged)
    Q_PROPERTY(QColor backgroundColor READ backgroundColor WRITE setBackgroundColor NOTIFY brushChanged)
    // Swatches: the engine's palettes and the colours used most recently
    Q_PROPERTY(QStringList paletteNames READ paletteNames NOTIFY palettesChanged)
    Q_PROPERTY(QStringList fontFavourites READ fontFavourites NOTIFY fontFavouritesChanged)
    // Keyboard shortcuts: every binding is looked up by its default
    // sequence, which doubles as its id; the revision re-evaluates bindings
    Q_PROPERTY(int shortcutsRevision READ shortcutsRevision NOTIFY shortcutsChanged)
    // Input: stylus pressure shaping and the defaults a session starts with
    Q_PROPERTY(double prefPressureGamma READ prefPressureGamma WRITE setPrefPressureGamma NOTIFY prefsChanged)
    Q_PROPERTY(bool prefSmoothingStart READ prefSmoothingStart WRITE setPrefSmoothingStart NOTIFY prefsChanged)
    Q_PROPERTY(QVariantList recentColours READ recentColours NOTIFY recentColoursChanged)
    Q_PROPERTY(int tool READ tool WRITE setTool NOTIFY toolChanged)
    Q_PROPERTY(int fgState READ fgState NOTIFY tsStateChanged)
    Q_PROPERTY(bool fgPreview READ fgPreview NOTIFY tsStateChanged)
    Q_PROPERTY(bool fgCanApply READ fgCanApply NOTIFY tsStateChanged)
    Q_PROPERTY(int docCount READ docCount NOTIFY docsChanged)
    Q_PROPERTY(bool progressActive READ progressActive NOTIFY progressChanged)
    Q_PROPERTY(double progressValue READ progressValue NOTIFY progressChanged)
    Q_PROPERTY(QString progressText READ progressText NOTIFY progressChanged)
    Q_PROPERTY(bool progressCancellable READ progressCancellable NOTIFY progressChanged)
    Q_PROPERTY(bool progressStopping READ progressStopping NOTIFY progressChanged)
    Q_PROPERTY(int currentDoc READ currentDoc NOTIFY docsChanged)
    Q_PROPERTY(int docWidth READ docWidth NOTIFY docsChanged)
    Q_PROPERTY(int docHeight READ docHeight NOTIFY docsChanged)
    Q_PROPERTY(double docResolution READ docResolution NOTIFY docsChanged)
    // Tool-stack-only tools (rect select, move) exist only when the
    // upstream Tool stack is on (OMA_TOOL_STACK=1).
    Q_PROPERTY(bool toolStack READ toolStack CONSTANT)
public:
    Engine() {
        oma_ts_transform_keep_ratio(transformKeepRatio());
        const auto defaults = wandOptions();
        for (auto it = defaults.cbegin(); it != defaults.cend(); ++it)
            setWandOption(it.key(), QSettings().value("wand/" + it.key(), it.value()));
        oma_engine_set_message_handler(&Engine::onMessage, this);
        oma_engine_set_busy_handler(&Engine::onBusy, this);
        oma_engine_set_dirty_handler(&Engine::onDirty, this);
        oma_engine_set_progress_handler(&Engine::onProgress, this);
        oma_engine_set_resized_handler(&Engine::onResized, this);
        oma_engine_set_guides_handler(&Engine::onGuides, this);
        // The selection moves for reasons far beyond this class - a marquee
        // drag, an undo, a document switch - so re-read it whenever the
        // program admits that something changed. Cheap: one channel query.
        connect(this, &Engine::docsChanged,  this, &Engine::selectionChanged);
        connect(this, &Engine::imageChanged, this, &Engine::selectionChanged);
        connect(this, &Engine::tsStateChanged, this, &Engine::selectionChanged);
    }
    bool progressActive() const { return m_progressActive; }
    double progressValue() const { return m_progressValue; }
    QString progressText() const { return m_progressText; }
    bool progressCancellable() const { return m_progressActive && oma_progress_cancellable(); }
    bool progressStopping() const { return m_progressActive && oma_progress_cancelled(); }
    // Cancel from the card, or Escape while the shield is up
    Q_INVOKABLE void progressCancel() { if (!progressCancellable()) return; oma_progress_cancel(); emit progressChanged(); }
    // the one place a pointer may land while an operation runs (window coords)
    Q_INVOKABLE void setProgressCancelRect(double x, double y, double w, double h) {
        m_cancelRect = QRectF(x, y, w, h);
        if (m_shield) m_shield->cancelRect = m_cancelRect;
    }
    // An engine operation under way. The engine reports long work through its progress levels
    // (it pumps events while they stand), so those answer here as well as the handler's latch:
    // every busy() guard then holds while an operation runs.
    bool busy() const { return m_busy || oma_progress_active(); }
    int guidesRevision() const { return m_guidesRevision; }
    QString version() const { return QString::fromUtf8(oma_engine_version()); }
    QString imagePath() const { return QString::fromUtf8(oma_doc_path()); }
    bool hasImage() const { return oma_doc_is_open(); }
    double brushSize() const { return oma_brush_get_size(); }
    void setBrushSize(double s) { oma_brush_set_size(s); emit brushChanged(); }
    double brushOpacity() const { return oma_brush_get_opacity(); }
    double brushFlow() const { return oma_brush_get_flow(); }
    void setBrushFlow(double v) { oma_brush_set_flow(v); if (!m_prefsLoading) QSettings().setValue("brush/flow", brushFlow()); emit brushChanged(); }
    bool brushHasFlow() const { return tool()==OMA_TOOL_BRUSH || tool()==OMA_TOOL_PENCIL || tool()==OMA_TOOL_AIRBRUSH || tool()==OMA_TOOL_ERASER || tool()==OMA_TOOL_CLONE || tool()==OMA_TOOL_HEAL; }
    bool prefSpringLoaded() const { return QSettings().value("prefs/springLoaded", true).toBool(); }
    void setPrefSpringLoaded(bool v) { prefStore("springLoaded", v); }
    int prefSpringDelay() const { return qBound(50, QSettings().value("prefs/springDelay", 200).toInt(), 2000); }
    void setPrefSpringDelay(int v) { prefStore("springDelay", qBound(50, v, 2000)); }
    bool transformKeepRatio() const { return QSettings().value("transform/keepRatio", true).toBool(); }
    void setTransformKeepRatio(bool on) {
        QSettings().setValue("transform/keepRatio", on); oma_ts_transform_keep_ratio(on); emit prefsChanged();
    }
#include "numericinput.inc"
#include "contextkeys.inc"
    void setBrushOpacity(double o) { oma_brush_set_opacity(o); emit brushChanged(); }
    double brushHardness() const { return oma_brush_get_hardness(); }
    void setBrushHardness(double h) { oma_brush_set_hardness(h); emit brushChanged(); }
    double brushForce() const { return oma_brush_get_force(); }
    int inkBlobType() const { int t = 0; oma_ink_get(&t, nullptr, nullptr, nullptr); return t; }
    double inkAspect() const { double a = 1; oma_ink_get(nullptr, &a, nullptr, nullptr); return a; }
    double inkAngle() const { double a = 0; oma_ink_get(nullptr, nullptr, &a, nullptr); return a; }
    void setInkBlobType(int t) { oma_ink_set(t, inkAspect(), inkAngle(), 0); emit brushChanged(); }
    void setInkAspect(double a) { oma_ink_set(inkBlobType(), a, inkAngle(), 0); emit brushChanged(); }
    void setInkAngle(double a) { oma_ink_set(inkBlobType(), inkAspect(), a, 0); emit brushChanged(); }
    bool brushSmoothing() const { int on = 0; oma_brush_get_smoothing(&on, nullptr, nullptr); return on != 0; }
    int brushSmoothingQuality() const { int q = 20; oma_brush_get_smoothing(nullptr, &q, nullptr); return q; }
    double brushSmoothingFactor() const { double f = 50; oma_brush_get_smoothing(nullptr, nullptr, &f); return f; }
    void setBrushSmoothing(bool on) { oma_brush_set_smoothing(on ? 1 : 0, brushSmoothingQuality(), brushSmoothingFactor()); emit brushChanged(); }
    void setBrushSmoothingQuality(int q) { oma_brush_set_smoothing(brushSmoothing() ? 1 : 0, q, brushSmoothingFactor()); emit brushChanged(); }
    void setBrushSmoothingFactor(double f) { oma_brush_set_smoothing(brushSmoothing() ? 1 : 0, brushSmoothingQuality(), f); emit brushChanged(); }
    void setBrushForce(double f) { oma_brush_set_force(f); emit brushChanged(); }
    double brushSpacing() const { return oma_brush_get_spacing(); }
    void setBrushSpacing(double sp) { oma_brush_set_spacing(sp); emit brushChanged(); }
    bool brushDynamics() const { return oma_dynamics_get_enabled(); }
    void setBrushDynamics(bool on) { oma_dynamics_set_enabled(on); storeBrushDynamics(); }
    int brushPressure() const { return oma_dynamics_get_pressure(); }
    void setBrushPressure(int mode) { oma_dynamics_set_pressure(mode); storeBrushDynamics(); }
    double brushMinSize() const { return oma_dynamics_get_min_size(); }
    void setBrushMinSize(double v) { oma_dynamics_set_min_size(v); storeBrushDynamics(); }
    double brushScatter() const { return oma_dynamics_get_scatter(); }
    void setBrushScatter(double v) { oma_dynamics_set_scatter(v); storeBrushDynamics(); }
    double brushAngleJitter() const { return oma_dynamics_get_angle(); }
    void setBrushAngleJitter(double v) { oma_dynamics_set_angle(v); storeBrushDynamics(); }
    QVariantList pressureCurve(int channel) const {
        double xy[34];const int n=oma_dynamics_get_curve(channel,xy);QVariantList points;
        for(int i=0;i<n;++i)points << QVariantMap{{"x",xy[2*i]},{"y",xy[2*i+1]}};
        return points;
    }
    QVariantList brushSizeCurve() const { return pressureCurve(0); }
    QVariantList brushOpacityCurve() const { return pressureCurve(1); }
    Q_INVOKABLE bool setPressureCurves(const QVariantList &size,const QVariantList &opacity) {
        double xy[2][34];int n[2];const QVariantList lists[]={size,opacity};
        for(int c=0;c<2;++c) {
            n[c]=lists[c].size();if(n[c]<2 || n[c]>17)return false;
            for(int i=0;i<n[c];++i) {
                const auto p=lists[c][i].toMap();bool okX=false,okY=false;
                double x=p.value("x").toDouble(&okX),y=p.value("y").toDouble(&okY);
                if(!okX || !okY || !qIsFinite(x) || !qIsFinite(y) || x<0 || x>1 || y<0 || y>1 ||
                   (i==0 && x!=0) || (i==n[c]-1 && x!=1) || (i>0 && x-xy[c][2*i-2]<.001))return false;
                xy[c][2*i]=x;xy[c][2*i+1]=y;
            }
        }
        for(int c=0;c<2;++c)oma_dynamics_set_curve(c,xy[c],n[c]);storeBrushDynamics();return true;
    }
    void resetPressureCurves() { const double xy[]={0,0,1,1};for(int c=0;c<2;++c)oma_dynamics_set_curve(c,xy,2);storeBrushDynamics(); }
    void storeBrushDynamics() {
        if (!m_prefsLoading) {
            QSettings s;
            s.setValue("brushDynamics/enabled", brushDynamics());
            s.setValue("brushDynamics/pressure", brushPressure());
            s.setValue("brushDynamics/minSize", brushMinSize());
            s.setValue("brushDynamics/scatter", brushScatter());
            s.setValue("brushDynamics/angle", brushAngleJitter());
            s.setValue("brushDynamics/sizeCurve", brushSizeCurve());
            s.setValue("brushDynamics/opacityCurve", brushOpacityCurve());
        }
        emit brushChanged();
    }
    int brushBlendIndex() const { return oma_brush_get_blend_index(); }
    void setBrushBlendIndex(int i) { oma_brush_set_blend_index(i); emit brushChanged(); }
    Q_INVOKABLE QString selectionRefinePreview(double feather, int shift, double contrast) {
        int w=0,h=0;
        unsigned char *data=oma_sel_refine_preview(feather,shift,contrast,768,&w,&h);
        if(!data)return {};
        QImage image(data,w,h,w,QImage::Format_Grayscale8);
        QByteArray png;QBuffer buffer(&png);buffer.open(QIODevice::WriteOnly);
        const bool ok=image.save(&buffer,"PNG");free(data);
        return ok ? QStringLiteral("data:image/png;base64,")+QString::fromLatin1(png.toBase64()) : QString();
    }
    Q_INVOKABLE bool selectionRefine(double feather, int shift, double contrast, int output) {
        if(oma_sel_refine(feather,shift,contrast,output))return false;
        emit docsChanged();return true;
    }
    Q_INVOKABLE bool selectionRefineBrush(int radius) {
        if(oma_sel_refine_brush(radius))return false;
        emit toolChanged();emit tsStateChanged();return true;
    }
    QVariantMap wandOptions() const {
        OmaWandOptions o; oma_wand_get_options(&o);
        return {{"tolerance",o.tolerance},{"feather",o.feather},{"contiguous",bool(o.contiguous)},
                {"sampleMerged",bool(o.sample_merged)},{"antialias",bool(o.antialias)},
                {"transparent",bool(o.transparent)},{"diagonal",bool(o.diagonal)}};
    }
    Q_INVOKABLE void setWandOption(const QString &name, const QVariant &value) {
        OmaWandOptions o; oma_wand_get_options(&o);
        if(name=="tolerance") o.tolerance=value.toDouble();
        else if(name=="feather") o.feather=value.toDouble();
        else if(name=="contiguous") o.contiguous=value.toBool();
        else if(name=="sampleMerged") o.sample_merged=value.toBool();
        else if(name=="antialias") o.antialias=value.toBool();
        else if(name=="transparent") o.transparent=value.toBool();
        else if(name=="diagonal") o.diagonal=value.toBool();
        else return;
        if(oma_wand_set_options(&o)) return;
        QSettings().setValue("wand/"+name,wandOptions().value(name));
        emit wandOptionsChanged();
    }
    double bucketTolerance() const { return oma_bucket_get_tolerance(); }
    void setBucketTolerance(double t) { oma_bucket_set_tolerance(t); emit brushChanged(); }
    int gradientType() const { return oma_gradient_get_type(); }
    void setGradientType(int t) { oma_gradient_set_type(t); emit brushChanged(); }
    // ---- preferences ----
    int prefHistoryStates() const { return oma_prefs_get_history_states(); }
    void setPrefHistoryStates(int n) { oma_prefs_set_history_states(n); prefStore("historyStates", oma_prefs_get_history_states()); }
    int prefInterpolation() const { return oma_prefs_get_interpolation(); }
    void setPrefInterpolation(int t) { oma_prefs_set_interpolation(t); prefStore("interpolation", oma_prefs_get_interpolation()); }
    int prefThreads() const { return oma_prefs_get_threads(); }
    void setPrefThreads(int n) { oma_prefs_set_threads(n); prefStore("threads", oma_prefs_get_threads()); }
    QString prefDensity() const { return m_prefDensity; }
    void setPrefDensity(const QString &d) {
        const QString v = (d == "normal" || d == "comfortable") ? d : QStringLiteral("compact");
        m_prefDensity = v; prefStore("density", v);
    }
    int prefCheckerSize() const { return m_prefCheckerSize; }
    void setPrefCheckerSize(int s) { m_prefCheckerSize = qBound(0, s, 2); prefStore("checkerSize", m_prefCheckerSize); }
    int prefCheckerTone() const { return m_prefCheckerTone; }
    void setPrefCheckerTone(int t) { m_prefCheckerTone = qBound(0, t, 2); prefStore("checkerTone", m_prefCheckerTone); }
    int prefRulerUnit() const { return m_prefRulerUnit; }
    void setPrefRulerUnit(int u) { m_prefRulerUnit = qBound(0, u, 3); prefStore("rulerUnit", m_prefRulerUnit); }
    // read the stored preferences and apply them (after the settings
    // file is named, so from main(), not the constructor)
    void loadPrefs() {
        QSettings s;
        m_prefsLoading = true;
        setBrushFlow(s.value("brush/flow", 1.0).toDouble());
        setPrefHistoryStates(s.value("prefs/historyStates", 100).toInt());
        setPrefInterpolation(s.value("prefs/interpolation", 2).toInt());
        // ResourceSettings applies and migrates the memory budget.
        setPrefThreads(s.value("prefs/threads", oma_prefs_get_threads()).toInt());
        setPrefDensity(s.value("prefs/density", "compact").toString());
        setPrefCheckerSize(s.value("prefs/checkerSize", 0).toInt());
        setPrefCheckerTone(s.value("prefs/checkerTone", 0).toInt());
        setPrefRulerUnit(s.value("prefs/rulerUnit", 0).toInt());
        setBrushDynamics(s.value("brushDynamics/enabled", false).toBool());
        setBrushPressure(s.value("brushDynamics/pressure", 3).toInt());
        setBrushMinSize(s.value("brushDynamics/minSize", 0.0).toDouble());
        setBrushScatter(s.value("brushDynamics/scatter", 0.0).toDouble());
        setBrushAngleJitter(s.value("brushDynamics/angle", 0.0).toDouble());
        setPressureCurves(s.value("brushDynamics/sizeCurve",brushSizeCurve()).toList(),s.value("brushDynamics/opacityCurve",brushOpacityCurve()).toList());
        m_prefsLoading = false;
        emit prefsChanged();
        oma_pointer_pressure_gamma_set(s.value("prefs/pressureGamma", 1.0).toDouble());
        m_prefSmoothingStart = s.value("prefs/smoothingStart", false).toBool();
        if (m_prefSmoothingStart) oma_brush_set_smoothing(1, brushSmoothingQuality(), brushSmoothingFactor());
    }
    bool gradientLibrary() const { return oma_gradient_get_library() != 0; }
    void setGradientLibrary(bool on) { oma_gradient_set_library(on ? 1 : 0); emit brushChanged(); }
    int bucketFillMode() const { return oma_bucket_get_fill_mode(); }
    void setBucketFillMode(int m) { oma_bucket_set_fill_mode(m); emit brushChanged(); }

    bool penActive() const { return oma_pen_active() != 0; }
    int shapeKind() const { return m_shapeKind; }
    void setShapeKind(int k) { k = qBound(0, k, 6); if (k == m_shapeKind) return; m_shapeKind = k; emit shapeChanged(); }
    void setShapeLibrary(ShapeLibrary *library) { m_shapes=library; }
    double shapeCornerRadius() const { return m_shapeCornerRadius; }
    void setShapeCornerRadius(double px) { px = qBound(0.0, px, 1000.0); if (qFuzzyCompare(px + 1, m_shapeCornerRadius + 1)) return; m_shapeCornerRadius = px; oma_shape_set_corner_radius(px); emit shapeChanged(); }
    int shapeSides() const { return m_shapeSides; }
    void setShapeSides(int n) { n = qBound(3, n, 64); if (n == m_shapeSides) return; m_shapeSides = n; oma_shape_set_sides(n); emit shapeChanged(); }
    double shapeStarInner() const { return m_shapeStarInner; }
    void setShapeStarInner(double r) { r = qBound(0.05, r, 0.95); if (qFuzzyCompare(r, m_shapeStarInner)) return; m_shapeStarInner = r; oma_shape_set_star_inner(r); emit shapeChanged(); }
    double shapeLineWeight() const { return m_shapeLineWeight; }
    void setShapeLineWeight(double px) { px = qBound(0.5, px, 500.0); if (qFuzzyCompare(px, m_shapeLineWeight)) return; m_shapeLineWeight = px; emit shapeChanged(); }
    // a finished Line drag (image-space start and end) → one new shape layer
    Q_INVOKABLE int shapeAddLine(double x0, double y0, double x1, double y1) {
        const int id = oma_shape_new_line(x0, y0, x1, y1, m_shapeLineWeight,
                                          m_shapeFill ? 1 : 0, m_shapeStroke ? 1 : 0, m_shapeStrokeWidth);
        if (id >= 0) emit docsChanged();
        return id;
    }
    bool snap() const { return oma_snap_get() != 0; }
    void setSnap(bool on) { if (on == snap()) return; oma_snap_set(on ? 1 : 0); emit snapChanged(); }
    bool snapGuides() const { return m_snapGuides; }
    bool snapGrid()   const { return m_snapGrid; }
    bool snapCanvas() const { return m_snapCanvas; }
    bool snapLayers() const { return m_snapLayers; }
    bool snapPaths()  const { return m_snapPaths; }
    void setSnapPaths(bool on)  { if (on == m_snapPaths) return;  m_snapPaths = on;  pushSnapTargets(); }
    // grid subdivisions: a preference (Settings), drawn as minor lines
    // and snapped to; the image's grid keeps the major spacing
    int gridSubdivisions() const { return oma_grid_get_subdiv(); }
    void setGridSubdivisions(int n) {
        n = qBound(1, n, 64);
        if (n == oma_grid_get_subdiv()) return;
        oma_grid_set_subdiv(n);
        emit gridChanged();
    }
    void setSnapGuides(bool on) { if (on == m_snapGuides) return; m_snapGuides = on; pushSnapTargets(); }
    void setSnapGrid(bool on)   { if (on == m_snapGrid) return;   m_snapGrid = on;   pushSnapTargets(); }
    void setSnapCanvas(bool on) { if (on == m_snapCanvas) return; m_snapCanvas = on; pushSnapTargets(); }
    void setSnapLayers(bool on) { if (on == m_snapLayers) return; m_snapLayers = on; pushSnapTargets(); }
    void pushSnapTargets() { oma_snap_set_targets(m_snapGuides, m_snapGrid, m_snapCanvas, m_snapLayers, m_snapPaths); emit snapChanged(); }
    double gridSpacingX() const { double xs = 0, ys = 0, xo = 0, yo = 0; oma_grid_get(&xs, &ys, &xo, &yo); return xs; }
    double gridSpacingY() const { double xs = 0, ys = 0, xo = 0, yo = 0; oma_grid_get(&xs, &ys, &xo, &yo); return ys; }
    double gridOffsetX()  const { double xs = 0, ys = 0, xo = 0, yo = 0; oma_grid_get(&xs, &ys, &xo, &yo); return xo; }
    double gridOffsetY()  const { double xs = 0, ys = 0, xo = 0, yo = 0; oma_grid_get(&xs, &ys, &xo, &yo); return yo; }
    void setGridSpacingX(double v) { setGrid(v, gridSpacingY(), gridOffsetX(), gridOffsetY()); }
    void setGridSpacingY(double v) { setGrid(gridSpacingX(), v, gridOffsetX(), gridOffsetY()); }
    void setGridOffsetX(double v)  { setGrid(gridSpacingX(), gridSpacingY(), v, gridOffsetY()); }
    void setGridOffsetY(double v)  { setGrid(gridSpacingX(), gridSpacingY(), gridOffsetX(), v); }
    Q_INVOKABLE void setGrid(double xs, double ys, double xo, double yo) {
        if (oma_grid_set(xs, ys, xo, yo) == 0) emit gridChanged();
    }
    bool shapeFill() const { return m_shapeFill; }
    void setShapeFill(bool on) { if (on == m_shapeFill) return; m_shapeFill = on; emit shapeChanged(); }
    bool shapeStroke() const { return m_shapeStroke; }
    void setShapeStroke(bool on) { if (on == m_shapeStroke) return; m_shapeStroke = on; emit shapeChanged(); }
    double shapeStrokeWidth() const { return m_shapeStrokeWidth; }
    void setShapeStrokeWidth(double px) { px = qBound(0.5, px, 500.0); if (qFuzzyCompare(px, m_shapeStrokeWidth)) return; m_shapeStrokeWidth = px; emit shapeChanged(); }
    // the marquee as a shape layer (rectangle, or traced), dressed like
    // the shape tool would dress a drag
    Q_INVOKABLE int shapeFromSelection() {
        if (!hasSelection()) { emit message(1, QStringLiteral("shape"), tr("Nothing is selected")); return -1; }
        const int id = oma_shape_from_selection(m_shapeFill ? 1 : 0, m_shapeStroke ? 1 : 0, m_shapeStrokeWidth);
        if (id >= 0) emit docsChanged();
        return id;
    }
    // a finished shape drag (image-space box) → one new shape layer
    Q_INVOKABLE int shapeAdd(double x, double y, double w, double h) {
        const int id = m_shapeKind==6 && m_shapes ? m_shapes->place(x,y,w,h,m_shapeFill,m_shapeStroke,m_shapeStrokeWidth) : oma_shape_new(m_shapeKind, x, y, w, h,
                                     m_shapeFill ? 1 : 0, m_shapeStroke ? 1 : 0,
                                     m_shapeStrokeWidth);
        if (id >= 0) emit docsChanged();
        else if(m_shapeKind==6 && m_shapes)emit message(1,QStringLiteral("shape"),m_shapes->error().isEmpty() ? tr("Could not place the custom shape.") : m_shapes->error());
        return id;
    }

    // Text tool: the options-bar field edits the selected text layer
    // live; on empty canvas a click creates a layer from the field.
    Typography *typography=nullptr;
    Actions *actions=nullptr;
    int actionAdjustmentLayer=-1;
    QString textString() const { return m_textString; }
    void setTextString(const QString &s) {
        if (m_textString == s) return;
        const int id = oma_layer_selected_id();
        if(typography && typography->setText(s)) {m_textString=QString::fromUtf8(oma_text_get(id));emit textChanged();return;}
        m_textString = s;
        if (qEnvironmentVariableIsSet("OMA_DEBUG_INPUT"))
            fprintf(stderr, "[text] field edit -> layer %d (text=%d)\n",
                    id, id >= 0 ? oma_text_is(id) : 0);
        if (id >= 0 && oma_text_is(id))
            oma_text_set_string(id, s.toUtf8().constData());
        emit textChanged();
    }
    double textSize() const { return typography && typography->available()?typography->style()["size"].toDouble():oma_text_get_size(oma_layer_selected_id()); }
    void recordBasicText(const QString &key,const QVariant &value) {
        if(actions && actions->recording() && oma_text_is(oma_layer_selected_id()))
            actions->record({{"op","text-format"},{"values",QVariantMap{{key,value}}},{"start",-1},{"end",-1}});
    }
    void setTextSize(double px) {
        if(typography && typography->applyBasic("size",px)){oma_text_set_size(-1,px);emit textChanged();return;}
        if(!oma_text_set_size(oma_layer_selected_id(), px))recordBasicText("size",oma_text_get_size(oma_layer_selected_id()));
        emit textChanged();
    }
    bool textLayerSelected() const { return oma_text_is(oma_layer_selected_id()); }
    bool textEditing() const { return m_textEditing; }
    bool textUsesNative() const { return m_textEditing && (*oma_text_markup(m_textEditId) || oma_layer_is_clipping_base(m_textEditId) || oma_layer_is_clipped(m_textEditId)); }
    void setTextColor(const QColor &color) {
        if(!color.isValid())return;
        if(typography && typography->applyBasic("color",color)){emit textChanged();return;}
        if(oma_text_is(oma_layer_selected_id())){if(!oma_text_set_color(oma_layer_selected_id(),color.redF(),color.greenF(),color.blueF(),color.alphaF()))recordBasicText("color",color.name(QColor::HexArgb));}
        else setBrushColor(color);
        emit textChanged();
    }
    QColor textColor() const {
        if(typography && typography->available())return typography->style()["color"].value<QColor>();
        double r, g, b, a;
        if (oma_text_get_color(oma_layer_selected_id(), &r, &g, &b, &a) == 0) return QColor::fromRgbF(r, g, b, a);
        return brushColor();
    }
    // the selected text layer's box in image px (empty when none)
    Q_INVOKABLE QRectF textLayerRect() const {
        const int id = oma_layer_selected_id();
        if (id < 0 || !oma_text_is(id)) return QRectF();
        int x = 0, y = 0, w = 0, h = 0;
        oma_layer_get_offset(id, &x, &y);
        oma_layer_get_size(id, &w, &h);
        return QRectF(x, y, w, h);
    }
    // the panel selected another layer under an open edit: commit it
    Q_INVOKABLE void textEditCheck() {
        if (m_textEditing && (oma_layer_selected_id() != m_textEditId || !oma_text_is(m_textEditId) ||
            oma_layer_mask_get_edit(m_textEditId) || oma_layer_filter_mask_edit_active())) endTextEdit();
    }
    Q_INVOKABLE void textClickAt(double x, double y, double pad) {
        const int picked = oma_text_pick(x, y, pad);
        if (qEnvironmentVariableIsSet("OMA_DEBUG_INPUT"))
            fprintf(stderr, "[text] click %.1f,%.1f pad=%.1f picked=%d editing=%d\n",
                    x, y, pad, picked, m_textEditing ? 1 : 0);
        if (picked >= 0) {
            if (m_textEditing && m_textEditId != picked) endTextEdit();
            oma_layer_select(picked);
            const char *s = oma_text_get(picked);
            m_textString = QString::fromUtf8(s ? s : "");
        } else if (m_textEditing) {
            // PSD-feel: clicking off an active edit COMMITS it;
            // it takes a second deliberate click to start new text.
            endTextEdit();
            emit textEditDone();
            return;
        } else {
            const QString s = m_textString.trimmed().isEmpty()
                              ? QStringLiteral("Text") : m_textString;
            if (oma_text_edit_add(x, y, 0, 0, s.toUtf8().constData()) < 0) return;
            m_textString = s;
        }
        beginTextEdit(oma_layer_selected_id());
        emit textChanged();
        emit textEditStarted();   // the canvas editor takes focus
        if (qEnvironmentVariableIsSet("OMA_DEBUG_INPUT"))
            QTimer::singleShot(0, [] {
                QQuickWindow *w =
                    qobject_cast<QQuickWindow *>(QGuiApplication::focusWindow());
                QQuickItem *f = w ? w->activeFocusItem() : nullptr;
                fprintf(stderr, "[text] post-click focus: %s\n",
                        f ? f->metaObject()->className() : "(none)");
            });
    }
    Q_INVOKABLE void textEditFinished() { endTextEdit(); }
    Q_INVOKABLE void textEditCancelled() { endTextEdit(true); }
    QString textEditEpoch() const {return QString::number(m_textEditEpoch);}
    // These hooks bind editor controls to matching native document snapshots.
#include "textrecovery.inc"
    QString textFont() const {
        if(typography && typography->available())return typography->style()["font"].toString();
        return QString::fromUtf8(oma_text_get_font(oma_layer_selected_id()));
    }
    void setTextFont(const QString &name) {
        if (name.isEmpty()) return;
        if(typography && typography->applyBasic("font",name)){oma_text_set_font(-1,name.toUtf8().constData());emit textChanged();return;}
        if(!oma_text_set_font(oma_layer_selected_id(), name.toUtf8().constData()))recordBasicText("font",name);
        emit textChanged();
    }
    // Live filters: one DrawableFilter session (Image > Adjustments,
    // Filter menu). begin() previews on the projection and opens the
    // generic dialog; the dialog's rows come from filterProps.
    bool filterActive() const { return oma_filter_active(); }
    QString filterTitle() const { return m_filterTitle; }
    QVariantList filterProps() const {
        QVariantList out;
        const int n = oma_filter_prop_count();
        for (int i = 0; i < n; i++) {
            const char *name, *label; int type, nChoices;
            double min, max, value;
            if (oma_filter_prop_info(i, &name, &label, &type, &min, &max,
                                     &value, &nChoices) != 0) continue;
            if (type < 0) continue;   // strings, objects: no row
            QVariantMap row;
            row["index"] = i;
            row["name"] = QString::fromUtf8(name);
            row["label"] = QString::fromUtf8(label);
            row["type"] = type;
            row["min"] = min; row["max"] = max; row["value"] = value;
            int codeMin=0, codeMax=0, codeDivisor=1;
            const bool codeGrid=oma_filter_prop_code_grid(i,&codeMin,&codeMax,&codeDivisor)==0;
            row["codeGrid"]=codeGrid; row["codeMin"]=codeMin;
            row["codeMax"]=codeMax; row["codeDivisor"]=codeDivisor;
            if (type == 4) row["color"] = filterColor(i);
            QStringList choices;
            for (int k = 0; k < nChoices; k++)
                choices << QString::fromUtf8(oma_filter_prop_choice(i, k));
            row["choices"] = choices;
            out << row;
        }
        return out;
    }
    Q_INVOKABLE bool filterBegin(const QString &op, const QString &title) {
        if (rejectUnsupportedEffect(op, title)) return false;
        endTextEdit();
        const int said = m_engineMessages;
        const int rc = oma_filter_begin(op.toUtf8().constData(), title.toUtf8().constData());
        if (rc != 0) {
            // The engine has already said why (a Smart Object, a fill layer): keep its reason.
            if (m_engineMessages != said) return false;
            emit message(1, QStringLiteral("filter"),
                         rc == 2 ? tr("%1 is not available in this engine").arg(title)
                                 : QStringLiteral("Select a layer first"));
            return false;
        }
        m_filterTitle = title;
        emit filterChanged();
        emit filterBlendChanged();
        emit filterOpened();
        return true;
    }
    bool filterSmartRequested() const { return m_filterSmartRequested; }
    int m_engineMessages = 0;  // engine messages so far, so a refusal's own reason is not overwritten
    QVariantList samplePoints() const { return m_samplePoints; }
    Q_INVOKABLE void addSamplePoint(int x, int y) {
        if (!hasImage() || x < 0 || y < 0 || x >= oma_doc_width() || y >= oma_doc_height()) return;
        if (m_samplePoints.size() >= 4) m_samplePoints.removeFirst();
        m_samplePoints << QVariantMap{{"x", x}, {"y", y}};
        emit samplePointsChanged();
    }
    Q_INVOKABLE void clearSamplePoints() { m_samplePoints.clear(); emit samplePointsChanged(); }
    // The colour at a pixel of the shown image, 0..1 and as hex
    Q_INVOKABLE QVariantMap colourAt(int x, int y) const {
        double r = 0, g = 0, b = 0, a = 0;
        if (!hasImage() || x < 0 || y < 0 || x >= oma_doc_width() || y >= oma_doc_height() || oma_doc_pick_color(x, y, &r, &g, &b, &a) != 0) return {};
        const QColor c = QColor::fromRgbF(qBound(0.0, r, 1.0), qBound(0.0, g, 1.0), qBound(0.0, b, 1.0));
        return {{"r", r}, {"g", g}, {"b", b}, {"a", a}, {"hex", c.name(QColor::HexRgb).toUpper()}};
    }
    // Document facts for the Information panel; nothing here is guessed
    Q_INVOKABLE QVariantMap docInfo() const {
        if (!hasImage()) return {};
        int sx = 0, sy = 0, sw = 0, sh = 0;
        const bool selected = oma_sel_bounds(&sx, &sy, &sw, &sh) == 1;
        return {{"width", oma_doc_width()}, {"height", oma_doc_height()}, {"resolution", docResolution()},
                {"precision", QString::fromUtf8(oma_doc_precision_name())}, {"profile", QString::fromUtf8(oma_doc_profile_name())},
                {"layers", oma_layer_top_count()}, {"memory", oma_doc_memsize()},
                {"selection", selected}, {"selX", sx}, {"selY", sy}, {"selW", sw}, {"selH", sh}};
    }
    bool filterSplit() const { return m_filterSplit; }
    bool filterSplitVertical() const { return m_filterSplitVertical; }
    void setFilterSplit(bool on) { m_filterSplit = on; applyFilterSplit(); emit filterSplitChanged(); }
    void setFilterSplitVertical(bool v) { m_filterSplitVertical = v; applyFilterSplit(); emit filterSplitChanged(); }
    void applyFilterSplit() {
        if (!oma_filter_active()) return;
        const int position = m_filterSplitVertical ? oma_doc_width() / 2 : oma_doc_height() / 2;
        oma_filter_set_split(m_filterSplit ? 1 : 0, m_filterSplitVertical ? 1 : 0, position);
    }
    // What a dialog filter was committed with, so it can be repeated or
    // reopened: the reference editor’s Last Filter and a Recent list.
    struct FilterMemo { QString op, title; QVariantMap values, colours; double opacity = 1; int blend = -1; bool smart = false; };
    FilterMemo captureFilterMemo(bool smart) const {
        FilterMemo memo; memo.op = filterOp(); memo.title = m_filterTitle; memo.smart = smart;
        for (int i = 0; i < oma_filter_prop_count(); i++) {
            const char *name, *label; int type, nc; double mn, mx, v;
            if (oma_filter_prop_info(i, &name, &label, &type, &mn, &mx, &v, &nc) != 0 || type < 0) continue;
            if (type == 4) memo.colours[QString::fromUtf8(name)] = filterColor(i);
            else memo.values[QString::fromUtf8(name)] = v;
        }
        memo.opacity = filterOpacity(); memo.blend = filterBlendIndex();
        return memo;
    }
    void applyFilterMemo(const FilterMemo &memo) {
        for (int i = 0; i < oma_filter_prop_count(); i++) {
            const char *name, *label; int type, nc; double mn, mx, v;
            if (oma_filter_prop_info(i, &name, &label, &type, &mn, &mx, &v, &nc) != 0) continue;
            const QString key = QString::fromUtf8(name);
            if (type == 4 && memo.colours.contains(key)) oma_filter_prop_set_color(i, memo.colours[key].value<QColor>().redF(), memo.colours[key].value<QColor>().greenF(), memo.colours[key].value<QColor>().blueF(), memo.colours[key].value<QColor>().alphaF());
            else if (type >= 0 && memo.values.contains(key)) oma_filter_prop_set(i, memo.values[key].toDouble());
        }
        oma_filter_set_opacity(memo.opacity);
        if (memo.blend >= 0) oma_filter_set_blend_index(memo.blend);
    }
    void rememberFilter(const FilterMemo &memo) {
        for (int i = m_recentFilters.size() - 1; i >= 0; i--) if (m_recentFilters[i].op == memo.op) m_recentFilters.removeAt(i);
        m_recentFilters.prepend(memo);
        while (m_recentFilters.size() > 8) m_recentFilters.removeLast();
    }
    QString lastFilterTitle() const { return m_recentFilters.isEmpty() ? QString() : m_recentFilters.first().title; }
    QVariantList recentFilters() const {
        QVariantList out;
        for (const auto &m : m_recentFilters) out << QVariantMap{{"op", m.op}, {"title", m.title}};
        return out;
    }
    // Ctrl+Alt+F: the last dialog filter again, same settings, no dialog
    Q_INVOKABLE bool filterRepeatLast() {
        if (m_recentFilters.isEmpty() || busy() || filterActive()) return false;
        const FilterMemo memo = m_recentFilters.first();
        if (rejectUnsupportedEffect(memo.op, memo.title)) return false;
        if (oma_filter_begin(memo.op.toUtf8().constData(), memo.title.toUtf8().constData()) != 0) return false;
        m_filterTitle = memo.title;
        applyFilterMemo(memo);
        filterCommit(memo.smart);
        return true;
    }
    // A recent filter reopened in its dialog with the settings it had
    Q_INVOKABLE bool filterReopenRecent(int index) {
        if (index < 0 || index >= m_recentFilters.size() || busy() || filterActive()) return false;
        const FilterMemo memo = m_recentFilters[index];
        if (rejectUnsupportedEffect(memo.op, memo.title)) return false;
        if (oma_filter_begin(memo.op.toUtf8().constData(), memo.title.toUtf8().constData()) != 0) return false;
        m_filterTitle = memo.title;
        applyFilterMemo(memo);
        m_filterSmartRequested = memo.smart;
        emit filterChanged(); emit filterBlendChanged(); emit filterOpened();
        return true;
    }
    // Every dialog filter and adjustment the menus offer, for the search
    Q_INVOKABLE QVariantList filterCatalog() const {
        QVariantList out;
        for (const auto &e : filterCatalogTable()) out << QVariantMap{{"op", QString::fromUtf8(e.op)}, {"title", tr(e.title)}, {"group", tr(e.group)}};
        return out;
    }
    // OmaImage offers only effects PSD has: the catalogue above, the
    // one-step commands (Auto Tone/Color, Desaturate, Invert), the reference editor’s
    // own filters (Smart Filters use them) and the engine's earlier forms of
    // the same PSD adjustments, which documents and scripts may name.
    static bool isPsdEffect(const QString &op) {
        static const QSet<QString> commands{"gegl:stretch-contrast","gegl:color-enhance","gimp:desaturate","gegl:invert-gamma",
            "gimp:brightness-contrast","gegl:brightness-contrast","gegl:exposure","gegl:saturation","gimp:hue-saturation","gegl:channel-mixer",
            "gimp:threshold","gimp:posterize","gegl:invert-linear"};
        if (op.startsWith(QStringLiteral("oma:ps-")) || commands.contains(op)) return true;
        for (const auto &e : filterCatalogTable()) if (op == QString::fromUtf8(e.op)) return true;
        return false;
    }
    bool rejectUnsupportedEffect(const QString &op, const QString &title) {
        if (isPsdEffect(op)) return false;
        emit message(1, QStringLiteral("filter"), tr("OmaImage cannot save %1 as an editable PSD effect.").arg(title.isEmpty() ? op : title));
        return true;
    }
    Q_INVOKABLE bool filterBeginByOp(const QString &op) {
        if (op == "gegl:saturation") return filterBeginByOp("oma:vibrance");
        for (const auto &e : filterCatalogTable()) if (op == QString::fromUtf8(e.op)) return filterBegin(op, tr(e.title));
        return false;
    }
    struct FilterCatalogEntry { const char *op, *title, *group; };
    static const QVector<FilterCatalogEntry> &filterCatalogTable() {
        static const QVector<FilterCatalogEntry> table{
        { "oma:ps-brightness-contrast", "Brightness/Contrast", "Adjustments" },
        { "gimp:levels", "Levels", "Adjustments" },
        { "gimp:curves", "Curves", "Adjustments" },
        { "oma:ps-exposure", "Exposure", "Adjustments" },
        { "gegl:shadows-highlights", "Shadows/Highlights", "Adjustments" },
        { "oma:light", "Light", "Adjustments" },
        { "oma:clarity-dehaze", "Clarity / Dehaze", "Adjustments" },
        { "oma:grain", "Grain", "Adjustments" },
        { "oma:vibrance", "Vibrance", "Adjustments" },
        { "oma:ps-hue-saturation", "Hue/Saturation", "Adjustments" },
        { "oma:ps-color-balance", "Color Balance", "Adjustments" },
        { "gegl:mono-mixer", "Black & White", "Adjustments" },
        { "oma:ps-photo-filter", "Photo Filter", "Adjustments" },
        { "oma:ps-channel-mixer", "Channel Mixer", "Adjustments" },
        { "oma:ps-selective-color", "Selective Color", "Adjustments" },
        { "oma:ps-threshold", "Threshold", "Adjustments" },
        { "oma:ps-posterize", "Posterize", "Adjustments" },
        { "gegl:box-blur", "Box Blur", "Blur" },
        { "gegl:gaussian-blur", "Gaussian Blur", "Blur" },
        { "gegl:lens-blur", "Lens Blur", "Blur" },
        { "gegl:motion-blur-linear", "Motion Blur", "Blur" },
        { "gegl:motion-blur-circular", "Radial Blur (Spin)", "Blur" },
        { "gegl:motion-blur-zoom", "Radial Blur (Zoom)", "Blur" },
        { "gegl:bilateral-filter", "Smart Blur", "Blur" },
        { "gegl:gaussian-blur-selective", "Surface Blur", "Blur" },
        { "oma:ps-pinch", "Pinch", "Distort" },
        { "gegl:polar-coordinates", "Polar Coordinates", "Distort" },
        { "gegl:ripple", "Ripple", "Distort" },
        { "gegl:spherize", "Spherize", "Distort" },
        { "gegl:whirl-pinch", "Twirl", "Distort" },
        { "gegl:waves", "Wave", "Distort" },
        { "gegl:noise-rgb", "Add Noise", "Noise" },
        { "oma:ps-dust-scratches", "Dust & Scratches", "Noise" },
        { "gegl:median-blur", "Median", "Noise" },
        { "gegl:noise-reduction", "Reduce Noise", "Noise" },
        { "gegl:newsprint", "Color Halftone", "Pixelate" },
        { "oma:ps-crystallize", "Crystallize", "Pixelate" },
        { "oma:ps-facet", "Facet", "Pixelate" },
        { "gegl:pixelize", "Mosaic", "Pixelate" },
        { "gegl:plasma", "Clouds", "Render" },
        { "gegl:lens-flare", "Lens Flare", "Render" },
        { "gegl:unsharp-mask", "Unsharp Mask", "Sharpen" },
        { "oma:ps-smart-sharpen", "Smart Sharpen", "Sharpen" },
        { "gegl:emboss", "Emboss", "Stylize" },
        { "gegl:edge", "Find Edges", "Stylize" },
        { "gegl:oilify", "Oil Paint", "Stylize" },
        { "gegl:wind", "Wind", "Stylize" },
        { "gegl:deinterlace", "De-Interlace", "Video" },
        { "gegl:high-pass", "High Pass", "Other" },
        { "oma:ps-maximum", "Maximum", "Other" },
        { "oma:ps-minimum", "Minimum", "Other" },
        { "oma:ps-offset", "Offset", "Other" },
        };
        return table;
    }
    // A live filter attached to the selected drawable.
    // True adjustment layers have their own constructor below.
    Q_INVOKABLE bool filterBeginAdjustment(const QString &op, const QString &title) {
        m_filterSmartRequested = true;
        if (filterBegin(op, title)) return true;
        m_filterSmartRequested = false;
        return false;
    }
    Q_INVOKABLE bool adjustmentLayerNew(const QString &op, const QString &title) {
        if (rejectUnsupportedEffect(op, title)) return false;
        // New UI-authored Curves use persistent PSD integer points.
        // Raw C constructors and existing serialized curves retain their route.
        const QString authoredOp = op == QStringLiteral("gimp:curves")
            ? QStringLiteral("oma:ps-curves") : op;
        const int id = oma_adjustment_layer_new(authoredOp.toUtf8().constData(), title.toUtf8().constData());
        if (id < 0) {
            emit message(1, QStringLiteral("layer"), QStringLiteral("Finish the current edit before creating an adjustment layer."));
            return false;
        }
        actionAdjustmentLayer=id;
        emit docsChanged();
        return filterEditExisting(id, 0);
    }
    Q_INVOKABLE bool smartChooseSource(int mode) {
        if(mode<0 || mode>3 || busy() || !hasImage())return false;
        textEditFinished();
        const int layer=oma_layer_selected_id();
        if(mode>=2 && !oma_layer_is_smart(layer))return false;
        if(mode==3 && !*oma_smart_link_path(layer))return false;
        emit smartSourceRequested(mode,oma_docs_id(oma_docs_current()),layer);return true;
    }
    Q_INVOKABLE bool smartConvert() {
        if(busy())return false;
        textEditFinished();
        const bool ok=oma_smart_convert_selected()>=0;refreshDocState();return ok;
    }
    Q_INVOKABLE bool smartApplySource(int mode,int documentId,int layerId,const QUrl &url) {
        if(busy() || documentId!=oma_docs_id(oma_docs_current()) || !url.isLocalFile()) {
            emit message(1,"layer",tr("The target document changed. Choose the source again for the document you want to edit."));return false;
        }
        if(mode<2 && m_rawPlace && m_rawPlace(url))return true;   // a camera RAW is developed first
        const auto path=QFileInfo(url.toLocalFile()).absoluteFilePath().toUtf8();
        const bool ok=mode>=2 ? (mode==2 || (mode==3 && *oma_smart_link_path(layerId))) && oma_smart_replace(layerId,path.constData())==0 :
            (mode==0 || mode==1) && oma_smart_place(path.constData(),mode==1)>=0;
        refreshDocState();
        if(!ok)emit message(1,"layer",tr("The Smart Object source could not be loaded. Your document has been kept."));
        return ok;
    }
    Q_INVOKABLE bool smartEditContents(int id=-1) {
        if(busy())return false;
        textEditFinished();
        if(oma_layer_is_raw(id<0 ? oma_layer_selected_id() : id))return m_rawEdit && m_rawEdit(id<0 ? oma_layer_selected_id() : id);
        const int index=oma_smart_edit_contents(id<0 ? oma_layer_selected_id() : id);
        if(index<0) {emit message(1,"layer",tr("The contents could not be opened. Finish the current edit and check that a linked source is available."));return false;}
        selectDoc(index);return true;
    }
    Q_INVOKABLE bool smartRefresh() {
        if(busy())return false;
        const bool ok=!oma_smart_refresh(oma_layer_selected_id());refreshDocState();
        if(!ok)emit message(1,"layer",tr("The linked source could not be updated. Its cached artwork has been kept."));
        return ok;
    }
    Q_INVOKABLE bool smartRefreshAll() {
        if(busy())return false;
        const bool ok=!oma_smart_refresh_all();refreshDocState();
        if(!ok)emit message(1,"layer",tr("Some linked sources could not be updated. Their cached artwork has been kept."));
        return ok;
    }
    void smartPollLinks(bool update) {
        // An open editor holds the document's state: the update waits until it is applied or cancelled.
        if(busy() || progressActive() || m_textEditing || filterActive() || oma_style_active() || oma_ts_edit_pending())return;
        if(oma_smart_poll_links(update))refreshDocState();
    }
    Q_INVOKABLE bool smartEmbed() {
        if(busy())return false;
        const bool ok=!oma_smart_embed(oma_layer_selected_id());refreshDocState();return ok;
    }
    Q_INVOKABLE bool smartRasterize() {
        if(busy())return false;
        const bool ok=oma_smart_rasterize(oma_layer_selected_id())>=0;refreshDocState();return ok;
    }
    Q_INVOKABLE bool smartNewCopy() {
        if(busy())return false;
        const bool ok=oma_smart_new_copy(oma_layer_selected_id())>=0;refreshDocState();return ok;
    }
    Q_INVOKABLE void filterSet(int i, double v) {
        oma_filter_prop_set(i, v);
        notifyFilterValue(i, v);
    }
    Q_INVOKABLE void filterSliderMoved(int i, double v) {
        uint64_t ticket = 0;
        if (oma_filter_prop_set_live(i, v, &ticket)) return;
        if (ticket)
            QTimer::singleShot(0, this, [ticket] { oma_filter_preview_flush(ticket); });
        notifyFilterValue(i, v);
    }
    void notifyFilterValue(int i, double v) {
        // not filterChanged (that rebuilds the rows); a per-row nudge so
        // values set from code (presets) show in the dialog
        emit filterValueSet(i, v);
        const char *name, *label; int type, choices; double lo, hi, actual;
        if (!oma_filter_prop_info(i,&name,&label,&type,&lo,&hi,&actual,&choices) &&
            (!strcmp(name,"channel") || !strcmp(name,"trc"))) emit filterChanged();
        emit curveChanged();   // a channel switch shows another curve
    }
    Q_INVOKABLE bool filterSetCode(int i, double code) {
        if (oma_filter_prop_set_code(i,code)) return false;
        const char *name, *label; int type, choices; double lo, hi, actual;
        if (oma_filter_prop_info(i,&name,&label,&type,&lo,&hi,&actual,&choices)) return false;
        emit filterValueSet(i,actual);
        emit curveChanged();
        return true;
    }
    // colour properties (Color to Alpha, Supernova, Checkerboard …)
    Q_INVOKABLE QColor filterColor(int i) const {
        double r = 0, g = 0, b = 0, a = 1;
        if (oma_filter_prop_get_color(i, &r, &g, &b, &a) != 0) return QColor();
        return QColor::fromRgbF(r, g, b, a);
    }
    Q_INVOKABLE void filterSetColor(int i, const QColor &c) {
        if (oma_filter_prop_set_color(i, c.redF(), c.greenF(), c.blueF(), c.alphaF()) == 0)
            emit filterColorSet(i, c);
    }
    Q_INVOKABLE void filterReset() { oma_filter_prop_reset(); emit filterChanged(); emit curveChanged(); emit filterBlendChanged(); }
    // PSD Edit > Fade: re-open the last destructive commit to re-blend
    QString fadeTitle() const { return QString::fromUtf8(oma_fade_title()); }
    bool filterFading() const { return oma_fade_active() != 0; }
    Q_INVOKABLE bool fadeBegin() {
        if (oma_fade_begin() != 0) return false;
        m_filterTitle = tr("Fade %1").arg(QString::fromUtf8(oma_fade_title()));
        emit filterChanged();
        emit filterBlendChanged();
        emit filterOpened();
        return true;
    }
    // nonDestructive = keep it live on the layer (PSD Smart Filter);
    // editing an existing effect always writes back into that effect
    Q_INVOKABLE void filterCommit(bool nonDestructive = false) {
        setFilterPickMode(0);
        QVariantMap recorded;
        if(actions && actions->recording() && oma_filter_active()) {
            const auto memo=captureFilterMemo(nonDestructive);
            QVariantMap colours;for(auto i=memo.colours.begin();i!=memo.colours.end();++i)colours[i.key()]=i.value().value<QColor>().name(QColor::HexArgb);
            const int selected=oma_layer_selected_id();
            const char *target=actionAdjustmentLayer==selected ? "adjustment" : oma_layer_is_smart(selected) ? "layer" : "pixels";
            recorded={{"op","effect"},{"operation",memo.op},{"title",memo.title},{"values",memo.values},{"colours",colours},
                {"opacity",memo.opacity},{"blend",memo.blend},{"target",target}};
            if(usesPsdCurves() || oma_fade_active() || (filterEditing() && actionAdjustmentLayer!=selected))
                recorded={{"op","unsupported-effect"}};
        }
        actionAdjustmentLayer=-1;
        m_filterSmartRequested = false;
        // Point-model replay needs adjustment-target persistence; do not record an incomplete numeric-only memo.
        if (oma_filter_active() && !usesPsdCurves() && !oma_fade_active() && !filterEditing()) rememberFilter(captureFilterMemo(nonDestructive));
        m_filterSplit = false; emit filterSplitChanged();
        const int committed=oma_filter_commit_mode(nonDestructive ? 1 : 0);
        if(!committed && actions && !recorded.isEmpty())actions->record(recorded);
        emit filterChanged(); emit docsChanged();
    }
    bool filterEditing() const { return oma_filter_editing() != 0; }
    bool filterNativePreview() const { return oma_filter_native_preview() != 0; }
    QString filterOp() const { return QString::fromUtf8(oma_filter_op()); }

    // Input histogram for the dialog (Levels / Curves), 256 bins 0..1 on
    // the config's current channel (or the one asked for).
    Q_INVOKABLE QVariantList filterHistogram(int channel = -1) const {
        QVariantList out;
        double bins[256];
        if (oma_filter_histogram(channel, bins, 256) != 0) return out;
        out.reserve(256);
        for (double b : bins) out << b;
        return out;
    }
    int filterChannel() const { return oma_filter_channel(); }
    // The Histogram panel: the document itself, any time. source 0 layer,
    // 1 image; channel as the engine counts them.
    Q_INVOKABLE QVariantList docHistogram(int source, int channel) const {
        QVariantList out;
        double bins[256];
        if (oma_doc_histogram(source, channel, bins, 256) != 0) return out;
        out.reserve(256);
        for (double b : bins) out << b;
        return out;
    }
    Q_INVOKABLE QVariantMap docHistogramStats(int source, int channel) const {
        double mean = 0, dev = 0, median = 0, pixels = 0;
        if (oma_doc_histogram_stats(source, channel, &mean, &dev, &median, &pixels) != 0) return {};
        return {{"mean", mean}, {"stdDev", dev}, {"median", median}, {"pixels", pixels}};
    }
    int filterPickMode() const { return m_filterPickMode; }
    void setFilterPickMode(int m) {
        // Levels: 1 black / 2 grey / 3 white point; Curves: 1 = add a point
        if (m < 0 || m > 3) m = 0;
        if (oma_curve_available() && m > 1) m = 1;
        if (!oma_levels_available() && !oma_curve_available()) m = 0;
        if (m == m_filterPickMode) return;
        m_filterPickMode = m; m_pickIndex = -1;
        emit filterPickModeChanged();
    }
    Q_INVOKABLE void levelsAuto() {
        if (oma_levels_auto() == 0) emit filterChanged();   // rows show the new inputs
    }
    Q_INVOKABLE void curveAuto() {
        if (oma_curve_auto() == 0) emit curveChanged();
    }
    // freehand (pencil) mode of the current channel's curve
    Q_INVOKABLE int curveType() const { return oma_curve_get_type(); }
    Q_INVOKABLE void curveSetType(int freeMode) {
        const bool wasPointModel = curvePointModel();
        if (oma_curve_set_type(freeMode) == 0) {
            if (wasPointModel != curvePointModel()) emit filterChanged();
            emit curveChanged();
        }
    }
    Q_INVOKABLE void curveDraw(double x1, double y1, double x2, double y2) {
        if (oma_curve_draw(x1, y1, x2, y2) == 0) emit curveChanged();
    }
    // the canvas hands an armed eyedropper's click here (image coords)
    Q_INVOKABLE void filterPickAt(int x, int y) {
        if (m_filterPickMode <= 0) return;
        if (oma_curve_available()) {
            const int i = oma_curve_pick(x, y, nullptr);
            if (i >= 0) {
                m_pickIndex = i;   // anchor for the drag that may follow
                double px, py;
                m_pickAnchorY = oma_curve_point_get(i, &px, &py) == 0 ? py : 0;
                emit curveChanged(); emit curvePointPicked(i);
            }
            return;
        }
        if (oma_levels_pick(m_filterPickMode - 1, x, y) == 0) emit filterChanged();
    }
    // Targeted adjustment (Curves): drag on the image after the pick moves
    // that point's output — dy in view px from the press, 256 px = full
    // range (the grid height), up = brighter. Levels picks never drag.
    Q_INVOKABLE void filterPickDrag(double dy) {
        if (m_filterPickMode <= 0 || !oma_curve_available()) return;
        if (m_pickIndex < 0 || m_pickIndex >= oma_curve_point_count()) return;
        double x, y;
        if (oma_curve_point_get(m_pickIndex, &x, &y) != 0) return;
        const double ny = qBound(0.0, m_pickAnchorY - dy / 256.0, 1.0);
        const int result = curvePointModel()
            ? oma_curve_point_set_code(m_pickIndex, x * 255, ny * 255)
            : oma_curve_point_set(m_pickIndex, x, ny);
        if (result == 0) emit curveChanged();
    }
    // Blending options of the live session (PS Fade / Smart Filter blending)
    double filterOpacity() const { return oma_filter_get_opacity(); }
    void setFilterOpacity(double o) { if (oma_filter_set_opacity(o) == 0) emit filterBlendChanged(); }
    int filterBlendIndex() const { return oma_filter_get_blend_index(); }
    void setFilterBlendIndex(int i) { if (oma_filter_set_blend_index(i) == 0) emit filterBlendChanged(); }

    // The live editor handles direct Curves and PSD adjustment layers.
    // A saved pencil map has a graph but no editable point list. The legacy
    // serialized model API is separate from the editor's 0..255 code controls.
    bool curveAvailable() const { return oma_curve_available() != 0; }
    bool usesPsdCurves() const { return curveAvailable() && filterOp() == QStringLiteral("oma:ps-curves"); }
    bool curvePointModel() const { return usesPsdCurves() && curveType() == 0; }
    Q_INVOKABLE int curveAddCode(double x, double y) {
        const int index = oma_curve_point_add_code(x, y);
        if (index >= 0) emit curveChanged();
        return index;
    }
    Q_INVOKABLE bool curveSetCode(int index, double x, double y) {
        if (oma_curve_point_set_code(index, x, y) != 0) return false;
        emit curveChanged(); return true;
    }
    Q_INVOKABLE bool curveSetCodePoints(const QVariantList &points) {
        QVector<double> codes;
        for (const QVariant &value : points) {
            const QPointF point = value.toPointF(); codes << point.x() << point.y();
        }
        if (codes.size() < 4 || oma_curve_set_code_points(codes.constData(), codes.size() / 2) != 0) return false;
        emit curveChanged(); return true;
    }
    Q_INVOKABLE QVariantList curvePoints() const {
        QVariantList out;
        const int n = oma_curve_point_count();
        for (int i = 0; i < n; i++) {
            double x, y; oma_curve_point_get(i, &x, &y);
            out << QPointF(x, y);
        }
        return out;
    }
    Q_INVOKABLE int curveAdd(double x, double y) { const int i = oma_curve_point_add(x, y); emit curveChanged(); return i; }
    Q_INVOKABLE void curveSet(int i, double x, double y) { if (oma_curve_point_set(i, x, y) == 0) emit curveChanged(); }
    Q_INVOKABLE void curveDelete(int i) { if (oma_curve_point_delete(i) == 0) emit curveChanged(); }
    // replace the current channel's curve wholesale (presets)
    Q_INVOKABLE bool curveSetPoints(const QVariantList &pts) {
        QVector<double> xy;
        xy.reserve(pts.size() * 2);
        for (const QVariant &v : pts) {
            const QPointF p = v.toPointF();
            xy << p.x() << p.y();
        }
        if (xy.size() < 4 || oma_curve_set_points(xy.constData(), xy.size() / 2) != 0)
            return false;
        emit curveChanged();
        return true;
    }
    Q_INVOKABLE int curveClosest(double x, double y, double maxDistance) { return oma_curve_point_closest(x, y, maxDistance); }
    Q_INVOKABLE double curveMap(double x) const { return oma_curve_map(x); }
    // Reopen a layer effect in the dialog (double-click in the panel)
    Q_INVOKABLE bool filterEditExisting(int layerId, int index) {
        const int kind = oma_style_kind(layerId, index);
        if (kind >= 0) return styleBegin(kind, layerId, index);   // preserve the clicked fill/style instance
        const QString name = QString::fromUtf8(oma_layer_filter_name(layerId, index));
        const bool preserved = oma_layer_filter_is_preserved(layerId, index);
        if ((preserved ? oma_layer_filter_edit_native(layerId, index) : oma_layer_filter_edit(layerId, index)) != 0) {
            emit message(1, QStringLiteral("filter"), QStringLiteral("Cannot edit that effect"));
            return false;
        }
        m_filterTitle = name;
        emit filterChanged();
        emit filterBlendChanged();
        emit filterOpened();
        return true;
    }
    Q_INVOKABLE void filterCancel() { actionAdjustmentLayer=-1; setFilterPickMode(0); m_filterSmartRequested = false; m_filterSplit = false; emit filterSplitChanged(); oma_filter_cancel(); emit filterChanged(); emit docsChanged(); }
    // Layer Styles: one session per dialog, the bridge keeps the edits in
    // one undo group. kind indexes styleNames (bridge OMA_STYLE_*); props
    // are the op's own names plus "fx-opacity" / "fx-blend".
    bool styleActive() const { return oma_style_active() != 0; }
    // A fill layer's fill open in the dialog (1 Solid Color, 2 Gradient, 3 Pattern); 0 for a style.
    int styleFill() const { return oma_fill_layer_active() ? oma_layer_fill_kind(oma_style_layer()) : 0; }
    Q_INVOKABLE int fillKind(int layerId) const { return oma_layer_fill_kind(layerId); }
    // Double-clicking a fill layer's thumbnail: its fill in the dialog, on the overlay page that
    // draws the same thing. OK keeps the edit as one History step.
    Q_INVOKABLE bool fillBegin(int layerId) {
        const int kind = oma_layer_fill_kind(layerId);
        if (kind <= 0 || oma_fill_layer_begin(layerId) != 0) {
            emit message(1, QStringLiteral("style"), QStringLiteral("This layer has no fill to edit"));
            return false;
        }
        emit styleChanged();
        emit styleOpened(kind == 1 ? OMA_STYLE_COLOR_OVERLAY : kind == 2 ? OMA_STYLE_GRADIENT_OVERLAY : OMA_STYLE_PATTERN_OVERLAY);
        return true;
    }
    QStringList styleNames() const {
        QStringList l;
        for (int k = 0; k < OMA_STYLE_COUNT; k++) l << QString::fromUtf8(oma_style_name(k));
        return l;
    }
    Q_INVOKABLE bool styleBegin(int kind = -1, int layerId = -1, int index = -1) {
        const int lid = layerId >= 0 ? layerId : oma_layer_selected_id();
        if (lid < 0 || (index >= 0 ? oma_style_begin_at(lid, index) : oma_style_begin(lid)) != 0) {
            emit message(1, QStringLiteral("style"), QStringLiteral("Select a layer first"));
            return false;
        }
        emit styleChanged();
        emit styleOpened(kind);
        return true;
    }
    Q_INVOKABLE bool styleEnabled(int kind) const { return oma_style_get_enabled(kind) != 0; }
    Q_INVOKABLE bool styleVisible() const { return oma_style_get_visible() != 0; }
    Q_INVOKABLE bool styleSetVisible(bool visible) {
        if (oma_style_set_visible(visible ? 1 : 0) != 0) return false;
        emit styleChanged(); emit docsChanged();
        return true;
    }
    Q_INVOKABLE bool styleSetEnabled(int kind, bool on) {
        if (oma_style_set_enabled(kind, on ? 1 : 0) != 0) return false;
        emit styleChanged(); emit docsChanged();
        return true;
    }
    Q_INVOKABLE double styleGet(int kind, const QString &prop) const {
        double v = 0; oma_style_get(kind, prop.toUtf8().constData(), &v); return v;
    }
    Q_INVOKABLE bool styleSet(int kind, const QString &prop, double v) {
        return oma_style_set(kind, prop.toUtf8().constData(), v) == 0;
    }
    Q_INVOKABLE bool styleSetOffset(int kind, double angle, double distance) {
        return oma_style_set_offset(kind, angle, distance) == 0;
    }
    Q_INVOKABLE QStringList styleChoices(int kind, const QString &prop) const {
        QStringList l;
        for (int k = 0; ; k++) {
            const char *c = oma_style_choice(kind, prop.toUtf8().constData(), k);
            if (!c) break;
            l << QString::fromUtf8(c);
        }
        return l;
    }
    Q_INVOKABLE QColor styleColor(int kind) const {
        double r = 0, g = 0, b = 0;
        if (oma_style_get_color(kind, &r, &g, &b) != 0) return QColor();
        return QColor::fromRgbF(r, g, b);
    }
    Q_INVOKABLE bool styleSetColor(int kind, const QColor &c) {
        return oma_style_set_color(kind, c.redF(), c.greenF(), c.blueF()) == 0;
    }
    Q_INVOKABLE QColor styleColor2(int kind) const {
        double r = 0, g = 0, b = 0;
        if (oma_style_get_color2(kind, &r, &g, &b) != 0) return QColor();
        return QColor::fromRgbF(r, g, b);
    }
    Q_INVOKABLE bool styleSetColor2(int kind, const QColor &c) {
        return oma_style_set_color2(kind, c.redF(), c.greenF(), c.blueF()) == 0;
    }
    Q_PROPERTY(QStringList gradientPresetNames READ gradientPresetNames CONSTANT)
    QStringList gradientPresetNames() const {
        QStringList l;
        for (int i = 0; i < oma_gradient_preset_count(); i++) l << QString::fromUtf8(oma_gradient_preset_name(i));
        return l;
    }
    Q_INVOKABLE bool styleApplyGradientPreset(int i) {
        if (oma_style_apply_gradient_preset(i) != 0) return false;
        emit styleChanged(); emit docsChanged();
        return true;
    }
    Q_INVOKABLE void styleReset(int kind) { if (oma_style_reset(kind) == 0) emit styleChanged(); }
    Q_INVOKABLE QVariantList blendIfGet(int channel, bool underlying) const {
        int values[4];QVariantList result;
        if(!oma_style_blend_if_get(channel,underlying,values))for(int v:values)result<<v;
        return result;
    }
    Q_INVOKABLE bool blendIfSet(int channel,bool underlying,const QVariantList &values) {
        if(values.size()!=4)return false;
        int ends[4];
        for(int i=0;i<4;i++) {
            bool ok=false;const double v=values[i].toDouble(&ok);
            if(!ok || !std::isfinite(v) || v<0 || v>255 || std::floor(v)!=v)return false;
            ends[i]=int(v);
        }
        return oma_style_blend_if_set(channel,underlying,ends)==0;
    }
    Q_INVOKABLE bool blendIfReset() {return oma_style_blend_if_reset()==0;}
    Q_INVOKABLE void styleEnd(bool commit) { oma_style_end(commit ? 1 : 0); emit styleChanged(); emit docsChanged(); }
    Q_INVOKABLE int  styleKindOf(int layerId, int index) const { return oma_style_kind(layerId, index); }
    Q_INVOKABLE void styleClear(int layerId = -1) {
        const int lid = layerId >= 0 ? layerId : oma_layer_selected_id();
        if (lid >= 0 && oma_style_clear(lid) > 0) emit docsChanged();
    }
    // Copy / Paste Layer Style (paste replaces, one undo step) and the
    // document-wide Global Light (every shadow and bevel, one undo step)
    bool styleCanPaste() const { return oma_style_can_paste() != 0; }
    Q_INVOKABLE int styleCopy(int layerId = -1) {
        const int lid = layerId >= 0 ? layerId : oma_layer_selected_id();
        const int n = lid >= 0 ? oma_style_copy(lid) : 0;
        if (n > 0) emit styleChanged();
        return n;
    }
    Q_INVOKABLE int stylePaste(int layerId = -1) {
        const int lid = layerId >= 0 ? layerId : oma_layer_selected_id();
        const int n = lid >= 0 ? oma_style_paste(lid) : -1;
        if (n >= 0) { emit styleChanged(); emit docsChanged(); }
        return n;
    }
    Q_INVOKABLE double styleGlobalLightAngle() const { double a = 120, alt = 30; oma_style_global_light_get(&a, &alt); return a; }
    Q_INVOKABLE double styleGlobalLightAltitude() const { double a = 120, alt = 30; oma_style_global_light_get(&a, &alt); return alt; }
    Q_INVOKABLE int styleGlobalLight(double angle, double altitude) {
        const int n = oma_style_global_light_set(angle, altitude);
        if (n > 0) emit docsChanged();
        return n;
    }
    // Built-in style presets: a menu of ready-made looks (paste-style replace)
    Q_PROPERTY(QStringList stylePresetNames READ stylePresetNames CONSTANT)
    QStringList stylePresetNames() const {
        QStringList l;
        for (int i = 0; i < oma_style_preset_count(); i++) l << QString::fromUtf8(oma_style_preset_name(i));
        return l;
    }
    Q_INVOKABLE int styleApplyPreset(int preset, int layerId = -1) {
        const int lid = layerId >= 0 ? layerId : oma_layer_selected_id();
        const int n = lid >= 0 ? oma_style_apply_preset(lid, preset) : -1;
        if (n >= 0) { emit styleChanged(); emit docsChanged(); }
        else emit message(1, QStringLiteral("style"), QStringLiteral("Select a layer first"));
        return n;
    }
    // Pattern Overlay: the legacy pattern list, and the chosen pattern per effect
    Q_PROPERTY(QStringList patternNames READ patternNames CONSTANT)
    QStringList patternNames() const {
        QStringList l;
        for (int i = 0; i < oma_pattern_count(); i++) l << QString::fromUtf8(oma_pattern_name(i));
        return l;
    }
    Q_INVOKABLE int styleGetPattern(int kind) const { return oma_style_get_pattern(kind); }
    Q_INVOKABLE bool styleSetPattern(int kind, int index) {
        if (oma_style_set_pattern(kind, index) != 0) return false;
        emit styleChanged(); emit docsChanged();
        return true;
    }
    // User-saved style presets (persisted to disk)
    Q_PROPERTY(QStringList userStylePresetNames READ userStylePresetNames NOTIFY userPresetsChanged)
    QStringList userStylePresetNames() const {
        QStringList l;
        for (int i = 0; i < oma_user_preset_count(); i++) l << QString::fromUtf8(oma_user_preset_name(i));
        return l;
    }
    Q_INVOKABLE int styleSaveUserPreset(const QString &name, int layerId = -1) {
        const int lid = layerId >= 0 ? layerId : oma_layer_selected_id();
        const int n = lid >= 0 ? oma_style_save_preset(lid, name.toUtf8().constData()) : -1;
        if (n > 0) { emit userPresetsChanged(); emit message(0, QStringLiteral("style"), QStringLiteral("Saved style preset")); }
        else emit message(1, QStringLiteral("style"), QStringLiteral("No layer styles to save"));
        return n;
    }
    Q_INVOKABLE int styleApplyUserPreset(int i, int layerId = -1) {
        const int lid = layerId >= 0 ? layerId : oma_layer_selected_id();
        const int n = lid >= 0 ? oma_style_apply_user_preset(lid, i) : -1;
        if (n >= 0) { emit styleChanged(); emit docsChanged(); }
        return n;
    }
    Q_INVOKABLE void styleDeleteUserPreset(int i) {
        if (oma_style_delete_user_preset(i) == 0) emit userPresetsChanged();
    }
    Q_INVOKABLE void filterApplyNow(const QString &op, const QString &title) {
        if (rejectUnsupportedEffect(op, title)) return;
        const int said = m_engineMessages;
        if (oma_filter_apply_now(op.toUtf8().constData(), title.toUtf8().constData()) != 0 && m_engineMessages == said)
            emit message(1, QStringLiteral("filter"), QStringLiteral("Select a layer first"));
        emit docsChanged();
    }
    Q_INVOKABLE void autoContrast() { oma_auto_contrast(); emit docsChanged(); }
    // Equalize is not a generic filter: see oma_equalize in the bridge.
    Q_INVOKABLE void equalize() {
        switch (oma_equalize()) {
        case 0: break;
        case 2: emit message(1, QStringLiteral("filter"),
                             tr("Rasterize this layer before using Equalize.")); break;
        default: emit message(1, QStringLiteral("filter"),
                              QStringLiteral("Select a layer first")); break;
        }
        emit docsChanged();
    }
    // a status-bar message from QML (severity 0 info, 1 warning); %1 = arg
    Q_INVOKABLE void notify(int severity, const QString &text, const QString &arg = QString()) {
        emit message(severity, QStringLiteral("ui"), arg.isEmpty() ? text : text.arg(arg));
    }
    Q_INVOKABLE void imageRotate(int quarterTurnsCw) {
        endTextEdit();
        if(!oma_image_rotate(quarterTurnsCw) && actions)actions->record({{"op","rotate"},{"turns",quarterTurnsCw}});
        emit docsChanged();
    }
    Q_INVOKABLE void imageFlip(bool vertical) {
        endTextEdit();
        if(!oma_image_flip(vertical ? 1 : 0) && actions)actions->record({{"op",vertical?"flip-vertical":"flip-horizontal"}});
        emit docsChanged();
    }
    // Measure ▸ Straighten Layer: turn the selected layer by the canvas's
    // straightenAngle (clockwise degrees); one undo step
    Q_INVOKABLE bool straightenLayer(double degrees) {
        if (oma_layer_rotate(oma_layer_selected_id(), degrees) != 0) return false;
        emit docsChanged();
        return true;
    }

    // Image Size / Canvas Size (the dialogs live in QML; these are the
    // engine ops behind OK). Sizes cross as pixels, interpolation as
    // InterpolationType, fill as FillType or -1 = transparent.
    int docWidth() const { return oma_doc_width(); }
    int docHeight() const { return oma_doc_height(); }
    double docResolution() const {
        double x = 72, y = 72;
        oma_image_get_resolution(&x, &y);
        return x;
    }
    Q_INVOKABLE bool imageScale(int w, int h, int interpolation, double resolution) {
        endTextEdit();
        if (oma_image_scale(w, h, interpolation, resolution) != 0) {
            emit message(1, QStringLiteral("image"), QStringLiteral("Invalid image size"));
            return false;
        }
        if(actions)actions->record({{"op","scale"},{"width",w},{"height",h},{"method",interpolation},{"resolution",resolution}});
        emit docsChanged();
        return true;
    }
    Q_INVOKABLE bool canvasResize(int w, int h, int offsetX, int offsetY, int fill) {
        endTextEdit();
        if (oma_image_resize(w, h, offsetX, offsetY, fill) != 0) {
            emit message(1, QStringLiteral("image"), QStringLiteral("Invalid canvas size"));
            return false;
        }
        emit docsChanged();
        return true;
    }
    Q_INVOKABLE void setDocResolution(double ppi) {
        endTextEdit();
        if (oma_image_set_resolution(ppi, ppi) != 0) {
            emit message(1, QStringLiteral("image"), QStringLiteral("Cannot preserve text at this resolution. The document has not changed."));
            return;
        }
        emit textChanged();
        emit docsChanged();
    }
    // Named dialogs opened from code:
    // "image-size" | "canvas-size" | "new-guide" | "grid". Main.qml routes the name.
    Q_INVOKABLE void requestDialog(const QString &name) { emit dialogRequested(name); }
private:
    QString m_prefDensity = QStringLiteral("compact");
    int m_shortcutsRevision = 0;
    bool m_prefSmoothingStart = false;
    int m_prefCheckerSize = 0, m_prefCheckerTone = 0, m_prefRulerUnit = 0;
    bool m_prefsLoading = false;
    void prefStore(const char *key, const QVariant &v) {
        if (m_prefsLoading) return;
        QSettings s; s.setValue(QStringLiteral("prefs/") + QLatin1String(key), v);
        emit prefsChanged();
    }
    // Image server settings live under assist/server (the bridge reads the
    // same keys when it prepares a job).
    QString serverSetting(const char *key, const QString &fallback = QString()) const {
        return QSettings().value(QStringLiteral("assist/server/") + QLatin1String(key), fallback).toString();
    }
    void serverStore(const char *key, const QString &value) {
        if (m_prefsLoading) return;
        QSettings().setValue(QStringLiteral("assist/server/") + QLatin1String(key), value);
        emit prefsChanged();
    }
    QString serverUrl() const { return serverSetting("url"); }
    void setServerUrl(const QString &v) { serverStore("url", v.trimmed()); }
    QString serverToken() const { return serverSetting("token"); }
    void setServerToken(const QString &v) { serverStore("token", v.trimmed()); }
    bool serverLocal() const { return QSettings().value("assist/server/local", false).toBool(); }
    void setServerLocal(bool v) {
        if (m_prefsLoading) return;
        QSettings().setValue("assist/server/local", v);
        emit prefsChanged();
    }
    QString serverCommand() const { return serverSetting("command"); }
    void setServerCommand(const QString &v) { serverStore("command", v.trimmed()); }
    QString serverModels() const { return serverSetting("models"); }
    void setServerModels(const QString &v) { serverStore("models", v.trimmed()); }
public:

    // Paragraph + spacing (engine enum order for justify: 0 left,
    // 1 right, 2 centre, 3 fill — the options bar maps its PS order).
    int textJustify() const { return oma_text_get_justify(oma_layer_selected_id()); }
    void setTextJustify(int j) {
        oma_text_set_justify(oma_layer_selected_id(), j);
        emit textChanged();
    }
    double textLetterSpacing() const {
        if(typography && typography->available())return typography->style()["tracking"].toDouble();
        return oma_text_get_letter_spacing(oma_layer_selected_id());
    }
    void setTextLetterSpacing(double px) {
        if(typography && typography->applyBasic("tracking",px)){oma_text_set_letter_spacing(-1,px);emit textChanged();return;}
        if(!oma_text_set_letter_spacing(oma_layer_selected_id(), px))recordBasicText("tracking",px);
        emit textChanged();
    }
    double textLineSpacing() const {
        return oma_text_get_line_spacing(oma_layer_selected_id());
    }
    void setTextLineSpacing(double px) {
        oma_text_set_line_spacing(oma_layer_selected_id(), px);
        emit textChanged();
    }
    // Text box (the reference editor’s paragraph text): a Type DRAG creates a fixed
    // w x h box the lines wrap in; a click makes point text. On a
    // selected text layer the mode and size are live and undoable.
    bool textBoxFixed() const {
        int mode = 0;
        return oma_text_get_box(oma_layer_selected_id(), &mode, nullptr, nullptr) == 0 && mode == 1;
    }
    double textBoxWidth() const {
        double w = 0; oma_text_get_box(oma_layer_selected_id(), nullptr, &w, nullptr); return w;
    }
    double textBoxHeight() const {
        double h = 0; oma_text_get_box(oma_layer_selected_id(), nullptr, nullptr, &h); return h;
    }
    void setTextBoxFixed(bool fixed) {
        const int id = oma_layer_selected_id();
        if (!oma_text_is(id) || fixed == textBoxFixed()) return;
        if (fixed) {   // start the box at the layer's current extent
            int w = 0, h = 0; oma_layer_get_size(id, &w, &h);
            oma_text_set_box(id, 1, qMax(1, w), qMax(1, h));
        } else {
            oma_text_set_box(id, 0, 0, 0);
        }
        emit textChanged();
    }
    void setTextBoxWidth(double w) {
        const int id = oma_layer_selected_id();
        if (!oma_text_is(id) || w < 1) return;
        oma_text_set_box(id, 1, w, qMax(1.0, textBoxHeight()));
        emit textChanged();
    }
    void setTextBoxHeight(double h) {
        const int id = oma_layer_selected_id();
        if (!oma_text_is(id) || h < 1) return;
        oma_text_set_box(id, 1, qMax(1.0, textBoxWidth()), h);
        emit textChanged();
    }
    // a finished Type drag (image-space box): new fixed-box text layer,
    // then straight into the on-canvas editor like a click
    Q_INVOKABLE void textBoxAt(double x, double y, double w, double h) {
        if (w < 1 || h < 1) return;
        if (m_textEditing) endTextEdit();
        const QString s = m_textString.trimmed().isEmpty()
                          ? QStringLiteral("Text") : m_textString;
        if (oma_text_edit_add(x, y, w, h, s.toUtf8().constData()) < 0) return;
        m_textString = s;
        beginTextEdit(oma_layer_selected_id());
        emit textChanged();
        emit textEditStarted();
    }
    // the on-canvas handles: move + resize the box as one undo step
    Q_INVOKABLE void textBoxRect(double x, double y, double w, double h) {
        const int id = oma_layer_selected_id();
        if (!oma_text_is(id) || w < 1 || h < 1) return;
        if (oma_text_set_box_rect(id, x, y, w, h) != 0) return;
        emit textChanged();
        emit docsChanged();
    }
    // Leading for the on-canvas editor: Pango adds line-spacing px
    // BETWEEN lines; a LineDistanceHeight block format is the same
    // thing per block, so the overlay's lines land where the engine
    // renders them. Idempotent (a no-op set would re-fire textChanged).
    Q_INVOKABLE void textOverlayLeading(QObject *docObj, double px) {
        auto *qd = qobject_cast<QQuickTextDocument *>(docObj);
        QTextDocument *doc = qd ? qd->textDocument() : nullptr;
        if (!doc) return;
        const int type = px != 0.0 ? QTextBlockFormat::LineDistanceHeight
                                   : QTextBlockFormat::SingleHeight;
        for (QTextBlock b = doc->begin(); b.isValid(); b = b.next()) {
            QTextBlockFormat f = b.blockFormat();
            if (f.lineHeightType() == type &&
                (type == QTextBlockFormat::SingleHeight || qFuzzyCompare(f.lineHeight() + 1.0, px + 1.0)))
                continue;
            f.setLineHeight(type == QTextBlockFormat::SingleHeight ? 0.0 : px, type);
            QTextCursor c(b);
            c.setBlockFormat(f);
        }
    }
    // Sorted font names; first call blocks on the async font load, so
    // QML asks only once the Type tool is in use.
    int shortcutsRevision() const { return m_shortcutsRevision; }
    // IDs are persisted settings keys, including historic key-shaped IDs.
    // Keep them stable when PSD defaults change.
    struct ShortcutEntry { const char *id, *label, *sequence = nullptr; };
    static const QVector<ShortcutEntry> &shortcutDefaults() {
        static const QVector<ShortcutEntry> table{
            { "Ctrl+N", "New Image" },
            { "Ctrl+O", "Open" },
            { "Ctrl+S", "Save" },
            { "save-copy", "Save Copy", "Ctrl+Alt+S" },
            { "revert", "Revert", "F12" },
            { "Ctrl+Z", "Undo" },
            { "Ctrl+X", "Cut" },
            { "Ctrl+C", "Copy" },
            { "Ctrl+V", "Paste" },
            { "Ctrl+K", "Preferences" },
            { "Ctrl+Alt+Shift+K", "Keyboard Shortcuts" },
            { "Ctrl+F", "Repeat Last Filter", "Ctrl+Alt+F" },
            { "Ctrl+Alt+F", "Search Filters", "" },
            { "help-search", "Search Help", "Ctrl+F" },
            { "Ctrl+Y", "Proof Colours" },
            { "Ctrl+Shift+Y", "Gamut Warning" },
            { "Shift+F6", "Feather Selection" },
            { "P", "Pen" },
            { "U", "Shape" },
            { "K", "Ink", "" },
            { "H", "Hand" },
            { "Z", "Zoom" },
            { "Shift+]", "Increase Brush Hardness" },
            { "Shift+[", "Decrease Brush Hardness" },
            { "Shift+Tab", "Hide Panels" },
            { "Shift+F", "Previous Screen Mode" },
            { "Ctrl+Alt+O", "Open as Layers", "" },
            { "Ctrl+Shift+S", "Save As" },
            { "Ctrl+Shift+E", "Export As", "Ctrl+Alt+Shift+W" },
            { "Ctrl+W", "Close" },
            { "close-all", "Close All", "Ctrl+Alt+W" },
            { "close-others", "Close Others", "Ctrl+Alt+P" },
            { "F1", "Help" },
            { "Ctrl+Tab", "Next Document" },
            { "Ctrl+Shift+Tab", "Previous Document" },
            { "Ctrl+Alt+V", "Split View", "" },
            { "Ctrl+Q", "Quit" },
            { "Ctrl+R", "Rulers" },
            { "Ctrl+;", "Show Guides" },
            { "Ctrl+Alt+;", "Lock Guides" },
            { "Ctrl+Shift+;", "Snap" },
            { "Ctrl+'", "Show Grid" },
            { "Ctrl+Alt+]", "15° Clockwise", "" },
            { "Ctrl+Alt+[", "15° Counter Clockwise", "" },
            { "Ctrl+Alt+0", "Reset View", "" },
            { "Ctrl+Alt+M", "Mirror View", "" },
            { "Tab", "Canvas Only" },
            { "F11", "Next Screen Mode", "F" },
            { "Ctrl+Shift+Z", "Redo" },
            { "Ctrl+Shift+N", "New Layer" },
            { "Ctrl+G", "Group Layers" },
            { "Ctrl+Shift+G", "Ungroup Layers" },
            { "Ctrl+Alt+G", "Create / Release Clipping Mask" },
            { "Ctrl+J", "Layer via Copy" },
            { "Ctrl+Shift+J", "Layer via Cut" },
            { "duplicate-layer", "Duplicate Layer", "" },
            { "Ctrl+E", "Merge Down / Layers" },
            { "merge-visible", "Merge Visible", "Ctrl+Shift+E" },
            { "Ctrl+Alt+E", "Stamp Layers" },
            { "Ctrl+Alt+Shift+E", "Stamp Visible" },
            { "Ctrl+Shift+C", "Copy Merged" },
            { "Ctrl+Shift+V", "Paste in Place" },
            { "Ctrl+Shift+D", "Reselect" },
            { "Ctrl+]", "Bring Forward" },
            { "select-layer-above", "Select Layer Above", "Alt+]" },
            { "select-layer-below", "Select Layer Below", "Alt+[" },
            { "extend-layer-above", "Extend Layer Selection Above", "Alt+Shift+]" },
            { "extend-layer-below", "Extend Layer Selection Below", "Alt+Shift+[" },
            { "lock-transparency", "Lock Transparency", "/" },
            { "Ctrl+[", "Send Backward" },
            { "Ctrl+Shift+]", "Bring to Front" },
            { "Ctrl+Shift+[", "Send to Back" },
            { "Ctrl+L", "Levels" },
            { "Ctrl+M", "Curves" },
            { "Ctrl+U", "Hue/Saturation" },
            { "Ctrl+B", "Color Balance" },
            { "Shift+Ctrl+F", "Fade" },
            { "Ctrl+Shift+U", "Desaturate" },
            { "Ctrl+I", "Invert" },
            { "Ctrl+Alt+Shift+L", "Auto Contrast" },
            { "Ctrl+Alt+I", "Image Size" },
            { "Ctrl+Alt+C", "Canvas Size" },
            { "Ctrl+0", "Fit on Screen" },
            { "Ctrl+1", "100%" },
            { "Ctrl++", "Zoom In" },
            { "Ctrl+-", "Zoom Out" },
            { "B", "Brush / Pencil" },
            { "previous-brush", "Previous Brush", "," },
            { "next-brush", "Next Brush", "." },
            { "first-brush", "First Brush", "Shift+," },
            { "last-brush", "Last Brush", "Shift+." },
            { "Shift+B", "Cycle Brush Tools" },
            { "S", "Clone" },
            { "J", "Retouch Tools" },
            { "Shift+J", "Cycle Retouch Tools" },
            { "O", "Dodge / Burn" },
            { "X", "Swap Colours" },
            { "D", "Default Colours" },
            { "E", "Eraser" },
            { "I", "Eyedropper / Ruler" },
            { "G", "Gradient / Bucket" },
            { "Shift+G", "Cycle Fill Tools" },
            { "T", "Text" },
            { "R", "Rotate View" },
            { "Shift+I", "Cycle Sampling Tools" },
            { "V", "Move" },
            { "M", "Marquee" },
            { "Shift+M", "Cycle Marquee Tools" },
            { "Ctrl+D", "Deselect" },
            { "L", "Lasso" },
            { "W", "Selection Tools" },
            { "Shift+W", "Cycle Selection Tools" },
            { "refine-selection", "Select and Mask", "Ctrl+Alt+R" },
            { "Ctrl+A", "Select All" },
            { "Ctrl+Shift+I", "Invert Selection" },
            { "C", "Crop" },
            { "Q", "Edit in Quick Mask Mode" },
            { "Ctrl+T", "Free Transform" },
            { "]", "Increase Brush Size" },
            { "[", "Decrease Brush Size" },
        };
        return table;
    }
    static QString normalizedShortcut(const QString &sequence) {
        return QKeySequence::fromString(sequence,QKeySequence::PortableText).toString(QKeySequence::PortableText);
    }
    static QString defaultShortcut(const QString &id) {
        for(const auto &e:shortcutDefaults())if(id==QLatin1String(e.id))return normalizedShortcut(QString::fromUtf8(e.sequence?e.sequence:e.id));
        return {};
    }
    Q_INVOKABLE QVariantMap constrainPanelGeometry(QVariantMap state) const { return ::constrainPanelGeometry(state); }
    Q_INVOKABLE void placePanelWindow(QQuickWindow *panel,QVariantMap state) {
        if(!panel)return;
        const auto safe=::constrainPanelGeometry(state);
        for(auto *screen:QGuiApplication::screens())if(screen->name()==safe["screen"].toString()) {panel->setScreen(screen);break;}
        panel->setGeometry(safe["x"].toInt(),safe["y"].toInt(),safe["width"].toInt(),safe["height"].toInt());
    }
    Q_INVOKABLE void attachPanelWindow(QQuickWindow *panel,QQuickWindow *owner) { ::attachPanelWindow(panel,owner); }
    Q_INVOKABLE QString shortcutFor(const QString &id) const {
        QSettings settings;
        const QVariant custom=settings.value(QStringLiteral("shortcuts/")+id);
        if(custom.isValid())return normalizedShortcut(custom.toString());
        const QString candidate=defaultShortcut(id);
        // Existing custom assignments win over a newly introduced default.
        // Never silently steal a user's key during an upgrade.
        if(!candidate.isEmpty())for(const auto &e:shortcutDefaults()) {
            if(id==QLatin1String(e.id))continue;
            const QVariant other=settings.value(QStringLiteral("shortcuts/")+QLatin1String(e.id));
            if(other.isValid() && normalizedShortcut(other.toString())==candidate)return {};
        }
        return candidate;
    }
    Q_INVOKABLE QVariantList shortcutTable() const {
        QVariantList out;
        for(const auto &e:shortcutDefaults()) {
            const QString id=QString::fromUtf8(e.id),current=shortcutFor(id),fallback=defaultShortcut(id);
            out << QVariantMap{{"id",id},{"label",tr(e.label)},{"current",current},{"default",fallback},{"changed",current!=fallback}};
        }
        return out;
    }
    Q_INVOKABLE QString shortcutOwner(const QString &sequence,const QString &except) const {
        const QString normalized=normalizedShortcut(sequence);
        if(normalized.isEmpty())return {};
        for(const auto &e:shortcutDefaults()) {
            const QString id=QString::fromUtf8(e.id);
            if(id!=except && shortcutFor(id)==normalized)return tr(e.label);
        }
        return {};
    }
    Q_INVOKABLE void setShortcut(const QString &id,const QString &sequence) {
        const QString normalized=normalizedShortcut(sequence);
        QSettings settings;
        // Reassign explicitly, leaving no ambiguous QML shortcuts. An empty
        // override means unassigned; resetShortcut restores the default.
        if(!normalized.isEmpty())for(const auto &e:shortcutDefaults()) {
            const QString other=QString::fromUtf8(e.id);
            if(other!=id && shortcutFor(other)==normalized)settings.setValue(QStringLiteral("shortcuts/")+other,QString());
        }
        settings.setValue(QStringLiteral("shortcuts/")+id,normalized);
        ++m_shortcutsRevision;emit shortcutsChanged();
    }
    Q_INVOKABLE void resetShortcut(const QString &id) {
        QSettings().remove(QStringLiteral("shortcuts/")+id);
        ++m_shortcutsRevision;emit shortcutsChanged();
    }
    Q_INVOKABLE void resetShortcuts() {
        QSettings settings; settings.beginGroup(QStringLiteral("shortcuts")); settings.remove(QString()); settings.endGroup();
        ++m_shortcutsRevision; emit shortcutsChanged();
    }
    // the portable name of a key press, "" for a bare modifier
    Q_INVOKABLE QString keySequenceName(int key, int modifiers) const {
        if (key == Qt::Key_Control || key == Qt::Key_Shift || key == Qt::Key_Alt || key == Qt::Key_Meta || key == Qt::Key_unknown) return {};
        return QKeySequence(QKeyCombination(Qt::KeyboardModifiers(modifiers), Qt::Key(key))).toString(QKeySequence::PortableText);
    }
    double prefPressureGamma() const { return oma_pointer_pressure_gamma_get(); }
    void setPrefPressureGamma(double g) { oma_pointer_pressure_gamma_set(g); prefStore("pressureGamma", oma_pointer_pressure_gamma_get()); }
    bool prefSmoothingStart() const { return m_prefSmoothingStart; }
    void setPrefSmoothingStart(bool on) { m_prefSmoothingStart = on; prefStore("smoothingStart", on); }
    QStringList fontFavourites() const { return QSettings().value("fonts/favourites").toStringList(); }
    Q_INVOKABLE void setFontFavourite(const QString &family, bool on) {
        QSettings settings;
        QStringList names = settings.value("fonts/favourites").toStringList();
        if (on && !names.contains(family)) names << family;
        if (!on) names.removeAll(family);
        settings.setValue("fonts/favourites", names);
        emit fontFavouritesChanged();
    }
    void refreshFontList() { m_fontList.clear(); emit fontsChanged(); emit textChanged(); }
    Q_INVOKABLE QStringList fontList() {
        if (m_fontList.isEmpty()) {
            const int n = oma_text_font_count();
            for (int i = 0; i < n; i++) {
                const char *name = oma_text_font_name_at(i);
                if (name && *name) m_fontList << QString::fromUtf8(name);
            }
            m_fontList.sort(Qt::CaseInsensitive);
        }
        return m_fontList;
    }
    QColor brushColor() const {
        double r, g, b; oma_brush_get_color(&r, &g, &b);
        return QColor::fromRgbF(r, g, b);
    }
    void setBrushColor(const QColor &c) {
        oma_brush_set_color(c.redF(), c.greenF(), c.blueF());
        rememberColour(c);
        emit brushChanged();
    }
    QStringList paletteNames() const {
        QStringList out;
        for (int i = 0; i < oma_res_count(3); i++) out << QString::fromUtf8(oma_res_name(3, i));
        return out;
    }
    Q_INVOKABLE QVariantList paletteEntries(int p) const {
        QVariantList out;
        for (int i = 0; i < oma_palette_entry_count(p); i++) {
            double r = 0, g = 0, b = 0; const char *name = "";
            if (oma_palette_entry(p, i, &r, &g, &b, &name) != 0) continue;
            out << QVariantMap{{"name", QString::fromUtf8(name)}, {"color", QColor::fromRgbF(r, g, b)}};
        }
        return out;
    }
    Q_INVOKABLE bool paletteWritable(int p) const { return oma_palette_writable(p) != 0; }
    Q_INVOKABLE int paletteAdd(int p, const QColor &c, const QString &name) {
        const int i = oma_palette_add(p, c.redF(), c.greenF(), c.blueF(), name.toUtf8().constData());
        if (i >= 0) emit palettesChanged();
        return i;
    }
    Q_INVOKABLE bool paletteRemove(int p, int i) { const bool ok = oma_palette_remove(p, i) == 0; if (ok) emit palettesChanged(); return ok; }
    Q_INVOKABLE bool paletteSetEntry(int p, int i, const QColor &c, const QString &name) {
        const bool ok = oma_palette_set_entry(p, i, c.redF(), c.greenF(), c.blueF(), name.toUtf8().constData()) == 0;
        if (ok) emit palettesChanged();
        return ok;
    }
    Q_INVOKABLE int paletteNew(const QString &name) { const int i = oma_palette_new(name.toUtf8().constData()); if (i >= 0) emit palettesChanged(); return i; }
    QVariantList recentColours() const { QVariantList out; for (const QColor &c : m_recentColours) out << c; return out; }
    void rememberColour(const QColor &c) {
        if (!c.isValid()) return;
        const QString key = c.name(QColor::HexRgb);
        for (int i = m_recentColours.size() - 1; i >= 0; i--) if (m_recentColours[i].name(QColor::HexRgb) == key) m_recentColours.removeAt(i);
        m_recentColours.prepend(QColor(key));
        while (m_recentColours.size() > 16) m_recentColours.removeLast();
        QStringList saved; for (const QColor &k : m_recentColours) saved << k.name(QColor::HexRgb);
        QSettings().setValue("colours/recent", saved);
        emit recentColoursChanged();
    }
    void loadRecentColours() {
        for (const QString &hex : QSettings().value("colours/recent").toStringList()) { const QColor c(hex); if (c.isValid() && m_recentColours.size() < 16) m_recentColours << c; }
    }
    Q_INVOKABLE void clearRecentColours() { m_recentColours.clear(); QSettings().remove("colours/recent"); emit recentColoursChanged(); }
    QColor backgroundColor() const {
        double r, g, b; oma_bg_get_color(&r, &g, &b);
        return QColor::fromRgbF(r, g, b);
    }
    void setBackgroundColor(const QColor &c) {
        oma_bg_set_color(c.redF(), c.greenF(), c.blueF());
        emit brushChanged();
    }
    Q_INVOKABLE void swapColors()    { oma_colors_swap();    emit brushChanged(); }
    Q_INVOKABLE void defaultColors() { oma_colors_default(); emit brushChanged(); }

    bool toolStack() const { return oma_ts_enabled() != 0; }
    Q_INVOKABLE bool hasSelection() const {
        return oma_sel_bounds(nullptr, nullptr, nullptr, nullptr) == 1;
    }
    Q_INVOKABLE void deselect()  { oma_sel_none(); emit selectionChanged(); }   // the reference editor’s Ctrl+D
    Q_INVOKABLE bool canReselect() const { return oma_sel_can_reselect() != 0; }
    Q_INVOKABLE void reselect() { if (oma_sel_reselect() == 0) emit selectionChanged(); }
    Q_INVOKABLE void editCopyMerged() { if (oma_edit_copy_merged() == 0) mirrorClipboardOut(); }
    Q_INVOKABLE void editPasteInPlace() { if (importForeignClipboard()) oma_edit_paste_in_place(); }
    Q_INVOKABLE void editCopy()  { if (oma_edit_copy() == 0) mirrorClipboardOut(); }
    Q_INVOKABLE void editCut()   { if (oma_edit_cut() == 0) mirrorClipboardOut(); }
    Q_INVOKABLE void editPaste() { if (importForeignClipboard()) oma_edit_paste(); }

    // Mirror the engine clipboard onto the system one after copy/cut.
    void mirrorClipboardOut() {
        const QImage image=ColourPipeline::instance()->clipboardImage();
        if (!image.isNull()) {
            auto *cb=QGuiApplication::clipboard();
            cb->setImage(image);
            m_mirroredClipboard=cb->mimeData();
        }
    }
    // Before paste: if another app owns the system clipboard and it
    // holds an image, that copy is newer than ours — import it.
    bool importForeignClipboard() {
        QClipboard *cb = QGuiApplication::clipboard();
        // Some Qt platforms do not report ownership for their own clipboard.
        // Keep the native float/layer data and coordinates while its MIME object
        // is still ours; QPointer clears as soon as another copy replaces it.
        if (cb->ownsClipboard() || (m_mirroredClipboard && cb->mimeData()==m_mirroredClipboard)) return true;
        QImage img = cb->image();
        if (img.isNull()) return true;
        return ColourPipeline::instance()->importClipboardImage(img);
    }
    Q_INVOKABLE void editFill(int fillType) { oma_edit_fill(fillType); }
    Q_INVOKABLE void editClear() { oma_edit_clear(); }
    Q_INVOKABLE void selectAll() { oma_sel_all(); emit selectionChanged(); }    // Ctrl+A
    Q_INVOKABLE void selectInverse() { oma_sel_invert(); emit selectionChanged(); }  // Ctrl+Shift+I
    // Select ▸ Modify. Each is a no-op with no selection (menu items are
    // disabled then anyway); the message names the op if the engine
    // refuses. style: 0 hard, 1 smooth, 2 feathered.
    Q_INVOKABLE void selectGrow(int px)     { if (oma_sel_grow(px) == 0) emit docsChanged(); }
    Q_INVOKABLE bool selectSmooth(int px) { if(oma_sel_smooth(px))return false;emit docsChanged();return true; }
    Q_INVOKABLE int selectExtendColor(bool contiguous,double tolerance,bool merged,bool diagonal) {
        const int result=oma_sel_extend_color(contiguous,tolerance,merged,diagonal);
        if(!result)emit docsChanged();return result;
    }
    bool transformingSelection() const { return oma_ts_transform_selection()!=0; }
    Q_INVOKABLE bool selectTransform() {
        if(busy() || filterActive() || quickMask() || !hasSelection() || !oma_ts_enabled() ||
           oma_ts_edit_pending() || oma_pen_active() || textEditing())return false;
        setTool(OMA_TOOL_TRANSFORM);
        const bool ok=oma_ts_transform_selection_begin()==0;
        emit tsStateChanged();return ok;
    }
    Q_INVOKABLE void selectShrink(int px)   { if (oma_sel_shrink(px) == 0) emit docsChanged(); }
    Q_INVOKABLE void selectBorder(int px, int style) { if (oma_sel_border(px, style) == 0) emit docsChanged(); }
    Q_INVOKABLE void selectFeather(double px) { if (oma_sel_feather(px) == 0) emit docsChanged(); }
    Q_INVOKABLE void selectSharpen()        { if (oma_sel_sharpen() == 0) emit docsChanged(); }
    // Quick Mask: the selection becomes a red channel the brush paints
    // (black masks, white selects); leaving turns it back into ants.
    bool quickMask() const { return oma_quick_mask_get() != 0; }
    Q_INVOKABLE void setQuickMask(bool on) {
        endTextEdit();
        if (oma_quick_mask_set(on ? 1 : 0) != 0) return;
        emit docsChanged();
        emit message(0, QStringLiteral("select"),
                     on ? tr("Quick Mask: paint black to mask, white to select — Q to leave")
                        : tr("Quick Mask off"));
    }
    Q_INVOKABLE void toggleQuickMask() { setQuickMask(!quickMask()); }
    // retouch options (read by the engine at stroke start)
    bool dodgeBurn() const { int b; oma_dodge_get(&b, nullptr, nullptr); return b != 0; }
    int dodgeRange() const { int r; oma_dodge_get(nullptr, &r, nullptr); return r; }
    double dodgeExposure() const { double e; oma_dodge_get(nullptr, nullptr, &e); return e; }
    bool spongeSaturate() const { return oma_sponge_saturate(); }
    void setSpongeSaturate(bool on) { oma_sponge_set_saturate(on); emit retouchChanged(); }
    Q_INVOKABLE QString historyBrushSourceName() const {
        const auto name = QString::fromUtf8(oma_history_brush_source_name());
        return name == QStringLiteral("Original") ? tr("Original") : name;
    }
    Q_INVOKABLE bool setHistoryBrushSource(int index) {
        return !busy() && !filterActive() && oma_history_brush_source(index) == 0;
    }
    void setDodgeBurn(bool on) { oma_dodge_set(on ? 1 : 0, dodgeRange(), dodgeExposure()); emit retouchChanged(); }
    void setDodgeRange(int r) { oma_dodge_set(dodgeBurn() ? 1 : 0, r, dodgeExposure()); emit retouchChanged(); }
    void setDodgeExposure(double e) { oma_dodge_set(dodgeBurn() ? 1 : 0, dodgeRange(), e); emit retouchChanged(); }
    bool convolveSharpen() const { int s; oma_convolve_get(&s, nullptr); return s != 0; }
    double convolveRate() const { double r; oma_convolve_get(nullptr, &r); return r; }
    void setConvolveSharpen(bool on) { oma_convolve_set(on ? 1 : 0, convolveRate()); emit retouchChanged(); }
    void setConvolveRate(double r) { oma_convolve_set(convolveSharpen() ? 1 : 0, r); emit retouchChanged(); }
    QColor quickMaskColor() const {
        double r, g, b, a; oma_quick_mask_get_color(&r, &g, &b, &a);
        return QColor::fromRgbF(r, g, b, a);
    }
    void setQuickMaskColor(const QColor &c) {
        if (oma_quick_mask_set_color(c.redF(), c.greenF(), c.blueF(), c.alphaF()) != 0) return;
        emit quickMaskOptionsChanged(); emit docsChanged();
    }
    bool quickMaskInverted() const { return oma_quick_mask_get_inverted() != 0; }
    void setQuickMaskInverted(bool on) {
        if (oma_quick_mask_set_inverted(on ? 1 : 0) != 0) return;
        emit quickMaskOptionsChanged(); emit docsChanged();
    }

    int tool() const { return oma_tool_get(); }
    void setTool(int t) {
        if (oma_tool_get() == t) {
            // A tool picked before any document opened (the launch restore of
            // the last tool) never reached the stack; bind it now.
            if (oma_ts_enabled()) oma_ts_select_tool(t);
            return;
        }
        endTextEdit();
        if (oma_pen_active()) oma_pen_finish();   // leaving the pen keeps what it drew
        oma_pen_deselect();
        oma_tool_set(t);
        // make the stack switch NOW (not on first press) so the
        // options bar reads/writes the right tool's options
        if (oma_ts_enabled()) oma_ts_select_tool(t);
        if (oma_tool_get() == t) emit toolChanged();
    }

    // Reset exposed options only. Text and shape settings are defaults
    // for new layers; this action must never edit the selected layer.
    Q_INVOKABLE void resetToolOptions() {
        if (busy() || filterActive()) return;
        switch (tool()) {
        case OMA_TOOL_BRUSH: case OMA_TOOL_PENCIL: case OMA_TOOL_AIRBRUSH:
        case OMA_TOOL_HISTORY_BRUSH: case OMA_TOOL_PATTERN_STAMP: case OMA_TOOL_SPONGE:
        case OMA_TOOL_BACKGROUND_ERASER: case OMA_TOOL_MAGIC_ERASER: case OMA_TOOL_RED_EYE:
        case OMA_TOOL_ERASER: case OMA_TOOL_CLONE: case OMA_TOOL_HEAL:
        case OMA_TOOL_SMUDGE: case OMA_TOOL_DODGEBURN: case OMA_TOOL_CONVOLVE:
        case OMA_TOOL_INK:
            if (tool() == OMA_TOOL_INK) oma_ink_set(0, 1, 0, 0);
            if (tool() == OMA_TOOL_SPONGE) setSpongeSaturate(false);
            if (tool() == OMA_TOOL_BACKGROUND_ERASER || tool() == OMA_TOOL_MAGIC_ERASER) setWandOption("tolerance",32);
            if (tool() == OMA_TOOL_MAGIC_ERASER) {
                setWandOption("contiguous",true); setWandOption("antialias",true); setWandOption("diagonal",false);
            }
            setBrushSize(40); setBrushOpacity(1); setBrushFlow(1); setBrushHardness(1);
            setBrushForce(0.5); setBrushSpacing(0.1); setBrushBlendIndex(0);
            setBrushDynamics(false); setBrushPressure(3); setBrushMinSize(0); resetPressureCurves();
            setBrushScatter(0); setBrushAngleJitter(0);
            if (tool() == OMA_TOOL_DODGEBURN) {
                oma_dodge_set(0, 1, 50); emit retouchChanged();
            } else if (tool() == OMA_TOOL_CONVOLVE) {
                oma_convolve_set(0, 50); emit retouchChanged();
            }
            break;
        case OMA_TOOL_REMOVE:
        case OMA_TOOL_QUICKSELECT:
            setBrushSize(30);break;
        case OMA_TOOL_WAND:
            setWandOption("tolerance",32); setWandOption("feather",0);
            setWandOption("contiguous",true); setWandOption("sampleMerged",false);
            setWandOption("antialias",true); setWandOption("transparent",true);
            setWandOption("diagonal",false);
            break;
        case OMA_TOOL_BUCKET:
            setBucketTolerance(32); setBucketFillMode(0);
            break;
        case OMA_TOOL_GRADIENT:
            setGradientType(0); setGradientLibrary(false);
            break;
        case OMA_TOOL_SHAPE:
            setShapeKind(0); setShapeFill(true); setShapeStroke(false);
            setShapeStrokeWidth(4); setShapeCornerRadius(10);
            setShapeSides(6); setShapeStarInner(0.5); setShapeLineWeight(4);
            break;
        case OMA_TOOL_TEXT:
            oma_text_reset_defaults(); emit textChanged();
            emit message(0, QStringLiteral("tool"), tr("Defaults for new text reset"));
            break;
        case OMA_TOOL_RECTSELECT: case OMA_TOOL_ELLIPSESELECT: case OMA_TOOL_LASSO: case OMA_TOOL_MAGNETIC:
            for (const char *p : {"operation", "antialias", "feather", "feather-radius"}) oma_ts_option_reset(p);
            if (tool() == OMA_TOOL_MAGNETIC) oma_ts_option_reset("edge-radius");
            else if (tool() != OMA_TOOL_LASSO)
                for (const char *p : {"fixed-rule-active", "fixed-rule", "aspect-numerator", "aspect-denominator",
                                      "desired-fixed-size-width", "desired-fixed-size-height"}) oma_ts_option_reset(p);
            emit tsStateChanged();
            break;
        case OMA_TOOL_PATCH: case OMA_TOOL_AWARE_MOVE: case OMA_TOOL_EXTEND:
            oma_ts_option_reset("adaptation");emit tsStateChanged();break;
        case OMA_TOOL_FGSELECT:
            for (const char *p : {"draw-mode", "stroke-width", "engine", "iterations", "preview-mode"})
                oma_ts_option_reset(p);
            emit tsStateChanged();
            break;
        default: break;
        }
    }

    // Named options on the current tool-stack tool (feather, antialias)
    Q_INVOKABLE bool toolOptionBool(const QString &name) const {
        int v = 0;
        oma_ts_option_get_bool(name.toUtf8().constData(), &v);
        return v != 0;
    }
    Q_INVOKABLE void setToolOptionBool(const QString &name, bool v) {
        oma_ts_option_set_bool(name.toUtf8().constData(), v ? 1 : 0);
        emit tsStateChanged();
    }
    Q_INVOKABLE double toolOptionDouble(const QString &name) const {
        double v = 0;
        oma_ts_option_get_double(name.toUtf8().constData(), &v);
        return v;
    }
    Q_INVOKABLE int toolOptionInt(const QString &name) const {
        int v = 0;
        oma_ts_option_get_int(name.toUtf8().constData(), &v);
        return v;
    }
    Q_INVOKABLE void setToolOptionInt(const QString &name, int v) {
        oma_ts_option_set_int(name.toUtf8().constData(), v);
        emit tsStateChanged();
    }
    // Foreground Select: the upstream tool's dialog buttons and its
    // "Preview mask" toggle, pressed from the options bar
    int fgState() const { return oma_ts_fg_state(); }
    bool fgPreview() const { return oma_ts_fg_preview_get() != 0; }
    bool fgCanApply() const { return oma_ts_gui_apply_ok() != 0; }
    Q_INVOKABLE void fgSetPreview(bool on) { oma_ts_fg_preview_set(on ? 1 : 0); emit tsStateChanged(); }
    Q_INVOKABLE void fgSelect() { oma_ts_gui_response(-10); emit tsStateChanged(); emit docsChanged(); }
    Q_INVOKABLE void fgCancel() { oma_ts_gui_response(-6); emit tsStateChanged(); }
    Q_INVOKABLE void tsSync() { emit tsStateChanged(); }
    Q_INVOKABLE void setToolOptionDouble(const QString &name, double v) {
        oma_ts_option_set_double(name.toUtf8().constData(), v);
        emit tsStateChanged();
    }

    // Canvas asks, engine answers: sampling sets the foreground colour, so
    // the swatch and the next stroke both pick it up for free.
    Q_INVOKABLE void pickAt(int x, int y) {
        double r, g, b, a;
        if (oma_doc_pick_color(x, y, &r, &g, &b, &a) != 0) return;
        // the reference editor’s eyedropper takes the colour, not the transparency.
        oma_brush_set_color(r, g, b);
        m_pickedAlpha = a;
        rememberColour(QColor::fromRgbF(qBound(0.0, r, 1.0), qBound(0.0, g, 1.0), qBound(0.0, b, 1.0)));
        emit brushChanged();
    }
    Q_PROPERTY(double pickedAlpha READ pickedAlpha NOTIFY brushChanged)
    double pickedAlpha() const { return m_pickedAlpha; }

    // ---- documents (tab strip) ----
    int docCount() const { return oma_docs_count(); }
    int currentDoc() const { return oma_docs_current(); }
    Q_INVOKABLE QString docTitle(int i) const {
        return QFileInfo(QString::fromUtf8(oma_docs_path(i))).fileName();
    }
    Q_INVOKABLE bool docDirty(int i) const { return oma_docs_is_dirty(i); }
    Q_INVOKABLE void selectDoc(int i) {
        // A stroke or drag under way belongs to the document in front: the switch waits for it.
        if (i != oma_docs_current() && CanvasView::anyGestureActive()) return;
        endTextEdit();
        if (oma_docs_select(i) != 0) return;
        emit docsChanged();
        emit imageChanged();
    }
    // Tabs: drag to reorder; Ctrl+Tab and Ctrl+Shift+Tab step through them
    Q_INVOKABLE void reorderDoc(int from, int to) {
        if (from == to || oma_docs_reorder(from, to) != 0) return;
        emit docsChanged();
    }
    Q_INVOKABLE void selectDocStep(int step) {
        const int n = oma_docs_count();
        if (n < 2) return;
        selectDoc(((oma_docs_current() + step) % n + n) % n);
    }
    Q_INVOKABLE void closeDoc(int i) {
        endTextEdit();
        if (oma_docs_close(i) != 0) return;
        emit docsChanged();
        emit imageChanged();
    }
    // The dirty dot on a tab has no engine signal of its own; the QML
    // side pokes this after a stroke lands.
    Q_INVOKABLE void refreshDocState() { emit docsChanged(); emit gridChanged(); }

    void setDocumentOpen(std::function<bool(const QUrl &)> open) { m_documentOpen=std::move(open); }
    // RAW: `place` develops a file into the document, `edit` reopens a RAW layer's development.
    void setRawHandlers(std::function<bool(const QUrl &)> place,std::function<bool(int)> edit) { m_rawPlace=std::move(place);m_rawEdit=std::move(edit); }
    // Reopen from disk to apply colour overrides. Only openForUser deduplicates tabs.
    Q_INVOKABLE bool openImage(const QUrl &url) {
        const QString p = url.isLocalFile() ? url.toLocalFile() : url.toString();
        const int before = docCount();
        if(m_documentOpen) {if(!m_documentOpen(url))return false;}
        else {
            if (oma_doc_open(p.toUtf8().constData()) != 0) return false;
            emit docsChanged();emit imageChanged();
        }
        // A RAW request is queued until the user accepts the preview.
        if (docCount() == before) return true;
        emit message(0, "file", QString("opened %1 (%2x%3)")
                     .arg(p).arg(oma_doc_width()).arg(oma_doc_height()));
        return true;
    }
    // What the Open dialog, the recent list and a dropped file use.
    // A file that is already open comes forward rather than opening twice:
    // two tabs on one path are not a harmless duplicate, they edit
    // independently and whichever is saved last discards the other's work.
    Q_INVOKABLE bool openForUser(const QUrl &url) {
        if (oma::core::OpenWork::active()) return false;
        if (url.isLocalFile()) {
            const QString p = url.toLocalFile();
            if (!p.isEmpty())
                for (int i = 0; i < oma_docs_count(); i++) {
                    const QString have = QString::fromUtf8(oma_docs_path(i));
                    if (oma_docs_is_untitled(i) || !DocumentPath::same(have,p)) continue;
                    oma_docs_select(i);
                    emit docsChanged(); emit imageChanged();
                    emit message(0, "file", QString("%1 is already open").arg(p));
                    return true;
                }
        }
        const int before = docCount();
        if (!openImage(url)) return false;
        // RAW can open a development dialog without adding a document yet.
        if (docCount() > before) emit userDocumentOpened();
        return true;
    }
    void storeColourMetadata() {
        oma_doc_set_colour_metadata(ColourPipeline::instance()->metadata().toUtf8().constData());
    }
    Q_INVOKABLE void save() { endTextEdit(); storeColourMetadata(); oma_doc_save(); emit docsChanged(); }
    void setFileWriteGuard(std::function<QString(const QUrl &)> guard) { m_fileWriteGuard=std::move(guard); }
    Q_INVOKABLE void exportAs(const QUrl &url) {
        if(m_fileWriteGuard) {
            const QString reason=m_fileWriteGuard(url);
            if(!reason.isEmpty()) {emit message(1,"file",reason);return;}
        }
        endTextEdit();
        const QString p = url.isLocalFile() ? url.toLocalFile() : url.toString();
        storeColourMetadata();
        oma_doc_export(p.toUtf8().constData());
    }
    // an open text edit commits first: the hidden layer must be visible
    // again before any step that could carry its state away
    void syncSelectedText() {
        const char *text = oma_text_get(oma_layer_selected_id());
        if (text) m_textString = QString::fromUtf8(text);
        emit textChanged();
    }
    Q_INVOKABLE void undo() { endTextEdit(); oma_doc_undo(); syncSelectedText(); emit docsChanged(); }
    Q_INVOKABLE void redo() { endTextEdit(); oma_doc_redo(); syncSelectedText(); emit docsChanged(); }
    // History panel: entry 0 is the original state, then the undo stack
    // oldest→newest (the last of these is the current state), then the
    // redo stack (undone states, greyed).
    Q_INVOKABLE QVariantList historyEntries() const {
        QVariantList out;
        if (!oma_doc_is_open()) return out;
        const int nu = oma_history_undo_count(), nr = oma_history_redo_count();
        out << QVariantMap{{"name", tr("Original")}, {"undone", false}};
        for (int i = nu - 1; i >= 0; i--)
            out << QVariantMap{{"name", QString::fromUtf8(oma_history_undo_name(i))}, {"undone", false}};
        for (int i = 0; i < nr; i++)
            out << QVariantMap{{"name", QString::fromUtf8(oma_history_redo_name(i))}, {"undone", true}};
        return out;
    }
    // Channels panel: colour components first, then saved selections.
    Q_INVOKABLE QVariantList channelEntries() const {
        QVariantList out;
        if (!oma_doc_is_open()) return out;
        for (int i = 0; i < oma_component_count(); i++)
            out << QVariantMap{{"component", true}, {"key", i},
                               {"name", tr(oma_component_name(i))},
                               {"visible", oma_component_get_visible(i) != 0},
                               {"active", oma_component_get_active(i) != 0}};
        for (int i = 0; i < oma_channel_count(); i++) {
            const int id = oma_channel_at(i);
            const QString nm = QString::fromUtf8(oma_channel_name(id));
            double cr = 0, cg = 0, cb = 0, ca = 0.5; oma_channel_color(id, &cr, &cg, &cb, &ca);
            out << QVariantMap{{"component", false}, {"key", id},
                               {"name", nm == QLatin1String("Qmask") ? tr("Quick Mask") : nm},
                               {"color", QColor::fromRgbF(cr, cg, cb, ca)},
                               {"visible", oma_channel_get_visible(id) != 0},
                               {"active", false}};
        }
        return out;
    }
    // Select ▸ Load Selection: the saved selections alone (ids + names)
    Q_INVOKABLE QVariantList savedSelections() const {
        QVariantList out;
        if (!oma_doc_is_open()) return out;
        for (int i = 0; i < oma_channel_count(); i++) {
            const int id = oma_channel_at(i);
            const QString nm = QString::fromUtf8(oma_channel_name(id));
            if (nm == QLatin1String("Qmask")) continue;   // the live quick mask is not a saved selection
            out << QVariantMap{{"id", id}, {"name", nm}};
        }
        return out;
    }
    Q_INVOKABLE void channelSetVisible(bool component, int key, bool on) {
        if (component) oma_component_set_visible(key, on ? 1 : 0);
        else oma_channel_set_visible(key, on ? 1 : 0);
        emit docsChanged();
    }
    Q_INVOKABLE void channelSetActive(int i, bool on) { oma_component_set_active(i, on ? 1 : 0); emit docsChanged(); }
    Q_INVOKABLE void channelToSelection(int id) { oma_channel_to_selection(id); emit docsChanged(); }
    // Load Selection… operation: 0 new, 1 add, 2 subtract, 3 intersect
    Q_INVOKABLE void channelToSelectionOp(int id, int op) { if (oma_channel_to_selection_op(id, op) == 0) emit docsChanged(); }
    Q_INVOKABLE int channelSaveSelection() {
        if (!hasSelection()) { emit message(1, "channels", tr("Nothing is selected")); return -1; }
        const int id = oma_channel_save_selection(); emit docsChanged(); return id;
    }
    Q_INVOKABLE void channelRemove(int id) { oma_channel_remove(id); emit docsChanged(); }
    // Paths panel
    Q_INVOKABLE QVariantList pathEntries() const {
        QVariantList out;
        if (!oma_doc_is_open()) return out;
        for (int i = 0; i < oma_path_count(); i++) {
            const int id = oma_path_at(i);
            out << QVariantMap{{"id", id}, {"name", QString::fromUtf8(oma_path_name(id))},
                               {"visible", oma_path_get_visible(id) != 0},
                               {"selected", oma_path_is_selected(id) != 0}};
        }
        return out;
    }
    Q_INVOKABLE void pathsEdited() { pathsTouched(); }   // the canvas pen changed a path
    // guides (View menu; the canvas drags them itself)
    Q_INVOKABLE int  guideCount() const { return oma_doc_is_open() ? oma_guides(nullptr, nullptr, nullptr, 1024) : 0; }
    Q_INVOKABLE int  guideAdd(bool vertical, int pos) { const int id = oma_guide_add(vertical ? 1 : 0, pos); refreshDocState(); return id; }
    Q_INVOKABLE void guidesClear() { oma_guides_clear(); refreshDocState(); }
    Q_INVOKABLE int vectorLayerFromPath(int pathId) {
        const int id = oma_vector_layer_new(pathId);
        if (id >= 0) emit docsChanged();
        return id;
    }
    Q_INVOKABLE int selectedPath() const {
        for (int i = 0; i < oma_path_count(); i++)
            if (oma_path_is_selected(oma_path_at(i))) return oma_path_at(i);
        return -1;
    }
    void pathsTouched() { emit pathsChanged(); emit docsChanged(); }
    Q_INVOKABLE void pathSelect(int id) {
        oma_path_select(id);
        if (oma_tool_get() == OMA_TOOL_PEN) {   // the pen edits/continues the picked path
            if (oma_pen_active()) oma_pen_finish();
            oma_pen_set_path(id);
        }
        pathsTouched();
    }
    Q_INVOKABLE int  pathNew() { const int id = oma_path_new("Path"); pathsTouched(); return id; }
    Q_INVOKABLE int  pathDuplicate(int id) { const int c = oma_path_duplicate(id); pathsTouched(); return c; }
    Q_INVOKABLE void pathRename(int id, const QString &name) { oma_path_rename(id, name.toUtf8().constData()); pathsTouched(); }
    Q_INVOKABLE void pathRemove(int id) { oma_path_remove(id); pathsTouched(); }
    Q_INVOKABLE void pathRaise(int id) { oma_path_raise(id); pathsTouched(); }
    Q_INVOKABLE void pathLower(int id) { oma_path_lower(id); pathsTouched(); }
    Q_INVOKABLE void pathSetVisible(int id, bool on) { oma_path_set_visible(id, on ? 1 : 0); pathsTouched(); }
    Q_INVOKABLE void pathToSelection(int id) { oma_path_to_selection(id); pathsTouched(); }
    Q_INVOKABLE int  pathFromSelection() { const int id = oma_path_from_selection(); pathsTouched(); return id; }
    Q_INVOKABLE void pathStroke(int id, double width) { oma_path_stroke(id, width); pathsTouched(); }
    Q_INVOKABLE void pathFill(int id) { oma_path_fill(id); pathsTouched(); }
    Q_INVOKABLE void pathImportSvg(const QUrl &url) { oma_path_import_svg(url.toLocalFile().toUtf8().constData()); pathsTouched(); }
    Q_INVOKABLE QString pathExportSvg(int id) {
        char *svg = oma_path_export_svg(id);
        const QString out = svg ? QString::fromUtf8(svg) : QString();
        oma_free(svg);
        return out;
    }
    Q_INVOKABLE int historyCurrent() const { return oma_doc_is_open() ? oma_history_undo_count() : 0; }
    Q_INVOKABLE void historyJump(int index) {
        if (!oma_doc_is_open() || filterActive()) return;
        const int nu = oma_history_undo_count(), nr = oma_history_redo_count();
        if (index < 0 || index > nu + nr) return;
        const int steps = nu - index;   // > 0 undo, < 0 redo
        for (int i = 0; i < steps; i++)  if (oma_doc_undo() != 0) break;
        for (int i = 0; i < -steps; i++) if (oma_doc_redo() != 0) break;
        emit docsChanged();
    }

signals:
    void prefsChanged();
    void message(int severity, QString domain, QString text);
    void busyChanged();
    void docsChanged();
    void userDocumentOpened();
    void imageChanged();
    void imageResized();   // canvas size changed (crop / its undo)
    void guidesChanged();  // a guide was added, moved or removed (undo included)
    void brushChanged();
    void shapeChanged();
    void snapChanged();
    void gridChanged();
    void textChanged();
    void textEditStarted();
    void textEditDone();
    void textEditChanged();
    void filterChanged();
    void filterOpened();     // the generic filter dialog shows itself
    void filterValueSet(int index, double value);
    void filterColorSet(int index, QColor color);
    void styleChanged();
    void styleOpened(int kind);   // the Layer Style dialog shows itself on that page
    void filterSplitChanged();
    void palettesChanged();
    void fontFavouritesChanged();
    void fontsChanged();
    void shortcutsChanged();
    void recentColoursChanged();
    void samplePointsChanged();
    void userPresetsChanged();
    void dialogRequested(QString name);   // Image Size / Canvas Size from code
    void smartSourceRequested(int mode,int documentId,int layerId);
    void quickMaskOptionsChanged();
    void retouchChanged();
    void curveChanged();                  // curves editor repaint
    void filterBlendChanged();            // session opacity / blend mode
    void filterPickModeChanged();
    void curvePointPicked(int index);     // on-image pick added/selected this point
    void toolChanged();
    void wandOptionsChanged();
    void tsStateChanged();   // a tool-stack tool's state or options moved
    // ⚠️ There is a selection now, or there is not. A menu cannot bind to
    // hasSelection(): it is an invokable, so QML tracks nothing and the
    // binding keeps whatever answer it happened to get last. Select ▸ Modify
    // was gated that way and showed the state of some unrelated earlier
    // moment - greyed out with a selection live, or offered without one.
    void selectionChanged();
    void dirtyRegion(int x, int y, int w, int h);
    void progressChanged();
    void pathsChanged();      // path list / visibility / geometry (overlay repaint)

private:
    // The engine calls all of these from whichever thread is doing the work.
    // Only the interface thread may touch the interface's state, so anything
    // arriving from elsewhere is handed over rather than acted on where it
    // lands — the same contract the guides handler has always had.
    static void onMessage(int sev, const char *dom, const char *msg, void *self) {
        auto *e = static_cast<Engine *>(self);
        const QString domain = QString::fromUtf8(dom), text = QString::fromUtf8(msg);
        if (QThread::currentThread() == e->thread()) { ++e->m_engineMessages; emit e->message(sev, domain, text); return; }
        QMetaObject::invokeMethod(e, [e, sev, domain, text] { emit e->message(sev, domain, text); },
                                  Qt::QueuedConnection);
    }
    // ⚠️ Busy is a latch that guards quitting, saving and recovery: if a
    // "no longer busy" is lost or overtaken by a "busy" from another thread,
    // the flag stays on and the application will not close — the close is
    // refused by the pre-flight check and nothing appears to happen.
    // 2026-09-20: that is exactly what it did.
    static void onBusy(int busy, void *self) {
        auto *e = static_cast<Engine *>(self);
        const bool on = busy != 0;
        if (QThread::currentThread() != e->thread()) {
            QMetaObject::invokeMethod(e, [e, on] { if (e->m_busy != on) { e->m_busy = on; emit e->busyChanged(); } },
                                      Qt::QueuedConnection);
            return;
        }
        if (e->m_busy != on) { e->m_busy = on; emit e->busyChanged(); }
    }
    static void onDirty(int x, int y, int w, int h, void *self) {
        auto *e = static_cast<Engine *>(self);
        if (QThread::currentThread() == e->thread()) { emit e->dirtyRegion(x, y, w, h); return; }
        // The engine renders its projection on its own threads as well as
        // this one, and the canvas's dirty region is not theirs to touch:
        // taking it from two threads at once leaves a region holding rects
        // that are not rects, and the first thing to ask one how wide it is
        // takes the application down. Hand it over instead, as the guides
        // handler below already does. 2026-09-20: the menu walk on two
        // layered PSDs, intermittently, with a rect starting at INT_MIN.
        QMetaObject::invokeMethod(e, [e, x, y, w, h] { emit e->dirtyRegion(x, y, w, h); },
                                  Qt::QueuedConnection);
    }
    static void onGuides(void *self) {
        auto *e = static_cast<Engine *>(self);
        QMetaObject::invokeMethod(e, [e] { ++e->m_guidesRevision; emit e->guidesChanged(); },
                                  Qt::QueuedConnection);
    }
    static void onResized(void *self) {
        // A file open already refreshes every canvas after publication.
        // A queued resize would draw the full image a second time and can
        // re-enter the first draw while the loading card is updating.
        if (oma::core::OpenWork::active()) return;
        // fires from inside engine signals; reloadImage reads the
        // projection, so hop to the event loop before emitting
        auto *e = static_cast<Engine *>(self);
        QMetaObject::invokeMethod(e, [e] { emit e->imageResized(); },
                                  Qt::QueuedConnection);
    }
    static void onProgress(int active, double fraction, const char *text, void *self) {
        auto *e = static_cast<Engine *>(self);
        // busy() includes the core progress stack, even when no explicit
        // busy handler runs. Wake menu bindings on both edges, including
        // refusal and cancellation without a subsequent document change.
        const bool changed = e->m_progressActive != (active != 0);
        e->m_progressActive = active != 0;
        if (fraction >= 0.0) e->m_progressValue = fraction;
        if (text && *text) e->m_progressText = QString::fromUtf8(text);
        if (!e->m_progressActive) e->m_progressText.clear();
        if (changed && !e->m_busy) emit e->busyChanged();
        emit e->progressChanged();
        if (e->m_progressActive) e->pumpProgress(); else e->dropShield();
    }
    // Long operations run on this thread, inside the engine. While one runs
    // the window keeps drawing and the progress card works: the event loop
    // is pumped from the engine's own progress steps, behind a shield that
    // swallows every input except Escape and the Cancel button, and every
    // app timer (so nothing else calls into the engine mid-operation).
    void pumpProgress() {
        if (m_pumping) return;
        if (!m_shield) {
            m_shield = new ProgressShield;
            m_shield->cancel = [this] { progressCancel(); };
            m_shield->cancelRect = m_cancelRect;
            QCoreApplication::instance()->installEventFilter(m_shield);
            m_pumpClock.start();
        } else if (m_pumpClock.elapsed() < 25) return;
        m_pumping = true;
        QCoreApplication::processEvents(QEventLoop::AllEvents, 15);
        m_pumping = false;
        m_pumpClock.restart();
    }
    void dropShield() {
        if (!m_shield) return;
        QCoreApplication::instance()->removeEventFilter(m_shield);
        delete m_shield; m_shield = nullptr;
    }
    ProgressShield *m_shield = nullptr;
    QRectF m_cancelRect;
    QElapsedTimer m_pumpClock;
    bool m_pumping = false;
    bool m_busy = false;
    int m_guidesRevision = 0;
    std::function<QString(const QUrl &)> m_fileWriteGuard;
    std::function<bool(const QUrl &)> m_documentOpen;
    std::function<bool(const QUrl &)> m_rawPlace;
    std::function<bool(int)> m_rawEdit;
    double m_pickedAlpha = 1.0;
    bool m_progressActive = false;
    double m_progressValue = 0.0;
    QString m_progressText;
    QString m_textString = QStringLiteral("Text");
    QString m_filterTitle;
    QList<QColor> m_recentColours;
    QPointer<const QMimeData> m_mirroredClipboard;
    bool m_filterSmartRequested = false;
    bool m_filterSplit = false, m_filterSplitVertical = true;
    QVariantList m_samplePoints;
    QVector<FilterMemo> m_recentFilters;
    int m_filterPickMode = 0;
    int m_pickIndex = -1;        // curve point the last on-image pick landed on
    double m_pickAnchorY = 0;    // its output at press time (drag base)
    bool m_snapGuides = true, m_snapGrid = false, m_snapCanvas = true, m_snapLayers = true, m_snapPaths = false;
    bool m_textEditing = false;
    int  m_textEditId = -1;
    quint64 m_textEditEpoch = 0;
    void beginTextEdit(int id, bool resume = false) {
        if (m_textEditing && m_textEditId != id) endTextEdit();
        if (oma_text_edit_begin(id, resume)) return;
        m_textEditId = id;
        m_textEditing = true;
        ++m_textEditEpoch;
        oma_text_edit_hide(id, 1);
        emit textEditChanged();
    }
    void endTextEdit(bool cancel = false) {
        if (!m_textEditing) return;
        m_textEditing = false;
        ++m_textEditEpoch;
        oma_text_edit_hide(-1, 0);
        oma_text_edit_end(cancel);
        const char *restored = oma_text_get(oma_layer_selected_id());
        if (restored) m_textString = QString::fromUtf8(restored);
        m_textEditId = -1;
        emit textChanged(); emit docsChanged();
        emit textEditChanged();
    }
    QStringList m_fontList;
    int    m_shapeKind = 0;
    ShapeLibrary *m_shapes=nullptr;
    bool   m_shapeFill = true;
    bool   m_shapeStroke = false;
    double m_shapeStrokeWidth = 4.0;
    double m_shapeCornerRadius = 10.0, m_shapeStarInner = 0.5, m_shapeLineWeight = 4.0;
    int m_shapeSides = 6;
};


// A late renderer failure. The shared adapter reports it as exit code 73 and
// expects the application to unwind before relaunching with software
// rendering. Everything the session can carry is saved first and the
// manifest is handed to the next process by name; the relaunch itself is the
// adapter's.
static int finishRendererRestart(int rc,SessionRecovery &recovery,int argc,char **argv)
{
    const QString id=recovery.prepareRestart();
    if(!id.isEmpty())qputenv("OMAIMAGE_RESTORE_SESSION",id.toUtf8());
    oma_engine_shutdown();
    return oma::gpu::restartQuickSoftware(argc,argv);
}
// The other half: restore the session an earlier process handed over. A
// failure leaves it listed in the recovery dialog like any other.
static void restoreHandedSession(SessionRecovery &recovery,QObject *window,const QString &id)
{
    recovery.rescan();
    if(!recovery.restore(id))return;
    if(auto *dialog=window ? window->findChild<QObject *>("recoveryDialog") : nullptr)
        QMetaObject::invokeMethod(dialog,"close");
}

// A persistent scratch error outside a save or render must stop the
// affected event, without closing unrelated documents in the session.
class EditorApplication : public QGuiApplication {
public:
    using QGuiApplication::QGuiApplication;
    QPointer<Engine> editor;
    bool notify(QObject *target, QEvent *event) override {
        try {
            return QGuiApplication::notify(target, event);
        } catch (const oma::core::ScratchReadError &error) {
            const auto text = QString::fromLocal8Bit(error.what());
            qWarning().noquote() << text;
            QMetaObject::invokeMethod(this, [this, text] {
                if (editor) emit editor->message(2, "scratch", text);
            }, Qt::QueuedConnection);
            return false;
        }
    }
};

int main(int argc, char **argv)
{
    // Dispatch before Qt interprets switches in prompts or opens the desktop.
    if (argc > 1 && !std::strcmp(argv[1], "skill"))
        return runAgentSkill(argc, argv);
    if (argc > 1 && (!std::strcmp(argv[1], "ai") || !std::strcmp(argv[1], "--ai") ||
                     !std::strcmp(argv[1], "-h") || !std::strcmp(argv[1], "--help") ||
                     !std::strcmp(argv[1], "--version"))) {
        extern int runAiCli(int, char **);
        return runAiCli(argc, argv);
    }
    if (argc == 2 && !std::strcmp(argv[1],"--omajs-worker")) return AutomationStudio::worker(argc,argv);
    if (argc == 2 && !std::strcmp(argv[1], "--ai-fill-worker")) {
        QCoreApplication app(argc, argv);
        extern int omaAiFillWorker();
        return omaAiFillWorker();
    }
    if (argc == 2 && !std::strcmp(argv[1], "--ai-upscale-worker")) {
        QCoreApplication app(argc, argv);
        extern int omaUpscaleWorker();
        return omaUpscaleWorker();
    }
    if (argc == 2 && !std::strcmp(argv[1], "--selection-worker")) {
        QCoreApplication app(argc, argv);
        extern int omaSelectionWorker();
        return omaSelectionWorker();
    }
    // Disable the optional overlay before initialising the graphics backend.
    if (!qEnvironmentVariableIsSet("OMAIMAGE_ALLOW_MANGOHUD"))
        qputenv("DISABLE_MANGOHUD", "1");

    EditorApplication app(argc, argv);
    const int probeResult=oma::gpu::quickProbeMain(app);
    if(probeResult!=-1)return probeResult;
    app.setApplicationName("omaimage");
    app.setOrganizationName("omaimage");
    app.setDesktopFileName("omaimage");
    GraphicsRuntime graphics;
    graphics.selectQuickBackend();
    // One device for the compositor and the interface: the main window is
    // created hidden, given the device, then shown (OMA_GPU_SHARED=0: off).
    const bool sharedDevice=graphics.prepareSharedDevice();
    if(app.arguments().contains("--gpu-info")) {
        const auto json=QJsonDocument(QJsonObject::fromVariantMap(graphics.information())).toJson();
        std::printf("%s",json.constData());return 0;
    }
    // Application face: Inter when installed, Noto Sans otherwise (the QML
    // Theme picks the same family; setting it here covers every Text that
    // does not name one, at the brief's 12 px base size).
    {
        const QStringList fams = QFontDatabase::families();
        QFont f(fams.contains("Inter") ? "Inter"
              : fams.contains("Noto Sans") ? "Noto Sans" : app.font().family());
        f.setPixelSize(12);
        app.setFont(f);
    }

    if (oma_engine_init(argv[0]) != 0) {
        fprintf(stderr, "fatal: engine failed to initialize\n");
        return 1;
    }
    // Gaussian blur through the app's GPU engine (omablur.h): the op asks,
    // the runtime answers per band once the size is admitted.
    oma_gpu_set_blur_hook([](float *rgba, int w, int h, double sx, double sy, int right, int bottom, void *user) {
        return static_cast<GraphicsRuntime *>(user)->blur(rgba, w, h, sx, sy,right,bottom);
    }, &graphics);
    oma_gpu_set_blur_admission_hook([](int w, int h, int *tw, int *th, void *user) {
        return static_cast<GraphicsRuntime *>(user)->planBlur(w,h,tw,th);
    }, &graphics);
    static DesktopTheme desktopTheme;
    qmlRegisterSingletonInstance("Omaimage", 1, 0, "DesktopTheme", &desktopTheme);
    qmlRegisterType<CanvasView>("Omaimage", 1, 0, "CanvasView");
    qmlRegisterType<NavigatorView>("Omaimage", 1, 0, "NavigatorView");

    ColourPipeline colour;
    if (!colour.loadSettings()) {
        fprintf(stderr, "fatal: colour pipeline: %s\n", qPrintable(colour.error()));
        return 1;
    }
    FillController fill(colour);
    QObject::connect(&app,&QCoreApplication::aboutToQuit,&fill,&FillController::cancel);
    Engine engine;
    app.editor = &engine;
    QObject::connect(&fill,&FillController::applied,&engine,[&] {engine.docsChanged();engine.imageChanged();});
    SelectMask selectMask(colour);
    QObject::connect(&app,&QCoreApplication::aboutToQuit,&selectMask,&SelectMask::cancel);
    QObject::connect(&selectMask,&SelectMask::applied,&engine,[&] {engine.docsChanged();});
    ColorRange colorRange(colour);
    QObject::connect(&app,&QCoreApplication::aboutToQuit,&colorRange,&ColorRange::cancel);
    QObject::connect(&colorRange,&ColorRange::applied,&engine,[&] {engine.docsChanged();});
    RawController raw(colour);
    QObject::connect(&app,&QCoreApplication::aboutToQuit,&raw,&RawController::cancel);
    engine.loadPrefs();   // settings file is named above
    engine.loadRecentColours();
    ResourceSettings resources;
    resources.startMaintenance();
    QObject::connect(&engine,&Engine::docsChanged,&resources,[&] {
        if(!oma_docs_count())resources.refreshCache();
    },Qt::QueuedConnection);
    LayersModel layers;
    // Layer/channel/mask changes can halt the native foreground tool. Refresh
    // its controls after the model's queued update, outside engine signals.
    QObject::connect(&layers,&LayersModel::layersChanged,&engine,&Engine::tsSync);
    // the Brushes / Patterns / Gradients panels over the engine's
    // libraries (declared before the QML engine so they outlive it)
    ResourceModel brushLib(0), patternLib(1), gradientLib(2);
    ShapeLibrary shapeLib;engine.setShapeLibrary(&shapeLib);
    Typography typography;engine.typography=&typography;
    EditingWorkspace editing;
    HdrPreview hdrPreview;
    QObject::connect(&hdrPreview,&HdrPreview::unavailable,&engine,[&](const QString &reason){emit engine.message(1,"HDR",reason);});
    QObject::connect(&engine,&Engine::imageChanged,&hdrPreview,&HdrPreview::refresh);
    QObject::connect(&engine,&Engine::docsChanged,&hdrPreview,&HdrPreview::refresh);
    AssistController assist;
    LocalAiSetup aiSetup;
    QObject::connect(&assist, &AssistController::edited, &editing, &EditingWorkspace::edited);
    SelectionAssist selectionAssist;
    QObject::connect(&selectionAssist, &SelectionAssist::edited, &editing, &EditingWorkspace::edited);
    UpscaleController upscale;
    QObject::connect(&app, &QCoreApplication::aboutToQuit, &upscale, &UpscaleController::cancel);
    QObject::connect(&upscale, &UpscaleController::applied, &editing, &EditingWorkspace::edited);
    TextLibrary textLibrary(typography);
    Actions actions(editing,typography,textLibrary);engine.actions=&actions;
    AutomationStudio automation(actions);
    FrameTimeline timeline;
    QObject::connect(&engine,&Engine::docsChanged,&timeline,&FrameTimeline::checkDocument);
    if(app.arguments().size()==5 && app.arguments()[1]=="--action-worker") {
        const int result=ActionBatch::processFile(actions,app.arguments()[2],app.arguments()[3],app.arguments()[4]);
        oma_engine_shutdown();
        return result;
    }
    QObject::connect(&layers,&LayersModel::layersChanged,&actions,&Actions::observe);
    QObject::connect(&engine,&Engine::docsChanged,&actions,&Actions::observe,Qt::QueuedConnection);
    QObject::connect(&layers,&LayersModel::layersChanged,&editing,&EditingWorkspace::refresh);
    for(auto signal:{&Engine::docsChanged,&Engine::imageChanged,&Engine::textChanged})QObject::connect(&engine,signal,&editing,&EditingWorkspace::refresh);
    QObject::connect(&editing,&EditingWorkspace::edited,&engine,[&]{engine.docsChanged();engine.imageChanged();engine.textChanged();});
    QObject::connect(&actions,&Actions::edited,&engine,[&]{engine.docsChanged();engine.imageChanged();engine.textChanged();});

    for(auto signal:{&Engine::textChanged,&Engine::imageChanged,&Engine::textEditChanged,&Engine::docsChanged})
        QObject::connect(&engine,signal,&typography,&Typography::sync);
    QObject::connect(&typography,&Typography::edited,&engine,[&](const QString &plain){engine.setTextString(plain);});
    QObject::connect(&typography,&Typography::formatted,&engine,[&]{engine.textChanged();engine.docsChanged();});
    QObject::connect(&colour,&ColourPipeline::changed,&typography,&Typography::repaint);
    FontLibrary fontLib;
    fontLib.setGuard([&]() -> QString {
        if(fill.active() || engine.busy() || engine.filterActive() || oma_style_active())
            return QObject::tr("Finish the current operation before changing the font library.");
        return {};
    });
    QObject::connect(&fontLib,&FontLibrary::refreshed,&engine,&Engine::refreshFontList);
    QObject::connect(&fontLib,&FontLibrary::favouritesChanged,&engine,&Engine::fontFavouritesChanged);
    QObject::connect(&fontLib,&FontLibrary::documentChanged,&engine,[&]{engine.docsChanged();engine.imageChanged();engine.textChanged();});
    QObject::connect(&engine,&Engine::docsChanged,&fontLib,&FontLibrary::updateUsage);
    QObject::connect(&engine,&Engine::userDocumentOpened,&fontLib,&FontLibrary::offerMissing);

    DocumentActions documents([&](bool quitting) -> QString {
        if(quitting && fontLib.busy())return QObject::tr("Wait for the font operation to finish before quitting.");
        if(fill.active())return QObject::tr("Apply or cancel the fill preview first.");
        if(engine.busy())return QObject::tr("Wait for the current operation to finish.");
        if(engine.penActive() || oma_ts_edit_pending() || CanvasView::anyGestureActive())
            return QObject::tr("Finish or cancel the current canvas edit first.");
        if(engine.filterActive() || oma_style_active())return QObject::tr("Apply or cancel the open effect editor first.");
        if(quitting && (brushLib.hasDraft() || patternLib.hasDraft() || gradientLib.hasDraft()))
            return QObject::tr("Save or cancel the open resource editor before quitting.");
        engine.textEditFinished();return {};
    },[&] {engine.docsChanged();engine.imageChanged();});
    engine.setDocumentOpen([&](const QUrl &url) {return documents.openImage(url);});
    raw.installDeveloper();
    documents.setRawHandler([&](const QUrl &url,bool asLayers) {return raw.openFile(url,asLayers);});
    engine.setRawHandlers([&](const QUrl &url) {return raw.openFile(url,true);},[&](int layer) {return raw.editLayer(layer);});
    raw.setDevelopHandler([&](const QString &name,bool layer,const std::function<int()> &read) {
        return documents.developRaw(name,layer,read);
    });
    QTimer smartLinksTimer;
    smartLinksTimer.setInterval(1000);
    QObject::connect(&smartLinksTimer,&QTimer::timeout,&engine,[&] {
        if(!documents.active() && !fill.active() && !CanvasView::anyGestureActive())
            engine.smartPollLinks(true);
    });
    smartLinksTimer.start();
    SessionRecovery recovery(colour,[&]() -> QString {
        if(documents.active() || engine.busy() || oma_progress_active())return QObject::tr("Wait for the current operation to finish before saving or restoring recovery documents.");
        // An open pen stroke is recoverable work, not a blocker; a press whose
        // handles are still being pulled is. Tablet presses never reach
        // QGuiApplication::mouseButtons(), so the engine tracks its own.
        // An open filter or Layer Style session is recoverable work; a Fade
        // re-opens the undo stack, which is not.
        if(oma_pen_dragging() || oma_ts_pending_kind()==OMA_TS_PENDING_DRAG ||
           oma_fade_active() || CanvasView::anyGestureActive())
            return QObject::tr("Finish or cancel the current canvas edit before saving or restoring recovery documents.");
        return {};
    },[&] {engine.docsChanged();engine.imageChanged();});
    recovery.setPenTool([&] {engine.setTool(OMA_TOOL_PEN);return oma_tool_get()==OMA_TOOL_PEN;});
    recovery.setCropTool([&] {engine.setTool(OMA_TOOL_CROP);return oma_tool_get()==OMA_TOOL_CROP;});
    recovery.setTransformTool([&](int tool) {engine.setTool(tool);return oma_tool_get()==tool;});
    recovery.setEffectSession({
        [&](const QString &op,const QString &title) {return engine.filterBegin(op,title);},
        [&](int layer,int index) {return engine.filterEditExisting(layer,index);},
        [&] {engine.filterCancel();},
        [&](int page,int layer) {return engine.styleBegin(page,layer);},
        [&] {engine.styleEnd(false);}});
    documents.setSavePathGuard([&](const QUrl &url) {return recovery.savePathError(url);});
    const auto protectSources=[&documents](const QUrl &url) {return documents.destinationError(url);};
    ActionBatch batch(actions,protectSources);
    engine.setFileWriteGuard(protectSources);
    editing.setFileWriteGuard(protectSources);
    timeline.setFileWriteGuard(protectSources);
    QObject::connect(&engine,&Engine::docsChanged,&recovery,&SessionRecovery::reconcile);
    QObject::connect(&engine,&Engine::textEditChanged,&recovery,&SessionRecovery::reconcile);
    bool normalCloseApproved=false;
    // A refused close is the user pressing a button and apparently nothing
    // happening: the reason goes to the status bar, which is easy to miss and
    // impossible to read afterwards. Put it where it can be read afterwards.
    QObject::connect(&documents,&DocumentActions::blocked,&app,[](const QString &why) {
        qWarning("omaimage: the request was refused: %s", qPrintable(why));
    });
    QObject::connect(&documents,&DocumentActions::quitApproved,&app,[&] {normalCloseApproved=true;});
    QQmlApplicationEngine qml;
    // Windows: the QML plugins live in the MSYS2 tree the build links against
    // (ucrt64/share/qt6/qml), not next to the executable. windeployqt copies
    // them into build/core/qml, but a development run straight from the build
    // tree needs the import path explicitly. Append (never override) so a
    // QML_IMPORT_PATH set by the launcher still wins precedence.
    if (!qEnvironmentVariableIsEmpty("QML_IMPORT_PATH") || !qEnvironmentVariableIsEmpty("QML2_IMPORT_PATH")) {
        // Launcher already configured imports; leave them alone.
    } else {
        QString qmlDir;
        const QString exeDir = QCoreApplication::applicationDirPath();
        // A packaged bundle carries the QML plugin tree beside the executable
        // (windeployqt copies it to <exe>\qml); prefer that over the MSYS2
        // development locations.
        if (QDir(exeDir + QStringLiteral("/qml/QtQuick")).exists()) {
            qmlDir = QDir(exeDir + QStringLiteral("/qml")).absolutePath();
        } else {
            // build/core/omaimage.exe -> <msys2>/ucrt64/share/qt6/qml when the
            // toolchain sits at build/win/msys64 or a known toolkit location.
            for (const QString &candidate : {
                     exeDir + QStringLiteral("/../../build/win/msys64/ucrt64/share/qt6/qml"),
                     QStringLiteral("C:/msys64/ucrt64/share/qt6/qml"),
                     QStringLiteral("C:/Users/WDAGUtilityAccount/Desktop/toolkit/msys64/ucrt64/share/qt6/qml") }) {
                if (QDir(candidate).exists()) { qmlDir = QDir(candidate).absolutePath(); break; }
            }
        }
        if (!qmlDir.isEmpty()) {
            auto imports = qml.importPathList();
            imports.append(qmlDir);
            qml.setImportPathList(imports);
        }
    }
    qml.rootContext()->setContextProperty("OmaAssetPath",QUrl::fromLocalFile(
        omaResourcePath("assets",QStringLiteral(OMAIMAGE_QML_DIR "/../../assets"))).toString());
    qml.rootContext()->setContextProperty("Colour", &colour);
    qml.rootContext()->setContextProperty("Fill", &fill);
    qml.rootContext()->setContextProperty("ColorRange", &colorRange);
    qml.rootContext()->setContextProperty("SelectMask", &selectMask);
    qml.rootContext()->setContextProperty("Raw", &raw);
    qml.addImageProvider(QStringLiteral("rawpreview"),new RawPreviewProvider(&raw));
    qml.rootContext()->setContextProperty("Graphics", &graphics);
    qml.rootContext()->setContextProperty("HdrPreview", &hdrPreview);
    qml.rootContext()->setContextProperty("Resources", &resources);
    qml.rootContext()->setContextProperty("Documents", &documents);
    qml.rootContext()->setContextProperty("Recovery", &recovery);
    qml.rootContext()->setContextProperty("Engine", &engine);
    qml.rootContext()->setContextProperty("Layers", &layers);
    qml.addImageProvider(QStringLiteral("layerthumb"), new LayerThumbProvider);
    qml.rootContext()->setContextProperty("BrushLib", &brushLib);
    qml.rootContext()->setContextProperty("ShapeLib", &shapeLib);
    qml.rootContext()->setContextProperty("FontLib", &fontLib);
    qml.rootContext()->setContextProperty("Typography", &typography);
    qml.rootContext()->setContextProperty("Editing", &editing);
    qml.rootContext()->setContextProperty("Assist", &assist);
    qml.rootContext()->setContextProperty("AiSetup", &aiSetup);
    qml.rootContext()->setContextProperty("LocalSelection", &selectionAssist);
    qml.addImageProvider(QStringLiteral("selectionpreview"), new SelectionPreview(&selectionAssist));
    qml.rootContext()->setContextProperty("Upscale", &upscale);
    qml.addImageProvider(QStringLiteral("upscalepreview"), new UpscaleImages(&upscale));
    qml.rootContext()->setContextProperty("TextLibrary", &textLibrary);
    qml.rootContext()->setContextProperty("Actions", &actions);
    qml.rootContext()->setContextProperty("Automation", &automation);
    qml.rootContext()->setContextProperty("Timeline", &timeline);
    qml.rootContext()->setContextProperty("ActionBatch", &batch);
    qml.addImageProvider(QStringLiteral("fontpreview"),new FontPreviewProvider(&fontLib));
    qml.addImageProvider(QStringLiteral("shapes"),new ShapeThumbProvider(&shapeLib));
    qml.rootContext()->setContextProperty("PatternLib", &patternLib);
    qml.rootContext()->setContextProperty("GradientLib", &gradientLib);
    qml.addImageProvider(QStringLiteral("reslib"), new ResourceThumbProvider(&brushLib, &gradientLib, &patternLib));
    // a brush pick changes the brush size; a gradient pick turns the
    // library mode on — the options bar and Tool Options follow
    for (ResourceModel *m : { &brushLib, &patternLib, &gradientLib })
        QObject::connect(m, &ResourceModel::selected, &engine, &Engine::brushChanged);
    // Doc switch / open / close: the panel must show the new document's
    // stack (the engine's changed callback also fires, but queued —
    // this keeps the panel and canvas changing in the same frame).
    QObject::connect(&engine, &Engine::imageChanged,
                     &layers, &LayersModel::rebuild);
    if(sharedDevice)qml.setInitialProperties({{"visible",false}});
    qml.load(QUrl::fromLocalFile(omaResourcePath("qml/Main.qml",QStringLiteral(OMAIMAGE_QML_DIR "/Main.qml"))));
    if (qml.rootObjects().isEmpty()) return 1;
    if(auto *window=qobject_cast<QQuickWindow *>(qml.rootObjects().first())) {
        if(sharedDevice) {graphics.configureWindow(window);window->setVisible(true);}
        graphics.attach(window);
        // A renderer that fails after start-up ends the process through the
        // shared adapter's exit code; finishRendererRestart picks it up.
        oma::gpu::guardQuickWindow(window);
    }
    recovery.attachResources(brushLib,patternLib,gradientLib,qml.rootObjects().first());

    // every plain argument becomes a tab; the last one opened is current
    if (argc > 1 && argv[1][0] != '-')
        for (int i = 1; i < argc; i++) {
            // Other editors can hand us a file URI. A plain path may itself
            // contain # or %, so only decode an explicit file:// URL.
            const QString path=QString::fromUtf8(argv[i]);
            const auto url=path.startsWith("file://",Qt::CaseInsensitive) ? QUrl(path) : QUrl::fromLocalFile(path);
            engine.openForUser(url);
        }

    // Direct package installs and additional desktop users bypass bin/install.
    registerInstalledAgentSkill();
    recovery.start({},QSettings().value("recovery/enabled",true).toBool());
    // Relaunched after a renderer failure: the session the earlier process
    // handed over is restored before anything else happens.
    if(const QString handed=qEnvironmentVariable("OMAIMAGE_RESTORE_SESSION");!handed.isEmpty()) {
        qunsetenv("OMAIMAGE_RESTORE_SESSION");
        restoreHandedSession(recovery,qml.rootObjects().first(),handed);
    } else if (recovery.sessions().isEmpty() && !oma_docs_count()) {
        aiSetup.offerOnStartup();
    }
    int rc = app.exec();
    if(rc==oma::gpu::QuickSoftwareRestart) {fill.cancel();return finishRendererRestart(rc,recovery,argc,argv);}
    if(rc==0 && normalCloseApproved)recovery.finishCleanly();
    fill.cancel();oma_engine_shutdown();
    return rc;
}

#include "main.moc"
