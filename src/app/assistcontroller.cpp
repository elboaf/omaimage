#include "processcontain.h"
#include "pythonpath.h"
#include "assistcontroller.h"
#include "colourpipeline.h"
#include "localimage.h"
#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QImageReader>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPainter>
#include <QProcess>
#include <QRandomGenerator>
#include <QSettings>
#include <QTemporaryDir>
#include <QTimer>
#include <csignal>
#include <unistd.h>

using namespace oma::core::assist;

struct AssistController::State {
    QProcess process;
    QProcess catalog;
    QProcess *local = nullptr;
    QTimer timer;
    QTemporaryDir tools;
    std::unique_ptr<QTemporaryDir> dir;
    Input input;
    QImage result;
    QSize size;
    QString preview, problem, path, activity, catalogMessage;
    QVariantList models;
    QByteArray pipe;
    bool running = false, searching = false, lama = false, builtIn = false;
    bool catalogOk = false, rememberProvider = false;

    bool bridge(QProcess &p, const QStringList &args) {
        if (!tools.isValid()) return false;
        const auto script = tools.filePath("sdserver.py");
        if (!QFileInfo::exists(script) && !QFile::copy(":/selection/sdserver.py", script)) return false;
        // The server configuration travels as a private file in the job
        // folder (or the tools folder for catalog queries), never as a
        // command argument or environment value.
        QSettings settings;
        QString url = settings.value("assist/server/url").toString().trimmed();
        if (!url.isEmpty() && !url.endsWith('/')) url += '/';
        const QString token = settings.value("assist/server/token").toString();
        const bool local = settings.value("assist/server/local", false).toBool();
        const QString command = settings.value("assist/server/command").toString().trimmed();
        const QString models = settings.value("assist/server/models").toString().trimmed();
        QJsonObject config{{"url", url}, {"token", token}, {"local", local},
                            {"command", command}, {"models", models}};
        const QString configPath = p.workingDirectory().isEmpty()
            ? tools.filePath(".server.json") : p.workingDirectory() + "/.server.json";
        QFile file(configPath);
        const auto bytes = QJsonDocument(config).toJson(QJsonDocument::Compact);
        if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size() || !file.flush()) return false;
        file.close();
        QProcessEnvironment env;
        env.insert("PATH", helperPath());
        env.insert("LANG", "C.UTF-8");
        for (const char *key : {"HOME", "USER", "XDG_RUNTIME_DIR", "DBUS_SESSION_BUS_ADDRESS", "XDG_DATA_HOME",
                                "XDG_STATE_HOME", "XDG_CONFIG_HOME", "XDG_CACHE_HOME", "USERPROFILE", "APPDATA",
                                "LOCALAPPDATA"}) {
            if (qEnvironmentVariableIsSet(key)) env.insert(key, qEnvironmentVariable(key));
        }
        p.setProcessEnvironment(env);
        p.setStandardInputFile(QProcess::nullDevice());
        p.start(pythonInterpreter(), QStringList{"-IBSu", script} + args);
        return true;
    }
    void clear() {
        dir.reset();
        input = {};
        result = {};
        preview.clear();
        problem.clear();
        activity.clear();
        path.clear();
        pipe.clear();
        builtIn = lama = false;
    }
    void stop(bool waitForLocal = false) {
        running = false;
        timer.stop();
        if (local) {
            auto *p = local;
            local = nullptr;
            p->disconnect();
            if (waitForLocal && p->state() != QProcess::NotRunning) {
                // The CLI has no application loop after cancellation. Let
                // the bridge release its hold and any service it started.
                if (p->state() == QProcess::Starting) p->waitForStarted(3000);
                if (lama) p->kill();
                else p->terminate();
                if (!p->waitForFinished(240000)) {
                    p->kill();
                    p->waitForFinished(3000);
                }
            }
            if (p->state() == QProcess::NotRunning) {
                p->deleteLater();
            } else {
                // Release the editor immediately. The local model helper cancels
                // its own job, drops the hold and frees a model it started.
                p->setParent(nullptr);
                QObject::connect(p, &QProcess::finished, p, [p] { p->deleteLater(); });
                QObject::connect(p, &QProcess::errorOccurred, p, [p](QProcess::ProcessError e) {
                    if (e == QProcess::FailedToStart) p->deleteLater();
                });
                QTimer::singleShot(240000, p, &QProcess::kill);
                if (lama) p->kill();
                else p->terminate();
            }
        }
        if (process.state() == QProcess::NotRunning) return;
        killTree(process);
        process.waitForFinished(1500);
    }
};

