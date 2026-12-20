#include "aicli.h"
#include "assistcontroller.h"
#include "localaisetup.h"
#include "verifiedruntime.h"
#include <QFileInfo>
#include <QJsonArray>
#include <unistd.h>

namespace ai_cli {
static void awaitCatalog(AssistController &controller) {
    waitWhile([&] { return controller.searching(); });
    if (!controller.catalogSucceeded()) fail(controller.catalogMessage());
}

QVariantMap recipe(AssistController &controller, const QString &model, bool edit, bool installing) {
    controller.discover();
    awaitCatalog(controller);
    const bool automatic = model == "auto" && !installing;
    for (const auto &entry : controller.models()) {
        const auto row = entry.toMap();
        const auto id = row["id"].toString();
        if (!automatic && id != model && !(model == "flux" && id.startsWith("flux2-klein-4b-sdcpp")) &&
            !((model == "z-image" || model == "zimage") && id.startsWith("z-image-turbo-sdcpp")))
            continue;
        if (edit && !row["edit"].toBool()) {
            if (automatic) continue;
            fail("This image model only supports generation. Choose an edit model such as flux.", 2);
        }
        if (!installing && !row["installed"].toBool()) {
            if (automatic) continue;
            fail("Model is not installed. Run omaimage ai install " + id + ".");
        }
        if (!installing && !row.value("fits", true).toBool()) {
            if (automatic) continue;
            fail(row["reason"].toString());
        }
        return row;
    }
    fail(automatic ? "No compatible installed model. Run omaimage ai list to check available recipes."
                   : "Unknown or unavailable image model. Run omaimage ai list.");
}

static QString state(const QVariantMap &row) {
    if (row["installed"].toBool()) return "installed";
    if (row["pending"].toBool()) return "installing";
    if (row["failed"].toBool()) return "failed";
    return "available";
}

static QJsonObject inventory() {
    LocalAiSetup setup;
    AssistController controller;
    setup.refresh();
    controller.discover();
    waitWhile([&] { return setup.inspecting() || controller.searching(); });
    QJsonArray models;
    QStringList messages;
    const auto add = [&](const QString &id, const QString &name, const QString &source, const QString &status,
                         const QStringList &tools, QJsonObject row = {}) {
        row["id"] = id;
        row["name"] = name;
        row["source"] = source;
        row["state"] = status;
        row["installed"] = status == "installed";
        row["commands"] = QJsonArray::fromStringList(tools);
        models.append(row);
        auto message = QString("%1  %2  %3  %4").arg(id, -32).arg(status, -10).arg(name, tools.join(", "));
        if (row.contains("percent")) message += QString("  %1%").arg(row["percent"].toInt());
        if (row.contains("reason")) message += "  " + row["reason"].toString();
        messages << message;
    };
    const QString bundled = setup.bundled() ? "installed" : "check bundle";
    add("yolox", "YOLOX Nano", "bundled", bundled, {"select"});
    add("sam2", "SAM 2.1 Hiera Tiny", "bundled", bundled, {"select", "refine"});
    add("lama", "LaMa", "bundled", bundled, {"fill", "remove", "extend"});
    add("nomos8k", "Nomos8k", "bundled", bundled, {"upscale"});
    const auto sam = setup.sam();
    add("sam3", "SAM 3", "huggingface", sam.value("state", "unknown").toString(), {"select", "refine"},
        {{"recommendedBackend", sam["backend"].toString()}, {"text", true}});
    for (const auto &entry : controller.models()) {
        const auto row = entry.toMap();
        QStringList tools{"generate"};
        if (row["edit"].toBool()) tools << "edit" << "extend";
        add(row["id"].toString(), row["name"].toString(), "server", state(row), tools,
            QJsonObject::fromVariantMap(row));
    }
    if (!setup.problem().isEmpty()) messages << setup.problem();
    if (!controller.catalogMessage().isEmpty()) messages << controller.catalogMessage();
    return {{"models", models},
            {"message", messages.join('\n')},
            {"sam3Status", setup.problem()},
            {"serverStatus", controller.catalogMessage()}};
}

static void inspect(LocalAiSetup &setup) {
    setup.refresh();
    waitWhile([&] { return setup.inspecting(); });
    if (!setup.problem().isEmpty()) fail(setup.problem());
}

static void runSetup(LocalAiSetup &setup, const Arguments &a, bool install) {
    if (!a.has("json"))
        QObject::connect(&setup, &LocalAiSetup::changed, &setup, [&setup, previous = QString()]() mutable {
            if (!setup.message().isEmpty() && setup.message() != previous) {
                previous = setup.message();
                std::fprintf(stderr, "%s\n", qPrintable(previous));
            }
        });
    if (install) {
        QUrl folder;
        if (a.has("from-dir")) {
            QFileInfo dir(a.get("from-dir"));
            if (!dir.isDir()) fail("Cannot open the SAM 3 weights directory.", 3);
            folder = QUrl::fromLocalFile(dir.absoluteFilePath());
        }
        QByteArray token;
        if (a.has("token-stdin")) {
            if (::isatty(STDIN_FILENO)) fail("Pipe a one-time read token to standard input.", 2);
            token = readStdin(4096, true).trimmed();
            if (token.isEmpty() || token.contains('\0')) fail("Invalid token input.", 2);
        }
        checkInterrupt();
        setup.installForBackend(QString::fromUtf8(token), folder, a.get("backend", "auto"));
        token.fill('\0');
    } else {
        setup.verify();
    }
    waitWhile([&] { return setup.busy(); });
    if (!setup.problem().isEmpty()) fail(setup.problem());
    if (setup.sam()["state"] != "installed") fail("SAM 3 is unavailable. Run omaimage ai install sam3.");
}

static QJsonObject installModel(const Arguments &a) {
    if (a.target == "sam3") {
        if (a.has("token-stdin") && a.has("from-dir")) fail("Choose --from-dir or --token-stdin.", 2);
        if (!QStringList{"auto", "cpu", "intel", "amd", "nvidia"}.contains(a.get("backend", "auto")))
            fail("Unknown SAM 3 backend.", 2);
        LocalAiSetup setup;
        inspect(setup);
        const auto status = setup.sam()["state"].toString();
        if (status == "incomplete") fail("Incomplete SAM 3 installation. Check Local AI Setup before retrying.");
        runSetup(setup, a, status == "missing");
        return {{"model", "sam3"}, {"state", "installed"}, {"message", "SAM 3 installed and verified."}};
    }
    if (a.has("backend") || a.has("token-stdin") || a.has("from-dir"))
        fail("--backend, --token-stdin and --from-dir apply only to SAM 3.", 2);
    AssistController controller;
    auto row = recipe(controller, a.target, false, true);
    const auto id = row["id"].toString();
    if (!row["installed"].toBool() && !row["pending"].toBool()) {
        checkInterrupt();
        controller.discover(id);
        awaitCatalog(controller);
        for (const auto &item : controller.models()) {
            if (item.toMap()["id"] == id) row = item.toMap();
        }
        if (row["failed"].toBool()) fail("Could not install this recipe. Check the model manager.");
    }
    const auto status = state(row) == "available" ? QStringLiteral("queued") : state(row);
    return {{"model", id},
            {"state", status},
            {"message", status == "installed" ? id + " is installed."
                                              : id + " " + status + ". Check omaimage ai list for progress."}};
}

static QJsonObject verifyModels(const Arguments &a) {
    const auto target = a.target.isEmpty() ? QStringLiteral("all") : a.target;
    const bool all = target == "all", bundled = all || target == "bundled";
    QStringList checked, skipped, warnings;
    using Task = VerifiedRuntime::Task;
    if (bundled || target == "sam2" || target == "sam2.1" || target == "yolox") {
        VerifiedRuntime selection(Task::Selection);
        checked << "yolox" << "sam2";
    }
    if (bundled || target == "lama") {
        VerifiedRuntime fill(Task::Fill);
        checked << "lama";
    }
    if (bundled || target == "nomos8k") {
        VerifiedRuntime upscale(Task::Upscale);
        checked << "nomos8k";
    }
    checkInterrupt();
    if (all || target == "sam3") {
        LocalAiSetup setup;
        inspect(setup);
        if (all && setup.sam()["state"] == "missing")
            skipped << "SAM 3 is not installed.";
        else {
            runSetup(setup, a, false);
            checked << "sam3";
        }
    }
    if (all || checked.isEmpty()) {
        AssistController controller;
        QStringList ids;
        if (all) {
            controller.discover();
            waitWhile([&] { return controller.searching(); });
            if (!controller.catalogMessage().isEmpty()) skipped << controller.catalogMessage();
            for (const auto &item : controller.models()) {
                const auto row = item.toMap();
                if (row["installed"].toBool()) ids << row["id"].toString();
            }
        } else {
            ids << recipe(controller, target, false, true)["id"].toString();
        }
        for (const auto &id : ids) {
            controller.verifyRecipe(id);
            awaitCatalog(controller);
            const auto row = controller.models().value(0).toMap();
            if (row["id"] != id) fail("Unexpected model verification response.");
            if (row.contains("reason")) warnings << id + " — " + row["reason"].toString();
            checked << id;
        }
    }
    QString message = "Verified " + checked.join(", ") + ".";
    if (!skipped.isEmpty()) message += "\n" + skipped.join(" ");
    if (!warnings.isEmpty()) message += "\n" + warnings.join('\n');
    return {{"verified", QJsonArray::fromStringList(checked)},
            {"skipped", QJsonArray::fromStringList(skipped)},
            {"warnings", QJsonArray::fromStringList(warnings)},
            {"message", message}};
}

QJsonObject manageModels(const Arguments &a) {
    if (a.command == "list") return inventory();
    if (a.command == "install") return installModel(a);
    return verifyModels(a);
}
} // namespace ai_cli
