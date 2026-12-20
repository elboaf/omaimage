#include "processcontain.h"
#include "upscalecontroller.h"
#include "upscaleprotocol.h"
#include "../core/upscale.h"
#include <QCoreApplication>
#include <QProcess>
#include <QSettings>
#include <QTimer>
#include <algorithm>
#include <cmath>

using namespace oma::upscale;
namespace core = oma::core::upscale;

namespace {
int reflect(int i, int length) {
    i %= 2 * length;
    if (i < 0) i += 2 * length;
    return i < length ? i : 2 * length - 1 - i;
}

void displayPixel(uchar *out, const float *in) {
    for (int c = 0; c < 4; ++c)
        out[c] = uchar(std::clamp(in[c], 0.f, 1.f) * 255.f + .5f);
}

QImage sample(const core::Source &source, QRect rect, QSize size) {
    QImage image(size, QImage::Format_RGBA8888);
    if (image.isNull()) throw std::bad_alloc();
    // Sample the overview in premultiplied colour so that fine lines remain
    // visible and hidden RGB cannot appear along transparent edges. Bound the
    // work even for a large photo. The detail crop stays pixel-for-pixel.
    const int nx = std::clamp((rect.width() + size.width() - 1) / size.width(), 1, 4);
    const int ny = std::clamp((rect.height() + size.height() - 1) / size.height(), 1, 4);
    for (int y = 0; y < size.height(); ++y) {
        auto *dst = image.scanLine(y);
        for (int x = 0; x < size.width(); ++x) {
            float rgba[4]{};
            for (int j = 0; j < ny; ++j) {
                const int row = rect.y() + (2 * (ny * y + j) + 1) * rect.height() / (2 * size.height() * ny);
                for (int i = 0; i < nx; ++i) {
                    const int col = rect.x() + (2 * (nx * x + i) + 1) * rect.width() / (2 * size.width() * nx);
                    const auto *p = source.pixels.data() + 4 * (row * source.width + col);
                    const float alpha = std::clamp(p[3], 0.f, 1.f);
                    for (int c = 0; c < 3; ++c)
                        rgba[c] += alpha * std::clamp(p[c], 0.f, 1.f);
                    rgba[3] += alpha;
                }
            }
            if (rgba[3] > 0)
                for (int c = 0; c < 3; ++c)
                    rgba[c] /= rgba[3];
            rgba[3] /= nx * ny;
            displayPixel(dst + 4 * x, rgba);
        }
    }
    return image;
}
} // namespace

struct UpscaleController::State {
    core::Source source;
    core::Result result;
    QProcess worker;
    QTimer timeout;
    QImage overview, original, preview;
    QString error, backend, lastBackend;
    QByteArray log;
    int serial = 0, factor = 2, strength = 70;
    bool busy = false, full = false, cpu = false;
    QPointF focus{.5, .5};
    QRect crop, job;
    int x = 0, y = 0, done = 0;
    Request request{};

    void shutdown() {
        busy = full = false;
        timeout.stop();
        result = {};
        if (worker.state() != QProcess::NotRunning) {
            worker.kill();
            worker.waitForFinished(2000);
        }
        if (worker.isOpen()) {
            worker.readAllStandardOutput();
            worker.readAllStandardError();
        }
        log.clear();
    }
};

UpscaleController::UpscaleController(QObject *parent) : QObject(parent), state(std::make_unique<State>()) {
    auto &s = *state;
    s.timeout.setSingleShot(true);
    containProcess(&s.worker);
    connect(&s.timeout, &QTimer::timeout, this, [this] { fail(tr("AI Upscale timed out. Try again.")); });
    connect(&s.worker, &QProcess::readyReadStandardError, this, [this] {
        auto &s = *state;
        s.log = (s.log + s.worker.readAllStandardError()).right(1024);
    });
    connect(&s.worker, &QProcess::readyReadStandardOutput, this, &UpscaleController::receive);
    connect(&s.worker, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
        if (running() && error == QProcess::FailedToStart) fail(tr("Cannot start the local upscaler."));
    });
    connect(&s.worker, &QProcess::finished, this, [this](int, QProcess::ExitStatus status) {
        auto &s = *state;
        if (!running()) return;
        if (status == QProcess::CrashExit && !s.cpu) {
            // Some Vulkan failures terminate the process before ONNX Runtime
            // can fall back. Resend only the unfinished tile on the CPU.
            s.cpu = true;
            s.worker.readAllStandardOutput();
            sendTile();
            return;
        }
        const int mark = s.log.lastIndexOf("upscale: ");
        fail(mark < 0 ? tr("The local upscaler stopped. Try again.")
                      : QString::fromUtf8(s.log.mid(mark + 9)).simplified().left(250));
    });
}