AssistController::AssistController(QObject *parent) : QObject(parent), state(std::make_unique<State>()) {
    auto &s = *state;
    s.catalog.setStandardErrorFile(QProcess::nullDevice());
    containProcess(&s.catalog);
    connect(&s.catalog, &QProcess::errorOccurred, this, [this](QProcess::ProcessError e) {
        if (e != QProcess::FailedToStart) return;
        state->searching = false;
        state->catalogMessage = tr("Python 3 is required for local image models.");
        emit catalogChanged();
    });
    connect(&s.catalog, &QProcess::finished, this, [this](int code, QProcess::ExitStatus status) {
        auto &s = *state;
        const auto data = QJsonDocument::fromJson(s.catalog.readAllStandardOutput()).object();
        s.searching = false;
        const QString url = QSettings().value("assist/server/url").toString().trimmed();
        if (!code && status == QProcess::NormalExit && data["models"].isArray()) {
            s.catalogOk = true;
            s.models = data["models"].toArray().toVariantList();
            s.catalogMessage = data["message"].toString();
            if (s.models.isEmpty()) s.catalogMessage = url.isEmpty()
                ? tr("No image server is configured. Set one in Preferences.")
                : tr("The image server listed no compatible models.");
        } else {
            s.catalogMessage = data["error"].toString(tr("Could not read the image server."));
        }
        emit catalogChanged();
    });
    s.timer.setSingleShot(true);
    containProcess(&s.process);
    s.process.setStandardOutputFile(QProcess::nullDevice());
    s.process.setStandardInputFile(QProcess::nullDevice());
    connect(&s.timer, &QTimer::timeout, this, [this] {
        state->stop();
        state->clear();
        state->problem = tr("The preview timed out. Check the provider and try again.");
        emit changed();
    });
    s.process.setStandardErrorFile(QProcess::nullDevice());
    connect(&s.process, &QProcess::errorOccurred, this, [this](QProcess::ProcessError e) {
        if (e == QProcess::FailedToStart)
            finish(false, tr("Cannot launch this program. Check the file and execute permission."));
    });
    connect(&s.process, &QProcess::finished, this, [this](int code, QProcess::ExitStatus status) {
        finish(!code && status == QProcess::NormalExit,
               tr("The preview process failed (exit %1). Check your configuration.").arg(code));
    });
}
AssistController::~AssistController() {
    state->stop();
    if (state->catalog.state() != QProcess::NotRunning) {
        state->catalog.disconnect();
        state->catalog.kill();
        state->catalog.waitForFinished(1000);
    }
}
QVariantList AssistController::models() const { return state->models; }
bool AssistController::searching() const { return state->searching; }
QString AssistController::catalogMessage() const { return state->catalogMessage; }
bool AssistController::catalogSucceeded() const { return state->catalogOk; }
QString AssistController::progress() const { return state->activity; }

QString AssistController::thumbnail() {
    auto *pipeline = ColourPipeline::instance();
    return pipeline ? localimage::dataUrl(pipeline->documentThumbnail(800, 460)) : QString();
}

void AssistController::discover(const QString &install) {
    auto &s = *state;
    if (s.searching || s.running) return;
    s.catalogOk = false;
    if (qEnvironmentVariable("OMA_GPU_BACKEND", QSettings().value("performance/gpu", "auto").toString())
            .compare("cpu", Qt::CaseInsensitive) == 0) {
        s.models.clear();
        s.catalogMessage = tr("local image models need GPU processing. Choose Automatic in Performance settings.");
        emit catalogChanged();
        return;
    }
    if (!install.isEmpty() && std::none_of(s.models.cbegin(), s.models.cend(), [&](const auto &model) {
            const auto row = model.toMap();
            return row["id"] == install && !row["installed"].toBool() && !row["pending"].toBool();
        })) return;
    query(install.isEmpty() ? QStringList{"list"} : QStringList{"install", install});
}

void AssistController::verifyRecipe(const QString &id) {
    if (!searching() && !running()) query({"verify", id});
}

void AssistController::query(const QStringList &arguments) {
    auto &s = *state;
    s.catalogOk = false;
    s.catalogMessage.clear();
    s.searching = true;
    // The catalog runs in the tools folder; bridge() writes .server.json
    // beside the script there when no working directory is set.
    s.catalog.setWorkingDirectory(s.tools.path());
    if (!s.bridge(s.catalog, arguments)) {
        s.searching = false;
        s.catalogMessage = tr("Could not prepare the image server helper.");
    }
    emit catalogChanged();
}
bool AssistController::running() const {
    return state->running;
}
bool AssistController::ready() const {
    return !state->result.isNull() && !state->preview.isEmpty();
}
QString AssistController::error() const {
    return state->problem;
}
QString AssistController::preview() const {
    return state->preview;
}
QString AssistController::provider() const {
    return QSettings().value("assist/provider").toString();
}
void AssistController::cancel() {
    state->stop();
    state->clear();
    emit changed();
}

