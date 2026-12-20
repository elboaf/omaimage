#include "processcontain.h"
#include "pythonpath.h"
#include "localaisetup.h"
#include "sam3worker.h"
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSettings>
#include <QTimer>
#include <csignal>
#include <unistd.h>

namespace {
bool bundledFiles() {
    // Quick inventory only. Each native worker also verifies the SHA-256
    // of its own files on use. WebGPU is optional for the CPU path.
    const QDir dir(QCoreApplication::applicationDirPath() + "/selection");
    QFile manifest(":/selection/selection.json");
    if (QFileInfo(dir.absolutePath()).isSymLink() || !manifest.open(QIODevice::ReadOnly)) return false;
    const auto files = QJsonDocument::fromJson(manifest.readAll()).object()["files"].toArray();
    for (const auto &value : files) {
        const auto entry = value.toObject();
        const QString name = entry["name"].toString();
        if (name == "libonnxruntime_providers_webgpu.so") continue;
        const QFileInfo file(dir, name);
        if (file.isSymLink() || !file.isFile() || !file.isReadable() || file.size() != entry["bytes"].toInteger())
            return false;
    }
    return !files.isEmpty();
}

QString installer() {
    const QDir bin(QCoreApplication::applicationDirPath() + "/../../bin");
    // Resolve from the running bundle, including a relocated installation.
    return bin.absoluteFilePath(QCoreApplication::applicationDirPath().endsWith("/build/core")
                                    ? "install-sam3" : "omaimage-install-sam3");
}

void signalWorker(QProcess &process, int signal) {
#if defined(Q_OS_UNIX)
    const auto pid = process.processId();
    if (pid > 1 && ::getpgid(pid) == pid) ::kill(-pid, signal);
    else if (signal == SIGTERM) process.terminate();
    else process.kill();
#else
    if (signal == SIGTERM) terminateTree(process);
    else killTree(process);
#endif
}
} // namespace

LocalAiSetup::LocalAiSetup(QObject *parent) : QObject(parent) {
    // Check the user's profile before Main.qml creates its window settings.
    QSettings settings;
    firstRun = !settings.value("ai/setupSeen", settings.contains("shell/windowWidth")).toBool();
    const auto args = QCoreApplication::arguments();
    if (firstRun && args.size() > 1 && !args[1].startsWith('-'))
        settings.setValue("ai/setupSeen", false); // Offer on the next empty launch.
    containProcess(&process);
    process.setStandardErrorFile(QProcess::nullDevice());
    connect(&process, &QProcess::started, this, [this] {
        if (cancelled) signalWorker(process, SIGTERM);
    });
    connect(&process, &QProcess::readyReadStandardOutput, this, &LocalAiSetup::readEvents);
    connect(&process, &QProcess::errorOccurred, this, [this](QProcess::ProcessError why) {
        if (why == QProcess::FailedToStart) finish(false);
    });
    connect(&process, &QProcess::finished, this, [this](int code, QProcess::ExitStatus status) {
        readEvents();
        finish(code == 0 && status == QProcess::NormalExit);
    });
}

LocalAiSetup::~LocalAiSetup() {
    process.disconnect();
    if (process.state() == QProcess::NotRunning) return;
    signalWorker(process, SIGTERM);
    if (!process.waitForFinished(3000)) {
        killTree(process);
        process.waitForFinished(1000);
    }
}

void LocalAiSetup::offerOnStartup() {
    const auto args = QCoreApplication::arguments();
    const bool requested = args.size() == 2 && args[1] == "--setup-ai";
    if (!requested && (!firstRun || args.size() != 1)) return;
    QTimer::singleShot(0, this, [this, requested] {
        QSettings().setValue("ai/setupSeen", true);
        emit offer(firstRun && !requested);
    });
}

void LocalAiSetup::refresh() {
    if (task != Idle) return;
    included = bundledFiles();
    start(Inspect, {"--inspect"});
}

void LocalAiSetup::install(const QString &token, const QUrl &folder, bool cpu) {
    installForBackend(token, folder, cpu ? "cpu" : "auto");
}

