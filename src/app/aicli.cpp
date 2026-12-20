// Terminal entry point. No QML, desktop session, recent files or recovery.
#include "aicli.h"
#include <QCommandLineParser>
#include <QGuiApplication>
#include <QJsonDocument>
#include <QThread>
#include <cmath>
#include <cerrno>
#include <csignal>
#include <exception>
#if defined(Q_OS_UNIX)
#include <poll.h>
#include <sys/stat.h>
#include <unistd.h>
#else
#include "../port/winshim.h"
#define POLLIN 1
#define POLLERR 2
#define POLLNVAL 4
struct pollfd { int fd; short events; short revents; };
#endif
#include <cstddef>
#include "../core/api/bridge.h"
#include <QCoreApplication>
#include <cstdio>

namespace ai_cli {
const char help[] = R"(OmaImage

  omaimage [image ...]             Open the editor
  omaimage --setup-ai              Open Local AI Setup in the editor
  omaimage ai COMMAND [options]    Run without a display
  omaimage ai COMMAND --help       Show options for a command
  omaimage skill [--help]          Check or manage the bundled agent skill
  omaimage --version               Print the OmaImage version

Local AI commands
  list       Show bundled tools, SAM 3 and compatible local recipes
  install    Install SAM 3 or a local image model
  verify     Check the installed models offline
  select     Save a selection as a grayscale PNG mask
  refine     Refine the edges of a saved mask
  fill       Remove a selection and rebuild the background with LaMa
  remove     Paint a removal stroke, optionally limited by a mask
  upscale    Enlarge the document by 2x or 4x with Nomos8k
  generate   Generate an image or add a generated layer
  edit       Edit a whole image or a selection using a prompt
  extend     Expand the canvas with LaMa or FLUX

Examples
  omaimage ai list --json
  omaimage ai select subject -i photo.jpg -o mask.png
  omaimage ai fill -i photo.jpg --text "red car" -o repaired.psd
  omaimage ai generate --model flux --prompt "a snowy valley" -o valley.png
  omaimage ai extend -i photo.jpg --right 256 -o wide.png

Only install requests model downloads. Output paths are new files by default.
)";

static volatile std::sig_atomic_t interrupted = 0;

void checkInterrupt() {
    if (interrupted) throw Error{128 + interrupted, "Cancelled."};
}

void fail(const QString &message, int code) {
    checkInterrupt();
    throw Error{code, message.isEmpty() ? QStringLiteral("The operation failed.") : message};
}

void waitWhile(const std::function<bool()> &busy) {
    while (busy()) {
        checkInterrupt();
        QCoreApplication::processEvents(QEventLoop::AllEvents, 25);
        if (busy()) QThread::msleep(10);
    }
    checkInterrupt();
}

// A producer can leave its pipe open indefinitely. Bound both the read
// size and the time between cancellation checks, including on a terminal.
QByteArray readStdin(int limit, bool singleLine) {
    QByteArray bytes;
#if defined(Q_OS_UNIX)
    pollfd fd{STDIN_FILENO, POLLIN, 0};
    const int stdinFd = STDIN_FILENO;
#else
    pollfd fd{0, POLLIN, 0};
    const int stdinFd = 0;
#endif
    while (bytes.size() <= limit) {
        checkInterrupt();
#if defined(Q_OS_UNIX)
        const int ready = ::poll(&fd, 1, 100);
        if (!ready || (ready < 0 && errno == EINTR)) continue;
        if (ready < 0 || (fd.revents & (POLLERR | POLLNVAL))) fail("Cannot read standard input.", 3);
#else
        const int ready = oma_poll_stdin(100);
        if (ready < 0) fail("Cannot read standard input.", 3);
        if (!ready) continue;
#endif
        char chunk[4096];
        const auto n = ::read(stdinFd, chunk, qMin<qsizetype>(sizeof(chunk), limit + 1 - bytes.size()));
        if (n < 0 && (errno == EINTR || errno == EAGAIN)) continue;
        if (n < 0) fail("Cannot read standard input.", 3);
        if (!n) break;
        bytes.append(chunk, n);
        if (singleLine && bytes.contains('\n')) {
            bytes.truncate(bytes.indexOf('\n'));
            break;
        }
    }
    checkInterrupt();
    if (bytes.size() > limit) fail("Standard input exceeds the size limit.", 2);
    return bytes;
}