void AssistController::cancelAndWait() {
    state->stop(true);
    state->clear();
    emit changed();
}

void AssistController::start(const QString &action, const QString &path, const QString &prompt) {
    startProvider(action, path, prompt, true);
}

void AssistController::startProvider(const QString &action, const QString &path, const QString &prompt, bool remember) {
    auto &s = *state;
    if (s.running) return;
    s.clear();
    s.rememberProvider = remember;
    const auto fail = [&](const QString &message) {
        s.clear();
        s.problem = message;
        emit changed();
    };
    if (action != "generate" && action != "edit") return fail(tr("Unknown operation."));
    const Task task = action == "edit" ? Task::Edit : Task::Generate;
    const QFileInfo file(path);
    if (!file.isAbsolute() || !file.isFile() || !file.isReadable() || !file.isExecutable())
        return fail(tr("Choose a trusted local executable."));
    if (prompt.trimmed().isEmpty() || prompt.size() > 4096)
        return fail(tr("Enter a prompt of up to 4,096 characters."));
    std::string why;
    if (!capture(task, s.input, why)) return fail(QString::fromStdString(why));
    s.dir = std::make_unique<QTemporaryDir>();
    if (!s.dir->isValid()) return fail(tr("Cannot create a private preview folder."));
    const auto source = s.dir->filePath("source.png");
    const auto output = s.dir->filePath("result.png");
    if (task != Task::Generate && !localimage::source(s.input).save(source, "PNG")) return fail(tr("Cannot prepare the preview image."));
    s.path = path;
    QJsonObject request{{"version", 1},           {"operation", action},      {"prompt", prompt},
                        {"width", s.input.width}, {"height", s.input.height}, {"output", output}};
    if (task == Task::Edit) {
        const auto mask = s.dir->filePath("selection.png");
        if (!QImage(s.input.mask.data(), s.input.width, s.input.height, s.input.width, QImage::Format_Grayscale8)
                 .save(mask, "PNG"))
            return fail(tr("Cannot prepare the selection."));
        request["image"] = source;
        request["mask"] = mask;
    }
    QFile json(s.dir->filePath("request.json"));
    auto bytes = QJsonDocument(request).toJson();
    if (!json.open(QIODevice::WriteOnly) || json.write(bytes) != bytes.size() || !json.flush())
        return fail(tr("Cannot write the provider request."));
    json.close();
    s.process.setWorkingDirectory(s.dir->path());
    s.running = true;
    s.timer.start(600000);
    s.process.start(path, {json.fileName()});
    emit changed();
}

