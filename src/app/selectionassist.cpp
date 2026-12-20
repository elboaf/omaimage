#include "processcontain.h"
#include "selectionassist.h"
#include "sam3worker.h"
#include "../core/assist.h"
#include "../core/segmentmodel.h"
#include <QCoreApplication>
#include <QFileInfo>
#include <QImageReader>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPainter>
#include <QPainterPath>
#include <QProcess>
#include <QSettings>
#include <QTemporaryDir>
#include <QTimer>
#include <algorithm>
#include <cmath>

using namespace oma::core::assist;

namespace {
struct Stroke {
    QPainterPath path;
    double radius;
    bool exclude;
    void paint(QImage &mask, bool antialias = true) const {
        QPainter painter(&mask);
        painter.setRenderHint(QPainter::Antialiasing, antialias);
        const QColor colour = exclude ? Qt::black : Qt::white;
        painter.setPen(QPen(colour, radius * 2, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
        if (!path.isEmpty()) painter.drawPath(path);
        else painter.drawPoint(path.currentPosition());
    }
};

bool hasCoverage(const QImage &mask, uchar minimum) {
    for (int y = 0; y < mask.height(); ++y) {
        const auto *line = mask.constScanLine(y);
        if (std::any_of(line, line + mask.width(), [minimum](uchar a) { return a >= minimum; })) return true;
    }
    return false;
}

// Each area has independent SAM prompts and hand corrections. Only the
// active area is sent to the worker, which keeps the same photo embedding.
struct Area {
    QImage mask;
    // Keep the binary prediction at one bit per pixel. Every edge edit
    // starts here, so dragging a slider back restores the same pixels.
    QImage outline;
    int radius = 0;
    double shift = 0, feather = 0;
    bool customEdges = false;
    QList<Stroke> detail;
    QString description;
    QJsonArray points, boxes;
    QList<Stroke> corrections;
    bool inverted = false;
    bool hasEdges() const { return radius || shift || feather || !detail.empty(); }
    bool cleanable() const { return !mask.isNull() && !outline.isNull() && !inverted && feather == 0; }
    QImage removal(int margin) const {
        if (!margin || !cleanable()) return mask;
        QImage padded = mask.copy();
        if (padded.isNull()) return {};
        // Do not grow a manually added patch or fill a hand-painted
        // exclusion. Keep the touched pixels at their exact opacity.
        for (const auto &stroke : corrections)
            Stroke{stroke.path, stroke.radius + 1, true}.paint(padded, false);
        if (!oma::selection::expandForDelete(padded.bits(), padded.width(), padded.height(),
                                              int(padded.bytesPerLine()), margin)) return {};
        for (const auto &stroke : corrections)
            Stroke{stroke.path, stroke.radius + 1, true}.paint(padded, false);
        if (!corrections.isEmpty()) {
            for (int y = 0; y < mask.height(); ++y) {
                const auto *src = mask.constScanLine(y);
                auto *dst = padded.scanLine(y);
                for (int x = 0; x < mask.width(); ++x) dst[x] = std::max(dst[x], src[x]);
            }
        }
        return padded;
    }
    void dropEmptyMask() { if (!hasCoverage(mask, 128)) mask = {}; }
};

struct Draft {
    QList<Area> areas{Area{}};
    int active = 0;
    int deleteMargin = 2;
    bool keepSelection = false;
    const Area &selected() const { return areas.at(active); }

    QImage combined(QImage result = {}, const QRect &region = {}, int margin = 0) const {
        // Match the editor's Add to Selection operation. Adding an area
        // twice must not increase the opacity of soft edges.
        for (const auto &area : areas) {
            if (area.mask.isNull()) continue;
            const auto mask = area.removal(margin);
            if (mask.isNull()) return {};
            if (result.isNull()) {
                result = region.isNull() ? mask : mask.copy(region);
                continue;
            }
            const int width = result.width(), height = result.height();
            for (int y = 0; y < height; ++y) {
                auto *dst = result.scanLine(y);
                const auto *src = mask.constScanLine(region.y() + y) + region.x();
                for (int x = 0; x < width; ++x) dst[x] = std::max(dst[x], src[x]);
            }
        }
        return result;
    }
};

bool unit(double value) {
    return std::isfinite(value) && value >= 0 && value <= 1;
}
} // namespace

struct SelectionAssist::State {
    QProcess worker;
    Sam3Worker sam3;
    bool available = false, preferSam3 = true, fellBack = false;
    bool accelerating = false, locating = false;
    QTimer timer;
    std::unique_ptr<QTemporaryDir> dir;
    Input input;
    QImage photo, view, deleteView;
    int previewMode = 0;
    quint64 serial = 0;
    QString action, operation, error;
    // Qualify once per editor session. Never retain the photo, embedding
    // or a verdict across restarts or driver changes.
    QString device = "check", backend;
    bool attemptingGpu = false;
    QByteArray diagnostic;
    Draft current;
    Area pending;
    QList<Draft> history;

