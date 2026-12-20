#include "processcontain.h"
#include "pythonpath.h"
#include "sam3worker.h"
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSettings>
#include <QSignalBlocker>

namespace {
QString modelRoot() {
#if defined(Q_OS_UNIX)
    const auto path = qEnvironmentVariable("XDG_DATA_HOME");
    return (QDir::isAbsolutePath(path) ? path : QDir::homePath() + "/.local/share") + "/omaimage/models/sam3";
#else
    const auto path = qEnvironmentVariable("LOCALAPPDATA");
    return (QDir::isAbsolutePath(path) ? path : QDir::homePath() + "/AppData/Local") + "/omaimage/models/sam3";
#endif
}
QString pythonIn(const QDir &root) {
#if defined(Q_OS_UNIX)
    return root.filePath("venv/bin/python");
#else
    return root.filePath("venv/Scripts/python.exe");
#endif
}
} // namespace

bool Sam3Worker::installed() {
    const QDir root(modelRoot());
    const QFileInfo directory(root.absolutePath());
    const QFileInfo python(pythonIn(root));
    QFile manifest(root.filePath("sam3.json")), expected(":/selection/sam3.json");
    return directory.isDir() && !directory.isSymLink() && !directory.permission(QFile::WriteOther) &&
           python.isFile() && python.isExecutable() && manifest.open(QIODevice::ReadOnly) &&
           expected.open(QIODevice::ReadOnly) && manifest.size() == expected.size() &&
           manifest.readAll() == expected.readAll();
}

Sam3Worker::Sam3Worker() {
    idle.setSingleShot(true);
    connect(&idle, &QTimer::timeout, this, &Sam3Worker::shutdown);
    containProcess(this);
    setStandardErrorFile(nullDevice());
}

Sam3Worker::~Sam3Worker() { shutdown(); }

bool Sam3Worker::prepare() {
    idle.stop();
    const auto preference = qEnvironmentVariable("OMA_GPU_BACKEND", QSettings().value("performance/gpu", "auto").toString());
    if (state() != NotRunning && processEnvironment().value("OMA_GPU_BACKEND") != preference) shutdown();
    if (state() != NotRunning) return true;
    if (!installed()) return false;
    hasPhoto = false;
    directory = std::make_unique<QTemporaryDir>();
    if (!directory->isValid() ||
        !QFile::copy(":/selection/sam3.py", directory->filePath("sam3.py")) ||
        !QFile::copy(":/selection/sam3.json", directory->filePath("sam3.json"))) return false;

    // Isolate Python from user packages, provider configuration and login
    // tokens. Only the setup command needs a model registry account.
    QProcessEnvironment env;
    env.insert("PATH", helperPath());
    #if defined(Q_OS_UNIX)
    env.insert("HOME", directory->path());
#else
    env.insert("USERPROFILE", directory->path());
#endif
    #if defined(Q_OS_UNIX)
    env.insert("TMPDIR", directory->path());
#else
    env.insert("TMP", directory->path());
#endif
    env.insert("LANG", "C.UTF-8");
    env.insert("OMP_NUM_THREADS", "2");
    env.insert("OPENBLAS_NUM_THREADS", "1");
    env.insert("CUDA_CACHE_MAXSIZE", "1073741824");
    env.insert("OMA_GPU_BACKEND", preference);
    for (const char *key : {"CUDA_VISIBLE_DEVICES", "HIP_VISIBLE_DEVICES", "ROCR_VISIBLE_DEVICES", "ZE_AFFINITY_MASK"})
        if (qEnvironmentVariableIsSet(key)) env.insert(key, qEnvironmentVariable(key));
    const auto cacheRoot = qEnvironmentVariable("XDG_CACHE_HOME");
    const auto cache = (QDir::isAbsolutePath(cacheRoot) ? cacheRoot : QDir::homePath() + "/.cache") + "/omaimage/sam3/cuda";
    if (QDir().mkpath(cache)) env.insert("CUDA_CACHE_PATH", cache);
    setProcessEnvironment(env);
    setWorkingDirectory(directory->path());
    start(pythonIn(QDir(modelRoot())), {"-I", "-B", "-u", "sam3.py", modelRoot() + "/weights"});
    return state() != NotRunning;
}

bool Sam3Worker::request(const QString &photo, const QByteArray &line) {
    if (!prepare()) return false;
    if (!hasPhoto && !QFile::copy(photo, directory->filePath("source.ppm"))) return false;
    hasPhoto = true;
    QFile::remove(resultPath());
    return write(line) == line.size();
}

QString Sam3Worker::resultPath() const {
    return directory ? directory->filePath("sam3.pgm") : QString();
}

void Sam3Worker::releasePhoto() {
    // Retain only the weights briefly for another selection. A subsequent
    // request is ordered after this reset on the same pipe.
    if (idle.isActive()) return;
    if (!hasPhoto || state() != Running) return shutdown();
    const QByteArray reset = "{\"release\":true}\n";
    if (write(reset) != reset.size()) return shutdown();
    hasPhoto = false;
    QFile::remove(directory->filePath("source.ppm"));
    QFile::remove(resultPath());
    idle.start(60000);
}

void Sam3Worker::shutdown() {
    const QSignalBlocker block(this);
    idle.stop();
    hasPhoto = false;
    if (state() != NotRunning) {
        kill();
        waitForFinished(2000);
    }
    if (isOpen()) readAllStandardOutput();
    directory.reset();
}