int Arguments::integer(const QString &name, int fallback, int low, int high) const {
    if (!has(name)) return fallback;
    bool ok = false;
    const int value = get(name).toInt(&ok);
    if (!ok || value < low || value > high)
        fail(QString("--%1 requires an integer from %2 to %3.").arg(name).arg(low).arg(high), 2);
    return value;
}

double Arguments::number(const QString &name, double fallback, double low, double high) const {
    if (!has(name)) return fallback;
    bool ok = false;
    const double value = get(name).toDouble(&ok);
    if (!ok || !std::isfinite(value) || value < low || value > high)
        fail(QString("--%1 requires a number from %2 to %3.").arg(name).arg(low).arg(high), 2);
    return value;
}

// Qt warns when values() is called for a switch. Record which options
// have arguments as they are declared, including short and long aliases.
class AIOptionParser final : public QCommandLineParser {
public:
    bool addOption(const QCommandLineOption &option) {
        if (!QCommandLineParser::addOption(option)) return false;
        if (!option.valueName().isEmpty()) valuedNames.append(option.names());
        return true;
    }
    QStringList optionValues(const QString &name) const {
        return valuedNames.contains(name) ? values(name) : QStringList{};
    }

private:
    QStringList valuedNames;
};

static void selectionOptions(AIOptionParser &p, const Arguments &a) {
    if (a.command == "select")
        p.addPositionalArgument("tool", "Choose subject, people, animal, sky or object (default).", "[tool]");
    else if (a.command != "refine")
        p.addOption({"select", "Select subject, people, animal, sky or object.", "tool"});
    p.addOption(
        {a.maskOutput() ? "model" : "selection-model", "auto (default), sam2 or sam3. Text requires SAM 3.", "name"});
    p.addOption({"mask", "Start from a matching grayscale PNG. White selects. Required for refine.", "file"});
    if (a.command != "refine") p.addOption({"rect", "Start from a rectangle in pixels.", "X,Y,W,H"});
    p.addOption({"text", "Find an object by description with SAM 3.", "words"});
    p.addOption({"point", "Include this pixel with SAM.", "X,Y"});
    p.addOption({"exclude", "Exclude this pixel with SAM.", "X,Y"});
    p.addOption({"box", "Select the object within these corners.", "X0,Y0,X1,Y1"});
    p.addOption({"add-area", "Start a new selection area and keep the previous one."});
    p.addOption({"brush", "Guide SAM with a stroke. Quote paths like '12,40;30,55'.", "path"});
    p.addOption({"paint", "Paint pixels into this area.", "path"});
    p.addOption({"erase", "Erase painted or selected pixels.", "path"});
    p.addOption({"refine-brush", "Brush edge detail into this area.", "path"});
    p.addOption({"brush-size", "Selection brush diameter in pixels (default 20).", "px"});
    p.addOption({"fine", "Refine fine edges on each area (default for refine)."});
    p.addOption({"radius", "Edge detection radius, 0 to 32 pixels.", "px"});
    p.addOption({"shift", "Move edges by -8 to 8 pixels.", "px"});
    p.addOption({"feather", "Feather edges by 0 to 8 pixels.", "px"});
    p.addOption({"invert", "Invert the combined selection."});
    if (a.maskOutput()) p.addOption({"removal-mask", "Include the editor's object removal margin."});
    if (a.maskOutput() || a.command == "fill")
        p.addOption({"delete-margin", "Grow eligible object edges by 0 to 8 pixels for removal.", "px"});
}