    bool idle() const { return dir && operation.isEmpty(); }

    void shutdown(bool keepWeights = false) {
        operation.clear();
        timer.stop();
        pending = {};
        if (keepWeights && !accelerating) sam3.releasePhoto();
        else sam3.shutdown();
        accelerating = locating = false;
        if (worker.state() != QProcess::NotRunning) {
            // The selection worker is a single native process with no children.
            worker.kill();
            worker.waitForFinished(1500);
        }
    }
    int maskBytes() const { return std::max(1, ((input.width + 3) & ~3) * input.height); }
    int fineRadius() const { return std::clamp(std::max(input.width, input.height) / 80, 8, 32); }
    void accept(Draft draft) {
        // Unchanged areas and repeated edits of one prediction share their
        // pixels. Budget for a whole new mask and packed prediction per edit.
        const int prediction = ((input.width + 31) / 32) * 4 * input.height;
        const int limit = std::clamp(96 * 1024 * 1024 / (maskBytes() + prediction), 1, 20);
        if (history.size() >= limit) history.removeFirst();
        history.append(std::move(current));
        current = std::move(draft);
    }
    void replaceArea(Area area) {
        auto draft = current;
        draft.areas[draft.active] = std::move(area);
        accept(std::move(draft));
    }
};

SelectionAssist::SelectionAssist(QObject *parent) : QObject(parent), state(std::make_unique<State>()) {
    auto &s = *state;
    s.timer.setSingleShot(true);
    containProcess(&s.worker);
    connect(&s.timer, &QTimer::timeout, this, [this] {
        if (state->accelerating) return fallback();
        state->shutdown();
        fail(tr("Selection timed out. Try another point or box."));
    });
    connect(&s.worker, &QProcess::readyReadStandardError, this, [this] {
        state->diagnostic = (state->diagnostic + state->worker.readAllStandardError().right(1024)).right(1024);
    });
    connect(&s.worker, &QProcess::readyReadStandardOutput, this, [this] { receive(false); });
    connect(&s.sam3, &QProcess::readyReadStandardOutput, this, [this] { receive(true); });
    connect(&s.sam3, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
        if (state->accelerating && error == QProcess::FailedToStart) fallback();
    });
    connect(&s.sam3, &QProcess::finished, this, [this] {
        if (state->accelerating) fallback();
    });
    connect(&s.worker, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
        if (running() && !state->accelerating && error == QProcess::FailedToStart)
            fail(tr("Cannot start the local selection worker."));
    });
    connect(&s.worker, &QProcess::finished, this, [this](int, QProcess::ExitStatus status) {
        if (!running() || state->accelerating) return;
        if (status == QProcess::CrashExit && state->attemptingGpu && !refining()) {
            // Keep the draft intact if a driver exits outside normal ORT
            // error handling. Retry this exact request once on CPU.
            state->device = "cpu";
            const QString operation = state->operation;
            state->operation.clear();
            issue(operation);
            return;
        }
        const auto message = QString::fromUtf8(state->diagnostic).simplified().right(320);
        fail(message.isEmpty() ? tr("The selection worker stopped. Please retry.") : message);
    });
}

SelectionAssist::~SelectionAssist() {
    state->shutdown();
}
bool SelectionAssist::running() const { return !state->operation.isEmpty(); }
bool SelectionAssist::ready() const {
    const auto &areas = state->current.areas;
    return std::any_of(areas.cbegin(), areas.cend(), [](const Area &a) { return !a.mask.isNull(); });
}
bool SelectionAssist::canUndo() const { return !state->history.isEmpty(); }
int SelectionAssist::areaCount() const { return state->dir ? int(state->current.areas.size()) : 0; }
int SelectionAssist::activeArea() const { return state->current.active; }
bool SelectionAssist::areaReady() const { return !state->current.selected().mask.isNull(); }
int SelectionAssist::areaLimit() const { return std::min(32, 256 * 1024 * 1024 / state->maskBytes()); }
bool SelectionAssist::hasSelection() const { return !state->input.mask.empty(); }
bool SelectionAssist::keepSelection() const { return state->current.keepSelection; }
QString SelectionAssist::error() const { return state->error; }
QString SelectionAssist::backend() const { return state->backend; }
bool SelectionAssist::sam3Installed() const { return state->available; }
void SelectionAssist::refreshModels() {
    if (state->available || !state->idle() || !Sam3Worker::installed()) return;
    // Keep every point, brush correction and area in the open draft.
    state->available = true;
    emit changed();
}
bool SelectionAssist::useSam3() const { return state->available && state->preferSam3 && !state->fellBack; }
bool SelectionAssist::sam3Fallback() const { return state->fellBack; }
bool SelectionAssist::refining() const { return state->operation == "refine"; }
int SelectionAssist::edgeRadius() const { return state->current.selected().radius; }
double SelectionAssist::edgeShift() const { return state->current.selected().shift; }
double SelectionAssist::feather() const { return state->current.selected().feather; }
bool SelectionAssist::hasEdgeBrush() const { return !state->current.selected().detail.empty(); }
int SelectionAssist::previewMode() const { return state->previewMode; }
int SelectionAssist::deleteMargin() const { return state->current.deleteMargin; }
bool SelectionAssist::canCleanDelete() const {
    const auto &areas = state->current.areas;
    return state->action != "sky" && std::any_of(areas.cbegin(), areas.cend(), [](const Area &a) { return a.cleanable(); });
}

