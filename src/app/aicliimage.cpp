#include "aicli.h"
#include "assistcontroller.h"
#include "colourpipeline.h"
#include "fillcontroller.h"
#include "rawcontroller.h"
#include "upscalecontroller.h"
#include "../core/api/bridge.h"
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QRandomGenerator>
#include <QTemporaryDir>
#include <QUrl>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include "../port/winshim.h"
#include <sys/stat.h>
#include <unistd.h>

namespace ai_cli {
static void validateOutput(const Arguments &a, const QFileInfo &out) {
    if (out.isSymLink() || (out.exists() && !out.isFile())) fail("Choose a regular output file.", 5);
    if (!out.exists()) return;
    struct stat destination{};
    if (::stat(qPrintable(out.absoluteFilePath()), &destination)) fail("Cannot inspect the output.", 5);
    for (const auto *key : {"input", "mask", "prompt-file", "provider"}) {
        if (!a.has(key) || (a.get(key) == "-" && !std::strcmp(key, "prompt-file"))) continue;
        struct stat source{};
        if (::stat(qPrintable(a.get(key)), &source) ||
            (source.st_dev == destination.st_dev && source.st_ino == destination.st_ino))
            fail("Output must be separate from every input, even with --force.", 5);
    }
    if (!a.has("force")) fail("Output exists. Choose another path or use --force.", 5);
}

static void save(const Arguments &a, const QString &path, const QString &format, const QImage &mask,
                 ColourPipeline &colour) {
    bool saved;
    if (a.maskOutput())
        saved = !mask.isNull() && mask.save(path, "PNG");
    else if (format == "psd" || format == "psb") {
        auto *context = oma_doc_export_destination_begin(qPrintable(QFileInfo(a.get("output")).absoluteFilePath()));
        saved = oma_doc_save_copy(qPrintable(path)) == 0;
        oma_doc_export_destination_end(context);
    } else {
        saved = colour.exportFile(path) == 0;
        if (!saved && !colour.error().isEmpty()) fail(colour.error(), 5);
    }
    if (!saved || QFileInfo(path).size() < 1) fail("Could not encode the output. Check disk space and format.", 5);
    checkInterrupt();
    validateOutput(a, QFileInfo(a.get("output")));
    const auto from = QFile::encodeName(path), to = QFile::encodeName(a.get("output"));
#if defined(Q_OS_UNIX)
    if (::renameat2(AT_FDCWD, from.constData(), AT_FDCWD, to.constData(), a.has("force") ? 0 : RENAME_NOREPLACE))
        fail("Could not publish the output. " + QString::fromLocal8Bit(std::strerror(errno)), 5);
#else
    if (oma_renameat2(0, from.constData(), 0, to.constData(), a.has("force") ? 0 : RENAME_NOREPLACE))
        fail("Could not publish the output. " + QString::fromLocal8Bit(std::strerror(errno)), 5);
#endif
}

static QString prompt(const Arguments &a) {
    if (a.has("prompt") && a.has("prompt-file")) fail("Choose --prompt or --prompt-file.", 2);
    auto text = a.get("prompt");
    if (a.has("prompt-file")) {
        QFile input(a.get("prompt-file"));
        const bool pipe = input.fileName() == "-";
        if (!pipe && !input.open(QIODevice::ReadOnly)) fail("Cannot open the prompt file.", 3);
        const auto bytes = pipe ? readStdin(16384, false) : input.read(16385);
        if (input.error() != QFile::NoError || bytes.size() > 16384 || !bytes.isValidUtf8() || bytes.contains('\0'))
            fail("Use a short UTF-8 prompt file.", 3);
        text = QString::fromUtf8(bytes);
    }
    text = text.trimmed();
    if (text.size() > 4096 || (text.isEmpty() && (a.command != "extend" || a.has("prompt") || a.has("prompt-file"))))
        fail("Provide a prompt of 1 to 4096 characters with --prompt or --prompt-file.", 2);
    return text;
}

static void generate(const Arguments &a, QJsonObject &result) {
    const bool extend = a.command == "extend", create = a.command == "generate" && !a.has("input");
    const auto text = prompt(a);
    auto model = a.get("model", "auto");
    if (extend && text.isEmpty() && model == "auto") model = "lama";
    if (model == "lama" && (!extend || !text.isEmpty() || a.has("seed")))
        fail("LaMa supports prompt-free extension without --seed. Use flux for prompted extension.", 2);
    if (a.has("input") && (a.has("width") || a.has("height"))) fail("An input document sets the output dimensions.", 2);
    if (a.has("provider") && (a.has("seed") || a.has("model") || a.has("cpu") || a.has("device")))
        fail("The custom provider controls its own seed, model and device.", 2);
    QVariantMap options{{"newDocument", create}};
    if (extend) {
        int total = 0;
        for (const auto *side : {"left", "right", "top", "bottom"}) {
            const int amount = a.integer(side, 0, 0, 32768);
            total += amount;
            options[side] = amount;
        }
        if (!total) fail("Set at least one positive --left, --right, --top or --bottom margin.", 2);
    }
    if (create) {
        const int width = a.integer("width", 1024, 1, 32768), height = a.integer("height", 1024, 1, 32768);
        if (qint64(width) * height > 32000000) fail("Use a document of up to 32 megapixels.", 2);
        options["width"] = width;
        options["height"] = height;
        if (a.has("provider") && oma_doc_new(width, height, 72., 0)) fail("Cannot create the provider document.");
    }
    AssistController controller;
    if (a.has("provider")) {
        const auto program = QFileInfo(a.get("provider"));
        if (!program.isAbsolute() || !program.isFile() || !program.isExecutable())
            fail("Specify the absolute path to a trusted provider executable.", 3);
        model = "custom";
        controller.startProvider(a.command, program.absoluteFilePath(), text, false);
    } else {
        if (model != "lama") {
            const auto row = recipe(controller, model, a.command != "generate");
            model = row["id"].toString();
            const auto seed = a.integer("seed", QRandomGenerator::global()->bounded(2147483647), 0, 2147483646);
            options["seed"] = seed;
            result["seed"] = seed;
            result["backend"] = row["vulkan"].toBool() ? "Vulkan" : model.contains("-cuda") ? "CUDA" : "Omarchy";
        }
        checkInterrupt();
        controller.startLocal(a.command, model, text, options);
    }
    try {
        waitWhile([&] { return controller.running(); });
    } catch (...) {
        controller.cancelAndWait();
        throw;
    }
    if (!controller.ready()) fail(controller.error());
    result["model"] = model;
    if (model == "lama")
        result["backend"] = controller.progress().section(" · ", -1);
    else if (!controller.progress().isEmpty())
        result["warning"] = controller.progress();
    if (!controller.apply()) fail(controller.error());
}

static void fill(const Arguments &a, ColourPipeline &colour, const QSize &size, QJsonObject &result) {
    FillController controller(colour);
    bool applied = false;
    QObject::connect(&controller, &FillController::applied, [&] { applied = true; });
    if (a.command == "remove") {
        if (!a.has("stroke")) fail("Supply a removal path with --stroke.", 2);
        controller.setAiBrush(true);
        const auto path = stroke(a.get("stroke"), size, false);
        if (!controller.remove(path, a.number("diameter", 32, 1, 1000))) fail(controller.error());
    } else {
        const int context = a.integer("context", 0, 0, 512);
        if (context && context < 8) fail("Use --context 0 or a value from 8 to 512.", 2);
        if (!controller.start(context, true)) fail(controller.error());
    }
    waitWhile([&] { return controller.busy(); });
    if (a.command == "fill" && controller.ready()) controller.apply();
    if (!applied) fail(controller.error());
    result["model"] = "lama";
    result["backend"] = controller.lastBackend();
}

static void upscale(const Arguments &a, QJsonObject &result) {
    const int factor = a.integer("factor", 2, 2, 4);
    if (factor == 3) fail("Choose --factor 2 or 4.", 2);
    UpscaleController controller;
    bool applied = false;
    QObject::connect(&controller, &UpscaleController::applied, [&] { applied = true; });
    controller.beginFull(factor, a.integer("strength", 70, 0, 100));
    waitWhile([&] { return controller.running(); });
    if (!applied) fail(controller.error());
    result["model"] = "nomos8k";
    result["backend"] = controller.lastBackend();
}

QJsonObject processImage(const Arguments &a, const char *program) {
    if (a.command != "generate" && !a.has("input")) fail("Specify a source document with --input.", 2);
    if (!a.has("output")) fail("Specify a new output path with --output.", 2);
    for (const auto *name : {"input", "mask", "prompt-file"}) {
        if (!a.has(name) || (a.get(name) == "-" && !std::strcmp(name, "prompt-file"))) continue;
        const QFileInfo file(a.get(name));
        if (!file.isFile() || !file.isReadable()) fail(QString("Cannot read --%1 file.").arg(name), 3);
    }
    const QFileInfo out(a.get("output"));
    const auto format = out.suffix().toLower();
    if (a.maskOutput() && format != "png") fail("Use a PNG output for selection masks.", 2);
    if (!QStringList{"psd", "psb", "png", "jpg", "jpeg", "tif", "tiff", "webp", "exr"}.contains(format))
        fail("Choose a PSD, PSB, PNG, JPEG, TIFF, WebP or EXR output.", 2);
    validateOutput(a, out);
    QTemporaryDir stage(out.absolutePath() + "/.omaimage-ai-XXXXXX");
    if (!stage.isValid()) fail("Cannot write in the destination directory.", 5);
    QTemporaryDir profile;
    if (!profile.isValid()) fail("Cannot create a private processing directory.");
    qputenv("GIMP3_DIRECTORY", QFile::encodeName(profile.path()));
    qputenv("GIMP3_CACHEDIR", QFile::encodeName(profile.filePath("cache")));
    if (oma_engine_init(program)) fail("Could not initialize the image engine.");
    struct Shutdown {
        ~Shutdown() { oma_engine_shutdown(); }
    } shutdown;
    ColourPipeline colour;
    if (!colour.loadSettings()) fail(colour.error());
    RawController raw(colour);
    raw.installDeveloper();
    if (a.has("input")) {
        const auto path = QFileInfo(a.get("input")).absoluteFilePath();
        // Match the editor's RAW path with its default development
        // settings. Keep the source editable when exporting a layered file.
        if (raw.accepts(QUrl::fromLocalFile(path))) {
            const auto settings = RawController::toJson(omaraw::Settings{});
            if (oma_raw_open(qPrintable(path), settings.constData())) fail("Cannot develop the camera RAW input.", 3);
        } else if (oma_doc_open(qPrintable(path))) {
            fail("Cannot open the input document. Check the file type and contents.", 3);
        }
    }
    checkInterrupt();
    const QSize size(oma_doc_width(), oma_doc_height());
    QJsonObject result;
    QImage mask;
    if (a.maskOutput() || a.command == "fill" || a.command == "remove" || a.command == "edit")
        mask = selection(a, size, result);
    if (a.maskOutput()) {
        result["model"] = result.value("selectionModel");
        result["backend"] = result.value("selectionBackend");
    } else if (a.command == "fill" || a.command == "remove")
        fill(a, colour, size, result);
    else if (a.command == "upscale")
        upscale(a, result);
    else
        generate(a, result);
    result["width"] = oma_doc_width();
    result["height"] = oma_doc_height();
    result["output"] = out.absoluteFilePath();
    checkInterrupt();
    save(a, stage.filePath("result." + format), format, mask, colour);
    return result;
}
} // namespace ai_cli