static void imageOptions(AIOptionParser &p, const Arguments &a) {
    const QString &cmd = a.command;
    p.addOption({{"i", "input"},
                 cmd == "generate" ? "Optional document for a new generated layer." : "Source document.",
                 "file"});
    p.addOption({{"o", "output"},
                 a.maskOutput() ? "Grayscale PNG mask." : "New PSD, PSB, PNG, JPEG, TIFF, WebP or EXR.",
                 "file"});
    p.addOption({"force", "Replace an existing regular output file. Inputs remain protected."});
    p.addOption({"cpu", "Use CPU processing. local image recipes require a GPU."});
    if (a.maskOutput() || cmd == "fill" || cmd == "edit" || cmd == "remove") selectionOptions(p, a);
    if (cmd == "fill") p.addOption({"context", "Surrounding pixels for LaMa, 8 to 512 or 0 for automatic.", "px"});
    if (cmd == "remove") {
        p.addOption({"stroke", "Removal path in pixels, e.g. '20,30;40,50'.", "path"});
        p.addOption({"diameter", "Removal brush diameter, 1 to 1000 pixels (default 32).", "px"});
    }
    if (cmd == "upscale") {
        p.addOption({"factor", "Enlargement, 2 (default) or 4.", "n"});
        p.addOption({"strength", "AI detail strength, 0 to 100 (default 70).", "percent"});
    }
    if (cmd == "generate" || cmd == "edit" || cmd == "extend") {
        p.addOption({"model",
                     cmd == "extend" ? "lama (default without prompt), flux or a local edit recipe."
                                     : "auto (default), flux, z-image (generation only) or a recipe ID.",
                     "name"});
        p.addOption({"prompt", "Prompt of up to 4096 characters.", "words"});
        p.addOption({"prompt-file", "Read UTF-8 text from a file or - for stdin.", "path"});
        p.addOption({"seed", "Random seed, 0 to 2147483646.", "n"});
        if (cmd != "extend")
            p.addOption(
                {"provider", "Run this trusted executable instead. It can send data off this computer.", "path"});
    }
    if (cmd == "generate") {
        p.addOption({"width", "Width for a new document (default 1024).", "px"});
        p.addOption({"height", "Height for a new document (default 1024).", "px"});
    }
    if (cmd == "extend")
        for (const auto side : {"left", "right", "top", "bottom"})
            p.addOption({side, QString("Add pixels on the %1.").arg(side), "px"});
}

static bool parse(Arguments &a, const QStringList &args) {
    const auto &cmd = a.command;
    AIOptionParser p;
    p.addOption({{"h", "help"}, "Show this help."});
    p.addOption({"json", "Print one machine-readable result to standard output."});
    if (cmd != "install")
        p.addOption({"device", "Override the editor preference for this command, auto or cpu.", "name"});
    if (cmd == "install") {
        p.setApplicationDescription(
            "Only install requests downloads. SAM 3 requires approved access at https://huggingface.co/facebook/sam3 "
            "and an existing login, a one-time token or local files.");
        p.addPositionalArgument("model", "sam3, flux, z-image or an exact local image recipe ID.");
        p.addOption({"token-stdin", "Read a model access token from a pipe for SAM 3."});
        p.addOption({"from-dir", "Install from previously downloaded SAM 3 weights.", "directory"});
        p.addOption({"backend", "SAM 3 runtime, auto (default), cpu, intel, amd or nvidia.", "name"});
    } else if (cmd == "verify") {
        p.addPositionalArgument(
            "model", "all (default), bundled, sam2, yolox, lama, nomos8k, sam3, flux, z-image or a recipe ID.",
            "[model]");
        p.setApplicationDescription("Check bundled integrity, SAM 3 files and runtime, and installed local image "
                                    "runtimes. No image generation or downloads.");
    } else if (cmd == "list") {
        p.setApplicationDescription("Show local AI models, installation status and supported commands.");
    } else if (a.maskOutput() || cmd == "fill" || cmd == "remove" || cmd == "upscale" || cmd == "generate" ||
               cmd == "edit" || cmd == "extend") {
        if (a.maskOutput() || cmd == "fill" || cmd == "remove" || cmd == "edit")
            p.setApplicationDescription("Use zero-based pixels from the top left. Prompts, strokes and --add-area run "
                                        "in order. A new box or description starts a fresh prediction for that area.");
        imageOptions(p, a);
    } else {
        fail("Unknown AI command. Run omaimage ai --help.", 2);
    }
    if (!p.parse(QStringList{"omaimage"} + args)) fail(p.errorText(), 2);
    if (p.isSet("help")) {
        auto usage = p.helpText();
        usage.replace(QCoreApplication::arguments().first() + " [options]", "omaimage ai " + cmd + " [options]");
        std::fputs(qPrintable(usage), stdout);
        return false;
    }
    const auto positional = p.positionalArguments();
    if (positional.size() > ((cmd == "select" || cmd == "install" || cmd == "verify") ? 1 : 0))
        fail("Unexpected argument. Run omaimage ai " + cmd + " --help.", 2);
    a.target = positional.value(0);
    if (cmd == "install" && a.target.isEmpty()) fail("Specify a model to install.", 2);
    const QStringList steps{"text", "point", "exclude", "box", "add-area", "brush", "paint", "erase", "refine-brush"};
    QHash<QString, int> seen;
    for (auto name : p.optionNames()) {
        if (name == "i") name = "input";
        if (name == "o") name = "output";
        const auto index = seen[name]++;
        const auto values = p.optionValues(name);
        const auto value = values.value(index);
        if (!values.isEmpty() && value.isEmpty()) fail("--" + name + " needs a value.", 2);
        if (steps.contains(name))
            a.steps.append({name, value});
        else if (index != 0)
            fail("Only give --" + name + " once.", 2);
        a.options.insert(name, value);
    }
    return true;
}