void SelectionAssist::setDeleteMargin(int pixels) {
    auto &s = *state;
    if (!s.idle() || !canCleanDelete() || pixels < 0 || pixels > 8 || pixels == deleteMargin()) return;
    auto draft = s.current;
    draft.deleteMargin = pixels;
    s.accept(std::move(draft));
    display();
}

void SelectionAssist::setPreviewMode(int mode) {
    auto &s = *state;
    if (!s.idle() || mode < 0 || mode > 4 || mode == s.previewMode) return;
    s.previewMode = mode;
    display(false);
}
QString SelectionAssist::description() const { return state->current.selected().description; }

void SelectionAssist::setUseSam3(bool enabled) {
    auto &s = *state;
    if (!s.idle() || !s.available || enabled == useSam3()) return;
    s.preferSam3 = enabled;
    s.fellBack = false;
    s.backend.clear();
    s.error.clear();
    if (!enabled) s.sam3.shutdown();
    emit changed();
}
QString SelectionAssist::preview() const {
    return state->view.isNull() ? QString() : QStringLiteral("image://selectionpreview/%1").arg(state->serial);
}
QSize SelectionAssist::sourceSize() const { return {state->input.width, state->input.height}; }
QImage SelectionAssist::image() const { return state->view; }

// The fit preview is bounded. At high zoom send only the visible crop of
// the original composite and full-resolution masks to the scene graph.
QImage SelectionAssist::detail(const QRect &region) const {
    const auto &in = state->input;
    if (!state->dir || !region.isValid() || region.width() > 2048 || region.height() > 1600 ||
        !QRect(QPoint(), sourceSize()).contains(region)) return {};
    if (in.rgba.empty()) return render(state->photo.copy(region), region);
    const QImage source(in.rgba.data(), in.width, in.height, in.width * 4, QImage::Format_RGBA8888);
    return render(source.copy(region).convertToFormat(QImage::Format_RGBA8888_Premultiplied), region);
}

QImage SelectionPreview::requestImage(const QString &id, QSize *size, const QSize &) {
    const auto parts = id.split('/');
    auto image = parts.size() == 5 ? controller->detail({parts[1].toInt(), parts[2].toInt(),
                                                       parts[3].toInt(), parts[4].toInt()}) : controller->image();
    if (size) *size = image.size();
    return image;
}

QVariantList SelectionAssist::points() const { return state->current.selected().points.toVariantList(); }
QVariantList SelectionAssist::boxes() const { return state->current.selected().boxes.toVariantList(); }

void SelectionAssist::cancel() {
    auto &s = *state;
    s.shutdown(true);
    s.dir.reset();
    s.input = {};
    s.current = {};
    s.history.clear();
    s.deleteView = s.view = s.photo = {};
    s.previewMode = 0;
    s.error.clear();
    s.backend.clear();
    s.action.clear();
    emit changed();
}

void SelectionAssist::fail(const QString &message) {
    auto &s = *state;
    s.timer.stop();
    s.accelerating = s.locating = false;
    s.operation.clear();
    s.pending = {};
    s.error = message;
    emit changed();
}

void SelectionAssist::stop() {
    if (!running()) return;
    state->shutdown();
    fail(tr("Stopped. Your previous preview is unchanged."));
}

void SelectionAssist::begin(const QString &action) {
    open(action, true);
}

void SelectionAssist::beginBatch(const QString &action, bool preferSam3) {
    state->preferSam3 = preferSam3;
    open(action, false);
}