UpscaleController::~UpscaleController() {
    state->shutdown();
}
int UpscaleController::width() const {
    return state->source.width;
}
int UpscaleController::height() const {
    return state->source.height;
}
int UpscaleController::factor() const {
    return state->factor;
}
int UpscaleController::strength() const {
    return state->strength;
}
bool UpscaleController::allowFour() const {
    return state->source.supports(4);
}
bool UpscaleController::running() const {
    return state->busy;
}
bool UpscaleController::enlarging() const {
    return state->full;
}
bool UpscaleController::ready() const {
    return !running() && !state->preview.isNull();
}
double UpscaleController::progress() const {
    return running() ? double(state->done) / (state->job.width() * state->job.height()) : 0;
}
QString UpscaleController::backend() const {
    return state->backend;
}
QString UpscaleController::error() const {
    return state->error;
}
QString UpscaleController::effect() const {
    if (!width()) return {};
    if (state->source.direct) return tr("Enlarges this image in place. Undo restores the original size and pixels.");
    if (state->source.transparent)
        return tr("Adds the AI result above a hidden group of resized layers to preserve transparency. Undo restores the "
                  "document.");
    return tr("Adds the AI result above your resized layers. Undo restores the entire document.");
}
QString UpscaleController::overview() const {
    return state->overview.isNull() ? QString() : QStringLiteral("image://upscalepreview/photo/%1").arg(state->serial);
}
QString UpscaleController::before() const {
    return state->original.isNull() ? QString() : QStringLiteral("image://upscalepreview/before/%1").arg(state->serial);
}
QString UpscaleController::after() const {
    return state->preview.isNull() || (running() && !enlarging())
               ? QString()
               : QStringLiteral("image://upscalepreview/after/%1").arg(state->serial);
}
QRectF UpscaleController::region() const {
    const auto &r = state->crop;
    if (!width() || !height()) return {};
    return {double(r.x()) / width(), double(r.y()) / height(), double(r.width()) / width(), double(r.height()) / height()};
}
QImage UpscaleController::image(const QString &id) const {
    if (id.startsWith("photo/")) return state->overview;
    if (id.startsWith("before/")) return state->original;
    return state->preview;
}

void UpscaleController::cancel() {
    auto &s = *state;
    s.shutdown();
    s.source = {};
    s.overview = s.original = s.preview = {};
    s.crop = {};
    s.error.clear();
    s.backend.clear();
    emit changed();
}

void UpscaleController::fail(const QString &why) {
    auto &s = *state;
    std::string stale;
    if (width() && !core::current(s.source, stale)) {
        cancel();
        s.error = QString::fromStdString(stale);
        emit changed();
        return;
    }
    if (s.busy && !s.full) s.preview = {};
    s.shutdown();
    s.error = why;
    emit changed();
}

void UpscaleController::stop() {
    if (running()) fail(enlarging() ? tr("Stopped. The original image is unchanged.") : tr("Preview stopped."));
}

void UpscaleController::begin() { prepare(2, 70, false); }
void UpscaleController::beginFull(int factor, int strength) { prepare(factor, strength, true); }
QString UpscaleController::lastBackend() const { return state->lastBackend; }

void UpscaleController::prepare(int factor, int strength, bool full) try {
    cancel();
    auto &s = *state;
    s.lastBackend.clear();
    s.factor = factor;
    s.strength = strength;
    s.focus = {.5, .5};
    s.cpu =
        qEnvironmentVariable("OMA_GPU_BACKEND", QSettings().value("performance/gpu", "auto").toString()).toLower() == "cpu";
    std::string why;
    if (!core::capture(s.source, why)) return fail(QString::fromStdString(why));
    if (!s.source.supports(factor) || strength < 0 || strength > 100)
        return fail(tr("Unsupported enlargement or strength. Try 2× or a smaller image."));
    if (full) return start(true);
    const QSize size(width(), height());
    s.overview = sample(s.source, QRect(QPoint(), size), size.scaled(480, 320, Qt::KeepAspectRatio).expandedTo({1, 1}));
    preview();
} catch (const std::bad_alloc &) {
    fail(tr("Not enough memory for the preview."));
}

void UpscaleController::setFactor(int factor) {
    if (running() || !state->source.supports(factor) || factor == state->factor) return;
    state->factor = factor;
    preview();
}
void UpscaleController::setStrength(int percent) {
    if (running() || percent < 0 || percent > 100 || percent == state->strength) return;
    state->strength = percent;
    preview();
}
void UpscaleController::focusAt(double x, double y) {
    if (running() || !width() || !std::isfinite(x) || !std::isfinite(y)) return;
    state->focus = {std::clamp(x, 0., 1.), std::clamp(y, 0., 1.)};
    preview();
}
void UpscaleController::preview() {
    if (!running() && width()) start(false);
}
void UpscaleController::apply() {
    if (ready()) start(true);
}