void AssistController::startLocal(const QString &action, const QString &recipe, const QString &prompt,
                                  const QVariantMap &options) {
    auto &s = *state;
    if (s.running) return;
    s.clear();
    const auto fail = [&](const QString &why) {
        s.clear();
        s.problem = why;
        emit changed();
    };
    const bool extend = action == "extend", edit = action == "edit";
    if (!extend && !edit && action != "generate") return fail(tr("Unknown image operation."));
    s.builtIn = true;
    s.lama = extend && recipe == "lama";
    bool vulkan = false;
    if (!s.lama) {
        const auto chosen = std::find_if(s.models.cbegin(), s.models.cend(), [&](const auto &item) {
            const auto row = item.toMap();
            return row["id"] == recipe && row["installed"].toBool() &&
                   (!(edit || extend) || row["edit"].toBool());
        });
        if (chosen == s.models.cend()) return fail(tr("Choose an installed image model."));
        vulkan = chosen->toMap()["vulkan"].toBool();
        if ((!extend && prompt.trimmed().isEmpty()) || prompt.size() > 4096)
            return fail(tr("Enter a prompt of up to 4,096 characters."));
    }
    auto &in = s.input;
    std::string why;
    if (action == "generate" && options.value("newDocument").toBool()) {
        in.newDocument = true;
        in.task = Task::Generate;
        in.width = options.value("width").toInt();
        in.height = options.value("height").toInt();
    } else if (!capture(extend ? Task::Extend : edit ? Task::Edit : Task::Generate, in, why)) {
        return fail(QString::fromStdString(why));
    }
    if (extend) {
        in.left = options.value("left").toInt();
        in.right = options.value("right").toInt();
        in.top = options.value("top").toInt();
        in.bottom = options.value("bottom").toInt();
        bool visible = false;
        for (size_t i = 3; i < in.rgba.size() && !visible; i += 4) visible = in.rgba[i] > 0;
        if (!visible) return fail(tr("The image is empty. Generate an image first."));
    }
    if (!in.validSize()) return fail(tr("Use positive dimensions up to 32 megapixels and 32,768 pixels per side."));
    s.size = localimage::modelSize(in, s.lama, vulkan);
    const bool cpu = qEnvironmentVariable("OMA_GPU_BACKEND", QSettings().value("performance/gpu", "auto").toString())
                         .compare("cpu", Qt::CaseInsensitive) == 0;
    if (s.lama) {
        s.pipe = localimage::lamaRequest(in, s.size);
        if (s.pipe.isEmpty()) return fail(tr("Include more opaque image detail or use smaller margins."));
    } else {
        if (cpu) return fail(tr("local image models require GPU processing. Choose Automatic in Performance settings."));
        s.dir = std::make_unique<QTemporaryDir>();
        const bool selection = edit && std::any_of(in.mask.begin(), in.mask.end(), [](uint8_t v) { return v < 255; });
        if (!s.dir->isValid() || !localimage::prepare(in, selection, s.size, *s.dir))
            return fail(tr("Cannot prepare this preview. Try smaller margins and check temporary disk space."));
        QString instruction = prompt.trimmed();
        if (extend) {
            instruction.prepend(QStringLiteral("Outpaint the image. Fill the blank margins with a seamless continuation "
                                               "of the same scene. Match the lighting, texture, scale and perspective. "
                                               "Keep the original composition and subjects unchanged. "));
        }
        const int seed = options.contains("seed") ? options["seed"].toInt() : QRandomGenerator::global()->bounded(2147483647);
        const QJsonObject job{{"operation", action}, {"recipe", recipe}, {"prompt", instruction},
                              {"width", s.size.width()}, {"height", s.size.height()}, {"selection", selection},
                              {"seed", seed}};
        QFile json(s.dir->filePath("request.json"));
        const auto bytes = QJsonDocument(job).toJson(QJsonDocument::Compact);
        if (!json.open(QIODevice::WriteOnly) || json.write(bytes) != bytes.size() || !json.flush())
            return fail(tr("Cannot prepare the local model request."));
    }
    s.timer.start(600000);
    s.running = true;
    runLocal(cpu);
}

void AssistController::runLocal(bool cpu) {
    auto &s = *state;
    auto *p = new QProcess(this);
    s.local = p;
    s.activity = s.lama ? tr("Extending with AI Fill…") : tr("Checking the local model…");
    p->setStandardErrorFile(QProcess::nullDevice());
    containProcess(p);
    const auto readStatus = [this, p] {
        auto &s = *state;
        if (s.local != p || s.lama) return;
        while (p->canReadLine()) {
            const auto line = QJsonDocument::fromJson(p->readLine(8192)).object();
            if (line.contains("error")) s.problem = line["error"].toString();
            if (line.contains("progress")) s.activity = line["progress"].toString();
            if (line.contains("warning")) p->setProperty("warning", line["warning"].toString());
        }
        emit changed();
    };
    connect(p, &QProcess::readyReadStandardOutput, this, readStatus);
    connect(p, &QProcess::errorOccurred, this, [this, p](QProcess::ProcessError error) {
        if (error != QProcess::FailedToStart || state->local != p) return;
        state->local = nullptr;
        p->deleteLater();
        finish(false, tr("Could not start the local image helper."));
    });
    connect(p, &QProcess::finished, this, [this, p, cpu, readStatus](int code, QProcess::ExitStatus status) {
        auto &s = *state;
        readStatus();
        if (s.local != p) return;
        s.local = nullptr;
        p->deleteLater();
        if (s.lama && !cpu && status == QProcess::CrashExit) return runLocal(true);
        if (code || status != QProcess::NormalExit)
            return finish(false, s.problem.isEmpty() ? tr("Local generation failed. Check available memory.") : s.problem);
        s.activity = p->property("warning").toString();
        if (s.lama) {
            QString backend;
            s.result = localimage::lamaResult(p->readAllStandardOutput(), s.size, backend);
            if (s.result.isNull()) return finish(false, tr("Invalid AI Fill preview."));
            s.activity = tr("AI Fill · %1").arg(backend);
        }
        finish(true, {});
    });
    if (s.lama) {
        auto env = QProcessEnvironment::systemEnvironment();
        env.insert("OMAIMAGE_LAMA_DEVICE", cpu ? "cpu" : "check");
        p->setProcessEnvironment(env);
        p->start(QCoreApplication::applicationFilePath(), {"--ai-fill-worker"});
        if (p->write(s.pipe) != s.pipe.size()) {
            s.stop();
            s.clear();
            s.problem = tr("Could not send the preview to AI Fill.");
        }
        p->closeWriteChannel();
    } else {
        // The bridge reads .server.json from its working directory; write it
        // there before starting (bridge() falls back to the tools folder when
        // no working directory is set yet, which is the catalog case).
        p->setWorkingDirectory(s.dir->path());
        if (!s.bridge(*p, {"generate"})) {
            s.stop();
            s.clear();
            s.problem = tr("Could not start the local model helper.");
        }
    }
    emit changed();
}