bool SelectionAssist::loadMask(const QImage &mask) {
    auto &s = *state;
    if (!s.idle() || mask.isNull() || mask.size() != sourceSize() ||
        mask.format() != QImage::Format_Grayscale8 || !hasCoverage(mask, 1)) return false;
    Area area;
    // Unlike a fresh prediction, a file may already have soft edges.
    area.mask = area.outline = mask;
    s.replaceArea(std::move(area));
    display();
    return true;
}

QImage SelectionAssist::combinedMask(bool removal) const {
    if (!state->idle() || !ready()) return {};
    return state->current.combined({}, {}, removal && canCleanDelete() ? deleteMargin() : 0);
}

void SelectionAssist::open(const QString &action, bool warmup) {
    cancel();
    const QMap<QString, Task> tasks{{"subject", Task::Subject}, {"people", Task::People}, {"animal", Task::Animal},
                                    {"sky", Task::Sky}, {"object", Task::Object}};
    if (!tasks.contains(action)) return fail(tr("Unknown selection."));
    auto &s = *state;
    std::string why;
    if (!capture(tasks.value(action), s.input, why)) return fail(QString::fromStdString(why));
    auto dir = std::make_unique<QTemporaryDir>();
    const QImage source(s.input.rgba.data(), s.input.width, s.input.height, s.input.width * 4, QImage::Format_RGBA8888);
    if (!dir->isValid() || !source.save(dir->filePath("source.ppm"), "PPM")) {
        s.input = {};
        return fail(tr("Cannot prepare a private selection preview."));
    }
    if (source.width() > 1600 || source.height() > 1200) {
        const auto fit = source.size().scaled(1600, 1200, Qt::KeepAspectRatio).expandedTo({1, 1});
        s.photo = source.scaled(fit, Qt::IgnoreAspectRatio, Qt::SmoothTransformation)
                      .convertToFormat(QImage::Format_RGBA8888_Premultiplied);
    } else {
        s.photo = source.convertToFormat(QImage::Format_RGBA8888_Premultiplied);
        s.input.rgba.clear();
        s.input.rgba.shrink_to_fit();
    }
    s.dir = std::move(dir);
    s.action = action;
    s.available = Sam3Worker::installed();
    display();
    if (action != "object") detect();
    // Import and verify the local model while the user positions the pointer
    // or types. No image goes to the helper until the first actual request.
    else if (warmup && useSam3()) s.sam3.prepare();
}

void SelectionAssist::addArea() {
    auto &s = *state;
    if (!s.idle() || !areaReady() || areaCount() >= areaLimit()) return;
    auto draft = s.current;
    draft.active = areaCount();
    draft.areas.append(Area{});
    s.accept(std::move(draft));
    display();
}

void SelectionAssist::selectArea(int index) {
    auto &s = *state;
    if (!s.idle() || index < 0 || index >= areaCount() || index == activeArea()) return;
    s.current.active = index;
    display();
}

void SelectionAssist::removeArea() {
    auto &s = *state;
    if (!s.idle() || areaCount() < 2) return;
    auto draft = s.current;
    draft.areas.removeAt(draft.active);
    draft.active = std::min(draft.active, int(draft.areas.size()) - 1);
    s.accept(std::move(draft));
    display();
}

void SelectionAssist::setKeepSelection(bool keep) {
    auto &s = *state;
    if (!s.idle() || !hasSelection() || keep == keepSelection()) return;
    auto draft = s.current;
    draft.keepSelection = keep;
    s.accept(std::move(draft));
    display();
}

void SelectionAssist::issue(const QString &operation) {
    auto &s = *state;
    if (!s.idle()) return;
    s.error.clear();
    s.operation = operation;
    s.timer.start(120000);
    s.accelerating = useSam3() && (operation == "mask" || operation == "guided" || operation == "text");
    s.locating = useSam3() && !s.accelerating && operation != "refine";
    QJsonObject request{{"action", operation}, {"points", s.pending.points}, {"boxes", s.pending.boxes}};
    if (s.accelerating) {
        request["text"] = s.pending.description;
        const auto line = QJsonDocument(request).toJson(QJsonDocument::Compact) + '\n';
        if (!s.sam3.request(s.dir->filePath("source.ppm"), line)) return fallback();
        emit changed();
        return;
    }
    if (s.locating) request["locate"] = true;
    if (refining()) {
        const auto &area = s.pending;
        request["radius"] = area.radius;
        request["shift"] = area.inverted ? -area.shift : area.shift;
        request["feather"] = area.feather;
        request["brushRadius"] = area.detail.empty() ? 0 : std::clamp(2 * area.radius, s.fineRadius(), 48);
    }
    QFile::remove(s.dir->filePath("result.pgm"));
    if (s.worker.state() == QProcess::NotRunning) {
        s.diagnostic.clear();
        const auto preference = qEnvironmentVariable("OMA_GPU_BACKEND", QSettings().value("performance/gpu", "auto").toString());
        s.attemptingGpu = preference.toLower() != "cpu" && s.device != "cpu";
        auto environment = QProcessEnvironment::systemEnvironment();
        environment.insert("OMAIMAGE_SAM_DEVICE", s.attemptingGpu ? s.device : "cpu");
        s.worker.setProcessEnvironment(environment);
        s.worker.setWorkingDirectory(s.dir->path());
        s.worker.start(QCoreApplication::applicationFilePath(), {"--selection-worker"});
    }
    const auto bytes = QJsonDocument(request).toJson(QJsonDocument::Compact) + '\n';
    if (s.worker.write(bytes) != bytes.size()) {
        s.shutdown();
        return fail(tr("Cannot send the selection to the worker."));
    }
    emit changed();
}

