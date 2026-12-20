#include "agentskill.h"
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSettings>
#include <cstdio>
#include <unistd.h>

namespace {
const char usage[] = R"(Manage the OmaImage agent skill for the current user.

  omaimage skill [--json]           Show the guide and registration paths
  omaimage skill --link [--json]    Link the skill and enable automatic setup
  omaimage skill --unlink [--json]  Remove this copy's links and disable setup
  omaimage skill --setup [--json]   Register at install time unless disabled

Existing custom skills are preserved. Start a new agent session after changes.
)";

QString skillFolder()
{
    // Resolve against the executable, never a caller's working directory.
    const QString dir = QCoreApplication::applicationDirPath();
    return QDir::cleanPath(dir + (dir.endsWith("/build/core")
        ? "/../../skills/omaimage" : "/../../share/omaimage/skills/omaimage"));
}

QStringList skillPlaces()
{
    const QString home = QDir::homePath();
    QStringList places{home + "/.agents/skills"};
    const auto add = [&places](const QString &base, const QString &suffix) {
        if (QDir::isAbsolutePath(base) && QFileInfo(base).isDir())
            places << QDir::cleanPath(base + suffix);
    };
    add(qEnvironmentVariable("CODEX_HOME", home + "/.codex"), "/skills");
    add(qEnvironmentVariable("CLAUDE_CONFIG_DIR", home + "/.claude"), "/skills");
    add(home + "/.pi", "/agent/skills");
    add(home + "/.gemini", "/config/skills");
    add(home + "/.hermes", "/skills");
    const QDir profiles(home + "/.hermes/profiles");
    for (const auto &profile : profiles.entryList(QDir::Dirs | QDir::NoDotAndDotDot))
        add(profiles.filePath(profile), "/skills");
    places.removeDuplicates();
    return places;
}

enum class Action { Status, Link, Unlink, Setup };

QJsonObject manageSkill(Action action)
{
    const QString folder = skillFolder();
    const QString guide = folder + "/SKILL.md";
    QSettings settings;
    const bool disabled = settings.value("agentSkill/disabled", false).toBool();
    const bool link = action == Action::Link || (action == Action::Setup && !disabled);
    const bool unlink = action == Action::Unlink;
    QJsonObject result{{"command", "skill"}, {"skill", guide}, {"disabled", disabled}};
    int code = 0;
#if defined(Q_OS_UNIX)
    if ((link || unlink) && geteuid() == 0) {
#else
    if (false) {
#endif
        code = 2;
        result["error"] = "Run skill registration as your desktop user.";
    } else if (!unlink && (!QFileInfo(guide).isFile() || !QFileInfo(guide).isReadable())) {
        code = 3;
        result["error"] = "The OmaImage agent skill is missing or unreadable. Reinstall the complete package.";
    }
    int linked = 0;
    QJsonArray places;
    if (!code) {
        for (const QString &place : skillPlaces()) {
            const QString path = place + "/omaimage";
            QFileInfo info(path);
            const auto ours = [&] { return info.isSymLink() && info.symLinkTarget() == folder; };
            // Create without replacement, even if another installer just ran.
            if (link && !info.isSymLink() && !info.exists()) {
                if (QDir().mkpath(place))
#if defined(Q_OS_UNIX)
                    ::symlink(QFile::encodeName(folder).constData(), QFile::encodeName(path).constData());
#else
                    QFile::copy(guide, path); // no symlink privilege assumed
#endif
                info.refresh();
            } else if (unlink && ours()) {
                QFile::remove(path);
                info.refresh();
            }
            const bool correct = ours();
            const bool conflict = !correct && (info.isSymLink() || info.exists());
            if (correct) ++linked;
            QJsonObject row{{"path", path}, {"linked", correct}, {"conflict", conflict}};
            if (conflict) row["note"] = "Existing skill preserved";
            if ((link && !correct) || (unlink && correct)) {
                if (!conflict) row["note"] = "Cannot change skill link";
                code = 4;
            }
            places.append(row);
        }
        if (code) result["error"] = "Some skill locations could not be updated. Check the listed paths.";
        if (link || unlink) {
            settings.setValue("agentSkill/disabled", unlink);
            settings.setValue("agentSkill/registered", folder);
            settings.sync();
            result["disabled"] = unlink;
            if (settings.status() != QSettings::NoError) {
                code = 5;
                result["error"] = "Could not save your skill registration preference.";
            }
        }
    }
    result["places"] = places;
    result["linked"] = linked;
    result["code"] = code;
    result["ok"] = code == 0;
    return result;
}
}

void registerInstalledAgentSkill()
{
#if defined(Q_OS_UNIX)
    if (geteuid() == 0 || !QCoreApplication::applicationDirPath().endsWith("/libexec/omaimage")) return;
#else
    if (!QCoreApplication::applicationDirPath().endsWith("/libexec/omaimage", Qt::CaseInsensitive)) return;
#endif
    const QSettings settings;
    if (settings.value("agentSkill/disabled", false).toBool() ||
        settings.value("agentSkill/registered").toString() == skillFolder()) return;
    manageSkill(Action::Setup);
}

int runAgentSkill(int argc, char **argv)
{
    int count = 1;
    char *program[] = {argv[0], nullptr};
    QCoreApplication app(count, program);
    app.setApplicationName("omaimage");
    app.setOrganizationName("omaimage");
    QStringList args;
    for (int i = 2; i < argc; ++i) args << QString::fromUtf8(argv[i]);
    if (args == QStringList{"--help"} || args == QStringList{"-h"}) {
        std::fputs(usage, stdout);
        return 0;
    }
    const bool json = args.removeOne("--json");
    Action action = Action::Status;
    QJsonObject result;
    if (args == QStringList{"--link"}) action = Action::Link;
    else if (args == QStringList{"--unlink"}) action = Action::Unlink;
    else if (args == QStringList{"--setup"}) action = Action::Setup;
    else if (!args.isEmpty())
        result = {{"command", "skill"}, {"ok", false}, {"code", 2},
                  {"error", "Invalid skill options. Run omaimage skill --help."}};
    if (result.isEmpty()) result = manageSkill(action);
    if (json) {
        std::puts(QJsonDocument(result).toJson(QJsonDocument::Compact).constData());
    } else {
        if (result.contains("skill")) std::puts(qPrintable(result["skill"].toString()));
        for (const auto &entry : result["places"].toArray()) {
            const auto row = entry.toObject();
            const QString state = row["note"].toString(row["linked"].toBool() ? "Linked" : "Unlinked");
            std::printf("%s  %s\n", qPrintable(state), qPrintable(row["path"].toString()));
        }
        if (result["disabled"].toBool()) std::puts("Automatic setup disabled. Run omaimage skill --link to enable it.");
        else if (result["linked"].toInt()) std::puts("Start a new agent session to use the OmaImage skill.");
        else if (result["ok"].toBool()) std::puts("Run omaimage skill --link to register the skill.");
        if (!result["ok"].toBool()) std::fprintf(stderr, "%s\n", qPrintable(result["error"].toString()));
    }
    return result["code"].toInt();
}