void UpscaleController::start(bool full) try {
    auto &s = *state;
    std::string why;
    if (!core::current(s.source, why)) return fail(QString::fromStdString(why));
    s.busy = true;
    s.full = full;
    s.error.clear();
    s.result = {};
    s.done = s.x = s.y = 0;
    if (full) {
        s.job = QRect(0, 0, width(), height());
    } else {
        // Render a real crop at output resolution, never an enlarged thumbnail.
        const int w = std::min(width(), 768 / factor()), h = std::min(height(), 480 / factor());
        const int x = std::clamp(qRound(s.focus.x() * width()) - w / 2, 0, width() - w);
        const int y = std::clamp(qRound(s.focus.y() * height()) - h / 2, 0, height() - h);
        s.job = s.crop = QRect(x, y, w, h);
        s.preview = QImage(w * factor(), h * factor(), QImage::Format_RGBA8888);
        if (s.preview.isNull()) throw std::bad_alloc();
        s.original = sample(s.source, s.crop, s.crop.size())
                         .convertToFormat(QImage::Format_RGBA8888_Premultiplied)
                         .scaled(s.preview.size(), Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
        ++s.serial;
    }
    emit changed();
    sendTile();
} catch (const std::bad_alloc &) {
    fail(tr("Not enough memory for the preview."));
}

void UpscaleController::sendTile() try {
    auto &s = *state;
    if (!running()) return;
    if (s.worker.state() == QProcess::NotRunning) {
        auto env = QProcessEnvironment::systemEnvironment();
        env.insert("OMAIMAGE_UPSCALE_DEVICE", s.cpu ? "cpu" : "check");
        s.worker.setProcessEnvironment(env);
        s.log.clear();
        s.worker.start(QCoreApplication::applicationFilePath(), {"--ai-upscale-worker"});
    }
    // One bounded request at a time. Reflect at the outside of the complete
    // photo, never at a tile boundary or the edge of the preview crop.
    auto &q = s.request;
    q = {magic, std::min(tile, s.job.width() - s.x), std::min(tile, s.job.height() - s.y), factor(), strength()};
    std::vector<float> pixels(q.inputs());
    for (int j = 0; j < q.paddedHeight(); ++j) {
        const int sy = reflect(s.job.y() + s.y + j - border, height());
        for (int i = 0; i < q.paddedWidth(); ++i) {
            const int sx = reflect(s.job.x() + s.x + i - border, width());
            std::copy_n(s.source.pixels.data() + 4 * (sy * width() + sx), 4, pixels.data() + 4 * (j * q.paddedWidth() + i));
        }
    }
    const qint64 bytes = qint64(pixels.size() * sizeof(float));
    s.timeout.start(120000);
    if (s.worker.write(reinterpret_cast<const char *>(&q), sizeof q) != sizeof q ||
        s.worker.write(reinterpret_cast<const char *>(pixels.data()), bytes) != bytes)
        fail(tr("Cannot send the image to the local upscaler."));
} catch (const std::bad_alloc &) {
    fail(tr("Not enough memory to prepare this tile."));
}

void UpscaleController::receive() try {
    auto &s = *state;
    if (!running()) return;
    const auto &q = s.request;
    const qint64 bytes = qint64(q.outputs() * sizeof(float));
    const auto length = s.worker.bytesAvailable();
    if (length < bytes + qint64(sizeof(Reply))) return;
    s.timeout.stop();
    Reply reply;
    std::vector<float> pixels(q.outputs());
    if (length != bytes + qint64(sizeof(Reply)) ||
        s.worker.read(reinterpret_cast<char *>(&reply), sizeof reply) != sizeof reply || reply.tag != magic ||
        reply.accelerated > 1 || s.worker.read(reinterpret_cast<char *>(pixels.data()), bytes) != bytes ||
        !std::all_of(pixels.begin(), pixels.end(), [](float f) { return std::isfinite(f); })) {
        return fail(tr("The local upscaler returned an invalid tile."));
    }
    s.backend = reply.accelerated ? QStringLiteral("Vulkan") : QStringLiteral("CPU");
    const int w = q.width * q.factor, h = q.height * q.factor;
    std::string why;
    if (s.full) {
        if (!core::append(s.source, s.result, q.factor, s.x * q.factor, s.y * q.factor, w, h, pixels, why))
            return fail(QString::fromStdString(why));
    } else {
        for (int j = 0; j < h; ++j) {
            auto *dst = s.preview.scanLine(s.y * q.factor + j) + 4 * s.x * q.factor;
            for (int i = 0; i < w; ++i)
                displayPixel(dst + 4 * i, pixels.data() + 4 * (j * w + i));
        }
    }
    s.done += q.width * q.height;
    s.x += q.width;
    if (s.x == s.job.width()) {
        s.x = 0;
        s.y += q.height;
    }
    if (s.y < s.job.height()) {
        emit changed();
        sendTile();
        return;
    }
    if (s.full) {
        if (!core::publish(s.source, s.result, why)) return fail(QString::fromStdString(why));
        s.lastBackend = s.backend;
        cancel();
        emit applied();
    } else {
        s.busy = false;
        emit changed();
    }
} catch (const std::bad_alloc &) {
    fail(tr("Not enough memory to enlarge the image."));
} catch (const std::exception &) {
    fail(tr("Could not store the enlarged image. Check the available memory and scratch space."));
}