void SelectionAssist::fallback() {
    auto &s = *state;
    if (!s.accelerating) return;
    s.accelerating = false;
    s.timer.stop();
    s.sam3.shutdown();
    // Avoid repeating a failed load for every area or document. The model
    // menu lets the user retry immediately, or a fresh session retries it.
    s.fellBack = true;
    s.backend.clear();
    // SAM 2.1 cannot interpret a description. Never substitute an unrelated
    // point mask for a text selection, or discard the existing draft.
    if (!s.pending.description.isEmpty())
        return fail(tr("Text selection needs SAM 3. Your preview is unchanged."));
    const auto operation = s.operation == "guided" ? QStringLiteral("brush") : s.operation;
    if (operation == "brush") s.pending.boxes = {};
    s.operation.clear();
    issue(operation);
}

void SelectionAssist::describe(const QString &text) {
    auto &s = *state;
    if (!s.idle()) return;
    if (!useSam3()) return fail(tr("Select SAM 3 to search by description."));
    const QString prompt = text.simplified();
    if (prompt.isEmpty() || prompt.size() > 128)
        return fail(tr("Enter a short description, such as red car."));
    s.pending = {};
    s.pending.description = prompt;
    issue("text");
}

void SelectionAssist::detect() {
    if (!state->idle() || state->action == "object") return;
    state->pending = {};
    issue(state->action);
}

void SelectionAssist::receive(bool fromSam3) {
    auto &s = *state;
    QProcess &process = fromSam3 ? static_cast<QProcess &>(s.sam3) : s.worker;
    if (!running() || s.accelerating != fromSam3 || !process.canReadLine()) return;
    const auto reply = QJsonDocument::fromJson(process.readLine(32769)).object();
    s.timer.stop();
    if (fromSam3) {
        if (!reply.contains("ok") && !reply.contains("error")) return fallback();
        s.backend = reply["backend"].toString();
        if (s.backend != "CUDA" && s.backend != "XPU" && s.backend != "ROCm" && s.backend != "CPU") return fallback();
    } else if (!s.locating && s.operation != "refine") {
        s.backend = reply["backend"].toString();
        if (s.attemptingGpu && !s.backend.isEmpty()) s.device = s.backend == "Vulkan" ? "verified" : "cpu";
    }
    if (!reply["ok"].toBool())
        return fail(reply["error"].toString(tr("Could not read the selection worker response.")));
    if (fromSam3 && reply["ignoredBox"].toBool()) s.pending.boxes = {};
    if (!fromSam3 && s.operation != "refine") {
        s.pending.points = reply["points"].toArray();
        s.pending.boxes = reply["boxes"].toArray();
        if (s.locating) {
            const bool brush = s.operation == "brush";
            s.operation.clear();
            return issue(brush ? "guided" : "mask");
        }
    }
    const QFileInfo file(fromSam3 ? s.sam3.resultPath() : s.dir->filePath("result.pgm"));
    QImageReader reader(file.absoluteFilePath(), "pgm");
    reader.setAutoDetectImageFormat(false);
    if (file.isSymLink() || !file.isFile() || file.size() > 32000128 ||
        reader.size() != QSize(s.input.width, s.input.height)) {
        if (fromSam3) return fallback();
        return fail(tr("The mask does not match the source image."));
    }
    auto mask = reader.read().convertToFormat(QImage::Format_Grayscale8);
    if (mask.isNull() && fromSam3) return fallback();
    s.accelerating = false;
    if (mask.isNull()) return fail(tr("Cannot read the selection mask."));
    if (!refining()) {
        s.pending.outline = mask.convertToFormat(QImage::Format_Mono, Qt::ThresholdDither);
        if (s.pending.outline.isNull()) return fail(tr("Cannot keep the original outline."));
        if (!s.pending.customEdges)
            s.pending.radius = fromSam3 ? std::clamp(std::max(s.input.width, s.input.height) / 240, 4, 16) : 0;
        if (s.pending.hasEdges()) {
            s.operation.clear();
            return updateEdges();
        }
    }
    finishArea(std::move(mask));
}

