#include "processcontain.h"
#include "fillcontroller.h"
#include "colourpipeline.h"
#include "../core/api/bridge.h"
#include "../core/api/fillprotocol.h"
#include <QBuffer>
#include <QCoreApplication>
#include <QProcess>
#include <QSettings>
#include <QTimer>
#include <QVector>
#include <cstdlib>
#include <cstring>

FillController::FillController(ColourPipeline &colour, QObject *parent) : QObject(parent), m_colour(colour) {}
FillController::~FillController() { cancel(); }

void FillController::stopWorker() {
    if (m_process) {
        disconnect(m_process, nullptr, this, nullptr);
        if (m_process->state() != QProcess::NotRunning) {
            m_process->kill();
            m_process->waitForFinished(1500);
        }
        m_process->deleteLater();
        m_process = nullptr;
    }
    m_output.clear();
    m_diagnostic.clear();
}

void FillController::cancel() {
    stopWorker();
    oma_fill_free(m_fill);
    m_fill = nullptr;
    m_active = m_automatic = m_ai = false;
    m_error.clear();
    m_backend.clear();
    m_before.clear();
    m_after.clear();
    emit changed();
}

void FillController::fail(const QString &message) {
    stopWorker();
    m_error = message;
    m_after.clear();
    emit changed();
}

QString FillController::preview(bool after) {
    int w = 0, h = 0;
    float *pixels = oma_fill_preview(m_fill, after, 768, &w, &h);
    if (!pixels) return {};
    const QImage image = m_colour.render(pixels, w, h);
    free(pixels);
    QByteArray png;
    QBuffer buffer(&png);
    buffer.open(QIODevice::WriteOnly);
    return image.save(&buffer, "PNG") ? QStringLiteral("data:image/png;base64,") + QString::fromLatin1(png.toBase64()) : QString();
}

bool FillController::start(int margin, bool ai) {
    cancel();
    m_lastBackend.clear();
    m_active = true;
    m_margin = margin;
    m_ai = ai;
    m_fill = ai ? oma_ai_fill_begin(margin) : oma_fill_begin(margin);
    if (!m_fill) {
        fail(ai ? tr("Select a smaller object with visible surroundings. The area with context can be up to 32 million pixels.")
                : tr("Select a smaller area with visible surroundings. Texture supports up to one million pixels including context and 2048 pixels per side."));
        return false;
    }
    m_before = preview(false);
    if (m_before.isEmpty()) {
        fail(tr("The original image could not be previewed."));
        return false;
    }
    return launch();
}

bool FillController::remove(const QVariantList &coordinates, double diameter) {
    cancel();
    m_lastBackend.clear();
    m_active = m_automatic = true;
    m_ai = m_aiBrush;
    m_margin = m_ai ? 0 : 64;
    if (coordinates.size() < 2 || coordinates.size() % 2 || coordinates.size() > 20000) {
        fail(tr("The removal stroke was invalid."));
        return false;
    }
    QVector<double> xy;
    xy.reserve(coordinates.size());
    for (const auto &value : coordinates) xy.append(value.toDouble());
    m_fill = m_ai ? oma_ai_remove_begin(xy.constData(), xy.size() / 2, diameter)
                  : oma_remove_begin(xy.constData(), xy.size() / 2, diameter, m_margin);
    if (!m_fill) {
        fail(tr("Paint a smaller area with surrounding image pixels. An active selection limits the removal stroke."));
        return false;
    }
    return launch();
}