static void print(const QJsonObject &result, bool json) {
    if (json) {
        std::puts(QJsonDocument(result).toJson(QJsonDocument::Compact).constData());
    } else if (!result["ok"].toBool()) {
        std::fprintf(stderr, "omaimage: %s\n", qPrintable(result["error"].toString()));
    } else if (result.contains("output")) {
        std::printf("%s (%d x %d)\n", qPrintable(result["output"].toString()), result["width"].toInt(),
                    result["height"].toInt());
        if (result.contains("warning")) std::fprintf(stderr, "%s\n", qPrintable(result["warning"].toString()));
    } else {
        std::puts(qPrintable(result["message"].toString()));
    }
}
} // namespace ai_cli

int runAiCli(int argc, char **argv) {
    using namespace ai_cli;
    QStringList args;
    for (int i = 1; i < argc; ++i) args << QString::fromLocal8Bit(argv[i]);
    if (args.first() == "ai" || args.first() == "--ai") args.removeFirst();
    if (args.isEmpty() || args.first() == "--help" || args.first() == "-h") {
        std::fputs(help, stdout);
        return 0;
    }
    if (args == QStringList{"--version"}) {
        std::puts(oma_engine_version());
        return 0;
    }
    if (args.first() == "--json" && args.size() > 1) args.append(args.takeFirst());
    Arguments a;
    a.command = args.takeFirst();
    bool json = args.contains("--json");
    // Qt must never consume a prompt as a platform option or enter a desktop session.
    ::umask(0077);
    qputenv("QT_QPA_PLATFORM", "offscreen");
    qputenv("QT_QPA_PLATFORMTHEME", "generic");
    qputenv("QT_IM_MODULE", "compose");
    qputenv("DISABLE_MANGOHUD", "1");
    qputenv("GSETTINGS_BACKEND", "memory");
    int count = 1;
    char *program[] = {argv[0], nullptr};
    QGuiApplication app(count, program);
    app.setApplicationName("omaimage");
    app.setOrganizationName("omaimage");
    std::signal(SIGINT, [](int sig) { interrupted = sig; });
    std::signal(SIGTERM, [](int sig) { interrupted = sig; });
    QJsonObject result;
    int code = 0;
    try {
        if (!parse(a, args)) return 0;
        json = a.has("json");
        if (a.has("cpu") && a.has("device")) fail("Choose --cpu or --device.", 2);
        if (a.has("device") && a.get("device") != "auto" && a.get("device") != "cpu")
            fail("Choose --device auto or --device cpu.", 2);
        if (a.has("cpu") || a.has("device")) qputenv("OMA_GPU_BACKEND", a.get("device", "cpu").toLatin1());
        result = a.command == "list" || a.command == "verify" || a.command == "install" ? manageModels(a)
                                                                                        : processImage(a, argv[0]);
    } catch (const Error &e) {
        code = e.code;
        result["error"] = e.message;
    } catch (const std::exception &e) {
        code = 4;
        result["error"] = QString::fromUtf8(e.what());
    }
    result["ok"] = code == 0;
    result["code"] = code;
    result["command"] = a.command;
    print(result, json);
    return code;
}