void SelectionAssist::finishArea(QImage mask) {
    auto &s = *state;
    if (!s.pending.outline.isNull()) {
        // Hand-painted corrections always win over inferred coverage.
        for (const auto &stroke : std::as_const(s.pending.corrections)) stroke.paint(mask);
    }
    if (s.pending.inverted) mask.invertPixels();
    s.pending.mask = std::move(mask);
    s.pending.dropEmptyMask();
    if (s.pending.mask.isNull()) return fail(refining() ? tr("The area disappeared. Try a smaller shift or feather.")
                                                       : tr("The selection is empty. Try a different point."));
    s.replaceArea(std::move(s.pending));
    s.operation.clear();
    display();
}

QImage SelectionAssist::render(QImage view, const QRect &region) const {
    const auto &s = *state;
    if (view.isNull()) return {};
    if (ready() || keepSelection()) {
        const auto scaled = [&](const QImage &mask) {
            if (mask.isNull() || mask.size() == view.size()) return mask;
            return mask.scaled(view.size(), Qt::IgnoreAspectRatio, Qt::SmoothTransformation)
                       .convertToFormat(QImage::Format_Grayscale8);
        };
        // A read-only view makes Qt detach on the first write, leaving the
        // original selection intact for switching the option off and on.
        const auto &in = s.input;
        QImage base = keepSelection()
            ? QImage(in.mask.data(), in.width, in.height, in.width, QImage::Format_Grayscale8) : QImage{};
        if (!region.isNull() && !base.isNull()) base = base.copy(region);
        const auto mask = scaled(s.deleteView.isNull() ? s.current.combined(std::move(base), region)
                                 : region.isNull() ? s.deleteView : s.deleteView.copy(region));
        if (mask.isNull()) return {};
        // Keep the whole photo visible while placing a new area. The other
        // views show the exact union which Apply will use, without the tint.
        if (s.previewMode && areaReady()) {
            for (int y = 0; y < view.height(); ++y) {
                auto *p = view.scanLine(y);
                const auto *alpha = mask.constScanLine(y);
                for (int x = 0; x < view.width(); ++x, p += 4) {
                    const int a = alpha[x];
                    for (int c = 0; c < 3; ++c) {
                        if (s.previewMode == 1 || s.previewMode == 4) p[c] = a;
                        else if (s.previewMode == 2) p[c] = (p[c] * a + 127) / 255;
                        else p[c] = 255 - ((p[3] - p[c]) * a + 127) / 255;
                    }
                    p[3] = 255;
                }
            }
            return view;
        }
        const auto &selected = s.current.selected().mask;
        const auto active = areaCount() == 1 && !keepSelection() ? mask
                           : region.isNull() ? scaled(selected) : selected.copy(region);
        QImage tint(mask.size(), QImage::Format_RGBA8888);
        const int width = tint.width(), height = tint.height();
        for (int y = 0; y < height; ++y) {
            auto *p = tint.scanLine(y);
            const auto *line = mask.constScanLine(y);
            const auto *editing = active.isNull() ? nullptr : active.constScanLine(y);
            for (int x = 0; x < width; ++x) {
                const bool here = editing && editing[x] >= line[x];
                *p++ = here ? 0 : 255;
                *p++ = here ? 202 : 177;
                *p++ = here ? 255 : 42;
                *p++ = line[x] * 55 / 100;
            }
        }
        QPainter painter(&view);
        painter.drawImage(0, 0, tint.convertToFormat(view.format()));
    }
    return view;
}

void SelectionAssist::display(bool clearError) {
    auto &s = *state;
    if (clearError) s.error.clear();
    s.deleteView = {};
    if (s.previewMode == 4 && areaReady() && canCleanDelete() && deleteMargin()) {
        const auto &in = s.input;
        const auto base = keepSelection()
            ? QImage(in.mask.data(), in.width, in.height, in.width, QImage::Format_Grayscale8) : QImage{};
        s.deleteView = s.current.combined(base, {}, deleteMargin());
        if (s.deleteView.isNull()) s.error = tr("Cannot preview the Delete margin. Try a smaller image.");
    }
    s.view = render(s.photo);
    ++s.serial;
    emit changed();
}

void SelectionAssist::point(double x, double y, bool exclude) {
    stroke({QVariant::fromValue(QVariantList{x, y})}, .005, exclude, true);
}