bool FillController::launch() {
    const auto *input = oma_fill_input(m_fill, &m_width, &m_height);
    if (!input) {
        fail(tr("The fill source could not be read."));
        return false;
    }
    auto *process = new QProcess(this);
    m_process = process;
    process->setProcessChannelMode(QProcess::SeparateChannels);
    containProcess(process);
    bool attemptedGpu = false;
    if (m_ai) {
        const auto preference = qEnvironmentVariable("OMA_GPU_BACKEND", QSettings().value("performance/gpu", "auto").toString());
        attemptedGpu = preference.toLower() != "cpu" && m_device != "cpu";
        auto env = QProcessEnvironment::systemEnvironment();
        env.insert("OMAIMAGE_LAMA_DEVICE", attemptedGpu ? m_device : "cpu");
        process->setProcessEnvironment(env);
        QTimer::singleShot(120000, process, [this, process] {
            if (process == m_process) fail(tr("AI Fill timed out. Try again or choose Texture."));
        });
    }
    connect(process, &QProcess::started, this, [this, process, input] {
        const OmaFillHeader header{m_ai ? OMA_LAMA_MAGIC : OMA_FILL_MAGIC, uint32_t(m_width), uint32_t(m_height), uint32_t(m_margin)};
        const qint64 bytes = qint64(m_width) * m_height * 4 * sizeof(float);
        if (process->write(reinterpret_cast<const char *>(&header), sizeof header) != sizeof header ||
            process->write(reinterpret_cast<const char *>(input), bytes) != bytes) {
            fail(tr("Could not send the selection to the fill worker."));
            return;
        }
        process->closeWriteChannel();
    });
    connect(process, &QProcess::readyReadStandardOutput, this, [this] { readResult(); });
    connect(process, &QProcess::readyReadStandardError, this, [this, process] {
        m_diagnostic = (m_diagnostic + process->readAllStandardError().right(1024)).right(1024);
    });
    connect(process, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart) fail(tr("The local fill worker could not start. Rebuild or reinstall OmaImage."));
    });
    connect(process, &QProcess::finished, this, [this, attemptedGpu](int code, QProcess::ExitStatus status) {
        finish(code, status == QProcess::CrashExit, attemptedGpu);
    });
    if (m_ai) process->start(QCoreApplication::applicationFilePath(), {"--ai-fill-worker"});
    else process->start(QCoreApplication::applicationDirPath() + QStringLiteral("/omaimage-fill"), QStringList{});
    emit changed();
    return true;
}

bool FillController::readResult() {
    m_output += m_process->readAllStandardOutput();
    if (m_output.size() > qsizetype(sizeof(OmaFillHeader)) + qsizetype(m_width) * m_height * 4 * qsizetype(sizeof(float))) {
        fail(tr("The fill result was invalid. Your document has not changed."));
        return false;
    }
    return true;
}

void FillController::finish(int code, bool crashed, bool attemptedGpu) {
    if (crashed && attemptedGpu) {
        // A driver crash outside the inference library can only kill the
        // detached worker. Retry once from the untouched input on CPU.
        stopWorker();
        m_device = "cpu";
        launch();
        return;
    }
    if (!readResult()) return;
    const qsizetype count = qsizetype(m_width) * m_height * 4;
    if (crashed || code || m_output.size() != qsizetype(sizeof(OmaFillHeader)) + count * qsizetype(sizeof(float))) {
        m_diagnostic += m_process->readAllStandardError().right(1024);
        if (m_ai && m_diagnostic.contains("missing or damaged"))
            return fail(tr("The local LaMa files are missing or damaged. Reinstall OmaImage to restore AI Fill."));
        if (m_ai && m_automatic)
            return fail(tr("AI Fill could not repair this stroke. Try a smaller stroke or turn off AI Fill in Remove options."));
        return fail(m_ai ? tr("LaMa could not rebuild this area. Try more surrounding detail or choose Texture.")
                         : tr("The area could not be filled. Try a smaller selection or more surrounding context."));
    }
    OmaFillHeader header;
    memcpy(&header, m_output.constData(), sizeof header);
    const bool valid = m_ai ? header.magic == OMA_LAMA_MAGIC || (attemptedGpu && header.magic == OMA_LAMA_GPU)
                            : header.magic == OMA_FILL_MAGIC;
    if (!valid || header.width != uint32_t(m_width) || header.height != uint32_t(m_height) || header.radius != uint32_t(m_margin))
        return fail(tr("The fill result was invalid. Your document has not changed."));
    QVector<float> pixels(count);
    memcpy(pixels.data(), m_output.constData() + sizeof header, size_t(count) * sizeof(float));
    if (oma_fill_receive(m_fill, pixels.constData(), size_t(count)))
        return fail(tr("The fill result was invalid. Your document has not changed."));
    if (m_ai) {
        m_backend = header.magic == OMA_LAMA_GPU ? "Vulkan" : "CPU";
        if (attemptedGpu) m_device = header.magic == OMA_LAMA_GPU ? "verified" : "cpu";
    }
    m_lastBackend = m_backend;
    stopWorker();
    if (m_automatic) {
        if (oma_fill_apply(m_fill)) return fail(tr("The document changed before removal finished. Paint the stroke again."));
        cancel();
        emit applied();
        return;
    }
    m_after = preview(true);
    if (m_after.isEmpty()) m_error = tr("The fill preview could not be displayed.");
    emit changed();
}

bool FillController::apply() {
    if (!ready()) return false;
    if (oma_fill_apply(m_fill)) {
        fail(tr("The document changed. Calculate a new preview before applying."));
        return false;
    }
    cancel();
    emit applied();
    return true;
}
