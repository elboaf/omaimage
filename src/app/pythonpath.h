// The Python interpreter the app drives (bridges, installers). On Windows it
// resolves from PATH like any other program; setup-windows.ps1 documents the
// requirement. The -IBSu flags are portable CPython isolation flags.
#pragma once
#include <QString>
#include <QFileInfo>

inline QString pythonInterpreter() {
#if defined(Q_OS_UNIX)
    return QStringLiteral("/usr/bin/python3");
#else
    return QStringLiteral("python3");
#endif
}

inline QString helperPath() {
#if defined(Q_OS_UNIX)
    return QStringLiteral("/usr/bin:/bin");
#else
    return QStringLiteral("");  // inherit the user's PATH
#endif
}
