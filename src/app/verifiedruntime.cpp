#include "verifiedruntime.h"
#include "../core/worker/onnxruntime/onnxruntime_c_api.h"
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <stdexcept>
#include <cstdio>


VerifiedRuntime::VerifiedRuntime(Task task) {
    const bool fill = task == Task::Fill;
    const bool upscale = task == Task::Upscale;
    const char *missing = upscale ? "The local AI Upscale files are missing or damaged. Reinstall OmaImage to restore them."
                               : fill ? "The local AI Fill files are missing or damaged. Reinstall OmaImage to restore them."
                               : "The local selection files are missing or damaged. Reinstall OmaImage to restore them.";
    const QDir directory(QCoreApplication::applicationDirPath() + "/selection");
    if (QFileInfo(directory.absolutePath()).isSymLink()) throw std::runtime_error(missing);
#if defined(Q_OS_WIN)
    std::fprintf(stderr, "[vr] dir=%s symlink=%d\n", directory.absolutePath().toUtf8().constData(),
                 int(QFileInfo(directory.absolutePath()).isSymLink()));
#endif
    QFile manifest(":/selection/selection.json");
    if (!manifest.open(QIODevice::ReadOnly)) throw std::runtime_error(missing);
    const auto files = QJsonDocument::fromJson(manifest.readAll()).object()["files"].toArray();
#if defined(Q_OS_WIN)
    std::fprintf(stderr, "[vr] manifest ok, files=%d\n", (int)files.size());
#endif
    QString runtime;
    int models = 0;
    bool pluginReady = false;
#if defined(Q_OS_WIN)
    // The vendored win-x64 runtime: names differ from the Linux wheel layout
    // (see bin/install-selection-model). The core DLL lives beside the exe.
    static const QString coreName = QStringLiteral("onnxruntime.dll");
#endif
    for (const auto &value : files) {
        const auto entry = value.toObject();
        const auto name = entry["name"].toString();
        // Verify only this worker's models. They can be serviced independently.
        if (name.endsWith(".onnx")) {
            const auto owner = name == "lama.onnx" ? Task::Fill : name == "nomos8k.onnx" ? Task::Upscale : Task::Selection;
            if (task != owner) continue;
        }
        const QFileInfo info(directory, name);
        QCryptographicHash hash(QCryptographicHash::Sha256);
        QFile file(info.absoluteFilePath());
        const bool ok = !info.isSymLink() && info.isFile() && info.size() == entry["bytes"].toInteger() &&
                        file.open(QIODevice::ReadOnly) && hash.addData(&file) &&
                        hash.result().toHex() == entry["sha256"].toString();
#if defined(Q_OS_WIN)
        if (!ok) std::fprintf(stderr, "[vr]   %s ok=%d size=%lld want=%lld\n", name.toUtf8().constData(),
                              int(info.isFile()), (long long)info.size(), entry["bytes"].toInteger());
#endif
#if defined(Q_OS_WIN)
        if (name.startsWith("libonnxruntime.so.")) continue;      // Linux runtime row
        if (name == "ThirdPartyNotices.txt") continue;            // arrives with the DLL
        if (name == "libonnxruntime_providers_webgpu.so" ||
            name == "onnxruntime_providers_webgpu.dll") {
            pluginReady = ok;
            continue;
        }
        if (name.endsWith(".onnx")) ++models;
        if (!ok) throw std::runtime_error(missing);
#else
        if (name == "libonnxruntime_providers_webgpu.so") {
            pluginReady = ok;
            continue;
        }
        if (name.endsWith(".onnx")) ++models;
        if (!ok) throw std::runtime_error(missing);
        if (name.startsWith("libonnxruntime.so.")) runtime = file.fileName();
#endif
    }
#if defined(Q_OS_WIN)
    // onnxruntime.dll ships beside the executable and is upgraded with it.
    const QFileInfo beside(QCoreApplication::applicationDirPath() + "/" + coreName);
    if (beside.isFile()) runtime = beside.absoluteFilePath();
#endif
    if (runtime.isEmpty() || models != (task == Task::Selection ? 3 : 1)) {
#if defined(Q_OS_WIN)
        std::fprintf(stderr, "[vr] runtime='%s' models=%d need=%d dir=%s\n", runtime.toUtf8().constData(), models,
                     task == Task::Selection ? 3 : 1, directory.absolutePath().toUtf8().constData());
for (const auto &value : files) {
            const auto entry = value.toObject();
            const auto name = entry["name"].toString();
            const QFileInfo info(directory, name);
            std::fprintf(stderr, "[vr]   file=%s exists=%d\n", name.toUtf8().constData(), int(info.isFile()));
        }
        #endif
        throw std::runtime_error(missing);
    }
    library.setFileName(runtime);
    const auto getApi = reinterpret_cast<decltype(&OrtGetApiBase)>(library.resolve("OrtGetApiBase"));
    api = getApi ? getApi()->GetApi(ORT_API_VERSION) : nullptr;
    if (!api) {
#if defined(Q_OS_WIN)
        std::fprintf(stderr, "[vr] OrtGetApiBase resolution failed: %s\n", library.errorString().toUtf8().constData());
#endif
        throw std::runtime_error(missing);
    }
    #if defined(Q_OS_WIN)
    std::fprintf(stderr, "[vr] done task=%d\n", (int)task);
#endif
path = (directory.absolutePath() + '/').toStdString();
    if (pluginReady)
        device = qEnvironmentVariable(upscale ? "OMAIMAGE_UPSCALE_DEVICE" :
                                      fill ? "OMAIMAGE_LAMA_DEVICE" : "OMAIMAGE_SAM_DEVICE").toStdString();
}