void SelectionAssist::box(double x0, double y0, double x1, double y1) {
    auto &s = *state;
    if (!s.idle() || !unit(x0) || !unit(y0) || !unit(x1) || !unit(y1)) return;
    if (std::abs(x1 - x0) < .002 || std::abs(y1 - y0) < .002) return fail(tr("Draw a wider box around the object."));
    s.pending = {};
    s.pending.boxes.append(QJsonArray{std::min(x0, x1), std::min(y0, y1), std::max(x0, x1), std::max(y0, y1)});
    issue("mask");
}

void SelectionAssist::stroke(const QVariantList &path, double radius, bool exclude, bool smart, bool edge) {
    auto &s = *state;
    if (!s.idle() || path.isEmpty() || path.size() > 4096 || !unit(radius) || radius <= 0 || radius > .25) return;
    const int w = s.input.width, h = s.input.height;
    QPainterPath line;
    for (int i = 0; i < path.size(); ++i) {
        const auto pair = path[i].toList();
        if (pair.size() != 2) return;
        bool xOk, yOk;
        const double x = pair[0].toDouble(&xOk), y = pair[1].toDouble(&yOk);
        if (!xOk || !yOk || !unit(x) || !unit(y)) return;
        if (i == 0) line.moveTo(x * w, y * h);
        else line.lineTo(x * w, y * h);
    }
    const auto &active = s.current.selected();
    auto next = active;
    const double r = std::max(.75, radius * std::max(w, h));
    if (edge) {
        if (!areaReady() || (exclude && next.detail.empty())) return;
        if (next.detail.size() >= 256) return fail(tr("Reset edges or undo a stroke before brushing more detail."));
        next.detail.append({line, r, exclude});
        s.pending = std::move(next);
        return updateEdges();
    }
    if (!smart) {
        if (!areaReady() && exclude) return fail(tr("Paint this area before erasing."));
        if (next.corrections.size() >= 256) return fail(tr("Undo or clear this area before painting more strokes."));
        if (next.mask.isNull()) {
            next.mask = QImage(w, h, QImage::Format_Grayscale8);
            next.mask.fill(0);
        }
        Stroke correction{line, r, exclude};
        correction.paint(next.mask);
        // Store paint in the original orientation so later SAM prompts
        // preserve hand corrections even across an inversion.
        correction.exclude ^= next.inverted;
        next.corrections.append(correction);
        next.dropEmptyMask();
        s.replaceArea(std::move(next));
        return display();
    }

    // As in OmaRAW, sample a scribble by distance rather than event count.
    // Covering a contrary prompt removes it. A stroke and all the points
    // it adds are one local undo step.
    const int label = exclude != next.inverted ? 0 : 1;
    QPainterPathStroker stroker;
    stroker.setWidth(r * 2);
    stroker.setJoinStyle(Qt::RoundJoin);
    stroker.setCapStyle(Qt::RoundCap);
    auto covered = stroker.createStroke(line);
    if (line.isEmpty()) covered.addEllipse(line.currentPosition(), r, r);
    auto pixel = [w, h](const QJsonArray &p) { return QPointF(p[0].toDouble() * w, p[1].toDouble() * h); };
    for (int i = next.points.size() - 1; i >= 0; --i) {
        const auto p = next.points[i].toArray();
        if (p[2].toInt() != label && covered.contains(pixel(p))) next.points.removeAt(i);
    }
    const double length = line.length();
    // A dense row of points can bias SAM towards a narrow fragment of
    // the subject. Keep the first stroke sparse enough to infer the whole.
    const int count = std::clamp(int(std::ceil(length / std::max(2., 2 * r))) + 1, 1, 4);
    for (int i = 0; i < count; ++i) {
        const auto pos = count == 1 ? line.currentPosition() : line.pointAtPercent(line.percentAtLength(length * i / (count - 1)));
        bool nearby = false;
        for (const auto &entry : std::as_const(next.points)) {
            const auto p = entry.toArray();
            nearby |= p[2].toInt() == label && QLineF(pos, pixel(p)).length() < r * .5;
        }
        if (!nearby) next.points.append(QJsonArray{pos.x() / w, pos.y() / h, label});
    }
    if (next.points.size() + next.boxes.size() > 64) return fail(tr("Too many points. Undo a step or clear this area."));
    if (!next.description.isEmpty() && !useSam3())
        return fail(tr("Use SAM 3 to refine this description, paint the mask, or draw a new box."));
    if (next.description.isEmpty() && next.boxes.isEmpty() && std::none_of(next.points.cbegin(), next.points.cend(),
                                             [](const auto &p) { return p.toArray()[2].toInt() == 1; })) {
        if (!areaReady()) return fail(tr("Click or paint inside the object first."));
        if (active.points.isEmpty()) return fail(tr("Use the paint brush to erase part of a painted selection."));
        s.replaceArea({});
        return display();
    }
    s.pending = std::move(next);
    const bool firstBrush = count > 1 && active.description.isEmpty() && active.boxes.isEmpty() && active.points.isEmpty();
    issue(firstBrush ? "brush" : "mask");
}