void AssistController::finish(bool success, QString message) {
    auto &s = *state;
    if (!s.running) return;
    s.running = false;
    s.timer.stop();
    const auto fail = [&](const QString &why) {
        s.clear();
        s.problem = why;
        emit changed();
    };
    if (!success) return fail(message);
    const auto &in = s.input;
    if (!s.lama) {
        const QFileInfo file(s.dir->filePath("result.png"));
        if (!file.isFile() || file.isSymLink() || file.size() < 16 || file.size() > 192 * 1024 * 1024)
            return fail(tr("Expected a regular PNG result up to 192 MiB."));
        QImageReader reader(file.filePath(), "png");
        reader.setAutoDetectImageFormat(false);
        const QSize expected = s.builtIn ? s.size : QSize(in.width, in.height);
        if (reader.size() != expected)
            return fail(tr("The PNG must match the requested size of %1 × %2 pixels.").arg(expected.width()).arg(expected.height()));
        s.result = reader.read().convertToFormat(QImage::Format_RGBA8888);
    }
    if (s.builtIn)
        s.result = s.result.scaled(in.resultWidth(), in.resultHeight(), Qt::IgnoreAspectRatio, Qt::SmoothTransformation)
                       .convertToFormat(QImage::Format_RGBA8888);
    if (s.result.isNull()) return fail(tr("Cannot read the PNG preview."));
    s.dir.reset();
    s.pipe.clear();
    publish();
}

void AssistController::publish() {
    auto &s = *state;
    auto &in = s.input;
    const QSize bounds(800, 460);
    QImage view;
    if (in.task == Task::Extend || in.newDocument) {
        if (in.task == Task::Extend) localimage::matchBoundary(s.result, in, s.size);
        view = s.result.scaled(bounds, Qt::KeepAspectRatio, Qt::SmoothTransformation);
    } else {
        // Qt can swap red and blue when mixing RGBA and ARGB formats.
        view = localimage::source(in).scaled(bounds, Qt::KeepAspectRatio, Qt::SmoothTransformation)
                   .convertToFormat(QImage::Format_RGBA8888_Premultiplied);
        bool visible = false;
        for (int y = 0; y < in.height; ++y) {
            auto *p = s.result.scanLine(y);
            for (int x = 0; x < in.width; ++x) {
                auto &a = p[x * 4 + 3];
                if (in.task == Task::Edit) a = (a * in.mask[std::size_t(y) * in.width + x] + 127) / 255;
                visible |= a != 0;
            }
        }
        if (!visible) {
            s.clear();
            s.problem = tr("The result is empty inside the selected area.");
            emit changed();
            return;
        }
        const auto overlay = s.result.scaled(view.size(), Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
        QPainter painter(&view);
        painter.drawImage(0, 0, overlay.convertToFormat(view.format()));
    }
    s.preview = localimage::dataUrl(view);
    if (s.preview.isEmpty()) {
        s.clear();
        s.problem = tr("Unable to display this preview.");
    } else if (!s.builtIn && s.rememberProvider) {
        QSettings().setValue("assist/provider", s.path);
    }
    in.rgba.clear();
    in.rgba.shrink_to_fit();
    in.mask.clear();
    in.mask.shrink_to_fit();
    emit changed();
}

bool AssistController::apply() {
    if (!ready() || running()) return false;
    std::string why;
    auto &s = *state;
    const bool ok = oma::core::assist::apply(s.input, s.result.constBits(), int(s.result.bytesPerLine()), why);
    s.clear();
    if (ok)
        emit edited();
    else
        s.problem = QString::fromStdString(why);
    emit changed();
    return ok;
}