void LocalAiSetup::installForBackend(const QString &token, const QUrl &folder, const QString &backend) {
    if (task != Idle || details.value("state") != "missing") return;
    QStringList args;
    QByteArray input;
    if (folder.isEmpty()) {
        args = {"--download", "--token-stdin"};
        input = token.trimmed().toUtf8() + '\n';
    } else {
        if (!folder.isLocalFile() || !QDir::isAbsolutePath(folder.toLocalFile())) {
            error = tr("Choose a local folder with the SAM 3 files.");
            emit changed();
            return;
        }
        args = {"--from-dir", folder.toLocalFile()};
    }
    if (backend != "auto") args << "--backend" << backend;
    start(Install, args, input);
    input.fill('\0');
}

void LocalAiSetup::verify() {
    if (task == Idle && details.value("state") == "installed") start(Verify, {"--check"});
}

void LocalAiSetup::start(Task operation, QStringList args, const QByteArray &input) {
    task = operation;
    error.clear();
    progress.clear();
    cancelled = false;
    if (inspecting()) details.clear();
    const auto script = installer();
    if (!QFileInfo(script).isFile() || QFileInfo(script).isSymLink()) {
        error = tr("The SAM 3 installer is missing. Reinstall OmaImage to restore it.");
        return finish(false);
    }
    QProcessEnvironment env;
    env.insert("PATH", helperPath());
    env.insert("LANG", "C.UTF-8");
    for (const char *key : {"HOME", "USER", "XDG_DATA_HOME", "XDG_CACHE_HOME", "HF_HOME", "HF_TOKEN_PATH",
                            "UV_CACHE_DIR", "UV_PYTHON_INSTALL_DIR", "UV_OFFLINE", "CUDA_VISIBLE_DEVICES",
                            "HIP_VISIBLE_DEVICES", "ROCR_VISIBLE_DEVICES", "ZE_AFFINITY_MASK"}) {
        if (qEnvironmentVariableIsSet(key)) env.insert(key, qEnvironmentVariable(key));
    }
    if (operation == Install && input == "\n") {
        for (const char *key : {"HF_TOKEN", "HUGGING_FACE_HUB_TOKEN"})
            if (qEnvironmentVariableIsSet(key)) env.insert(key, qEnvironmentVariable(key));
    }
    if (operation == Inspect && (!qEnvironmentVariableIsEmpty("HF_TOKEN") ||
                                 !qEnvironmentVariableIsEmpty("HUGGING_FACE_HUB_TOKEN")))
        env.insert("OMAIMAGE_HF_LOGIN", "1");
    const auto preference = qEnvironmentVariable("OMA_GPU_BACKEND", QSettings().value("performance/gpu", "auto").toString());
    env.insert("OMA_GPU_BACKEND", preference);
    process.setProcessEnvironment(env);
    process.setWorkingDirectory(QDir::homePath());
    process.start(pythonInterpreter(), QStringList{"-IBSu", script, "--json"} + args);
    if (!input.isEmpty()) process.write(input);
    process.closeWriteChannel();
    emit changed();
}

void LocalAiSetup::readEvents() {
    while (process.canReadLine()) {
        const auto data = QJsonDocument::fromJson(process.readLine(8192)).object();
        if (data.contains("status")) details = data["status"].toObject().toVariantMap();
        if (data.contains("progress")) progress = data["progress"].toString();
        if (data.contains("error")) error = data["error"].toString();
    }
    emit changed();
}

void LocalAiSetup::finish(bool success) {
    const bool wasBusy = busy();
    const bool installing = task == Install;
    process.setProcessEnvironment({});
    task = Idle;
    if (cancelled) {
        success = false;
        progress = tr("SAM 3 setup stopped. You can try again at any time.");
        error.clear();
    } else if (!success || details.isEmpty() || (wasBusy && !Sam3Worker::installed())) {
        if (error.isEmpty()) error = tr("Could not complete SAM 3 setup. Check the installation and try again.");
        progress.clear();
        success = false;
    } else if (wasBusy) {
        details["state"] = "installed";
        if (installing) progress = tr("SAM 3 is ready. Choose Select → Object to select by description.");
    }
    cancelled = false;
    emit changed();
    if (wasBusy) emit completed(success);
}

void LocalAiSetup::cancel() {
    if (!busy() || cancelled) return;
    cancelled = true;
    if (process.state() == QProcess::Running) signalWorker(process, SIGTERM);
    const auto pid = process.processId();
    QTimer::singleShot(4000, this, [this, pid] {
        if (cancelled && (!pid || process.processId() == pid)) killTree(process);
    });
    emit changed();
}