void SelectionAssist::refine() {
    adjustEdges(state->fineRadius(), edgeShift(), feather());
}

void SelectionAssist::adjustEdges(int radius, double shift, double feather) {
    auto &s = *state;
    if (!s.idle() || !areaReady() || radius < 0 || radius > 32 || !std::isfinite(shift) || std::abs(shift) > 8 ||
        !std::isfinite(feather) || feather < 0 || feather > 8) return;
    if (radius == edgeRadius() && shift == edgeShift() && feather == this->feather()) return;
    s.pending = s.current.selected();
    s.pending.radius = radius;
    s.pending.shift = shift;
    s.pending.feather = feather;
    s.pending.customEdges = true;
    updateEdges();
}

void SelectionAssist::resetEdges() {
    auto &s = *state;
    if (!s.idle() || !areaReady() || !s.current.selected().hasEdges()) return;
    s.pending = s.current.selected();
    s.pending.radius = 0;
    s.pending.shift = s.pending.feather = 0;
    s.pending.detail.clear();
    s.pending.customEdges = true;
    updateEdges();
}

void SelectionAssist::updateEdges() {
    auto &s = *state;
    auto &area = s.pending;
    QImage source;
    if (area.outline.isNull()) {
        // A paint-only draft has no AI prediction. Its original is the
        // recorded sequence of strokes, before inversion or edge settings.
        source = QImage(s.input.width, s.input.height, QImage::Format_Grayscale8);
        source.fill(0);
        for (const auto &stroke : std::as_const(area.corrections)) stroke.paint(source);
    } else source = area.outline.convertToFormat(QImage::Format_Grayscale8);
    if (source.isNull()) return fail(tr("Cannot prepare the mask for edge refinement."));
    if (!area.detail.empty()) {
        QImage brush(source.size(), QImage::Format_Grayscale8);
        if (brush.isNull()) return fail(tr("Cannot prepare the edge brush."));
        brush.fill(0);
        // Rasterize the brush footprint first, then soften it once in the
        // worker. Erasing the same stroke leaves no double-blended fringe.
        for (const auto &stroke : std::as_const(area.detail)) stroke.paint(brush, false);
        if (!hasCoverage(brush, 1)) area.detail.clear();
        else if (!brush.save(s.dir->filePath("detail.pgm"), "PGM"))
            return fail(tr("Cannot prepare the edge brush."));
    }
    if (!area.hasEdges()) return finishArea(std::move(source));
    if (!source.save(s.dir->filePath("current.pgm"), "PGM"))
        return fail(tr("Cannot prepare the mask for edge refinement."));
    issue("refine");
}

void SelectionAssist::invert() {
    auto &s = *state;
    if (!s.idle() || !areaReady()) return;
    auto next = s.current.selected();
    next.mask.invertPixels();
    next.inverted = !next.inverted;
    next.shift = -next.shift;
    next.dropEmptyMask();
    if (next.mask.isNull()) next = {};
    s.replaceArea(std::move(next));
    display();
}

void SelectionAssist::undo() {
    if (!state->idle() || !canUndo()) return;
    state->current = state->history.takeLast();
    display();
}

void SelectionAssist::clear() {
    if (!state->idle()) return;
    const auto &area = state->current.selected();
    if (areaReady() || !area.description.isEmpty() || !area.points.isEmpty() || !area.boxes.isEmpty() ||
        !area.corrections.isEmpty()) state->replaceArea({});
    display();
}

bool SelectionAssist::apply() {
    auto &s = *state;
    if (!s.idle() || !ready()) return false;
    std::string why;
    const auto mask = s.current.combined();
    QImage removal;
    if (canCleanDelete() && deleteMargin()) {
        removal = s.current.combined({}, {}, deleteMargin());
        if (removal.isNull() || removal.bytesPerLine() != mask.bytesPerLine()) {
            fail(tr("Cannot prepare the Delete margin. Set it to zero to use the selection as drawn."));
            return false;
        }
    }
    const bool ok = oma::core::assist::apply(s.input, mask.constBits(), int(mask.bytesPerLine()), why, keepSelection(),
                                             removal.constBits());
    cancel();
    if (ok) emit edited();
    else fail(QString::fromStdString(why));
    return ok;
}
