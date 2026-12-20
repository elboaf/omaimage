// Process containment and tree-wide termination that work on both platforms.
// On Unix this wraps QProcess::setUnixProcessParameters and the process-group
// signals; on Windows the child stays windowless (QProcess passes
// CREATE_NO_WINDOW for console processes) and a group kill walks the process
// tree by parent id, which is the closest equivalent of kill(-pgid).
#pragma once

#include <QProcess>

#if !defined(Q_OS_UNIX)
#include <windows.h>
#include <tlhelp32.h>
#endif

inline void containProcess(QProcess *process) {
#if defined(Q_OS_UNIX)
    process->setUnixProcessParameters(QProcess::UnixProcessFlag::CreateNewSession |
                                      QProcess::UnixProcessFlag::CloseFileDescriptors);
#else
    Q_UNUSED(process);
#endif
}

// Ask the whole helper tree to exit (the SIGTERM grade).
inline void terminateTree(QProcess &process) {
#if defined(Q_OS_UNIX)
    const auto pid = process.processId();
    if (pid > 1 && ::getpgid(pid) == pid) ::kill(-pid, SIGTERM);
    else process.terminate();
#else
    process.terminate();
#endif
}

// Hard-stop the whole helper tree. Windows walks the child tree from the
// toolhelp snapshot because QProcess::kill reaches only the direct child.
inline void killTree(QProcess &process) {
#if defined(Q_OS_UNIX)
    const auto pid = process.processId();
    if (pid > 1 && ::getpgid(pid) == pid) ::kill(-pid, SIGKILL);
    else process.kill();
#else
    const DWORD root = DWORD(process.processId());
    if (!root) { process.kill(); return; }
    // Walk repeatedly: killing a parent orphans grandchildren mid-snapshot.
    for (int round = 0; round < 8; ++round) {
        HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (snapshot == INVALID_HANDLE_VALUE) break;
        bool removed = false;
        PROCESSENTRY32 entry{};
        entry.dwSize = sizeof(entry);
        if (Process32First(snapshot, &entry)) {
            do {
                if (entry.th32ParentProcessID == root || entry.th32ProcessID == root) {
                    HANDLE victim = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, entry.th32ProcessID);
                    if (victim) {
                        if (WaitForSingleObject(victim, 0) == WAIT_TIMEOUT) {
                            TerminateProcess(victim, 1);
                            removed = true;
                        }
                        CloseHandle(victim);
                    }
                }
            } while (Process32Next(snapshot, &entry));
        }
        CloseHandle(snapshot);
        if (!removed) break;
    }
    process.kill();
#endif
}
