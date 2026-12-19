// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors

#pragma once

#include <QString>
#include <QtGlobal>

enum class ProcessMode {
    SingleProcess,
    Daemon,
    UiClient,
};

inline ProcessMode &processModeRef()
{
    static ProcessMode s_mode = ProcessMode::SingleProcess;
    return s_mode;
}

inline ProcessMode processMode()
{
    return processModeRef();
}

inline void setProcessMode(ProcessMode mode)
{
    processModeRef() = mode;
}

inline bool isDaemon()
{
    return processMode() == ProcessMode::Daemon;
}

inline bool isUiClient()
{
    return processMode() == ProcessMode::UiClient;
}

inline bool isSingleProcess()
{
    return processMode() == ProcessMode::SingleProcess;
}

struct LaunchOptions
{
    bool selfCheck = false;
    bool ipcSelfTest = false;
    bool singleProcess = false;
    bool daemon = false;
    bool initialUiPending = false;
    bool ui = false;
    QString startupFile;
};

inline LaunchOptions parseLaunchOptions(int argc, char *argv[])
{
    LaunchOptions opts;
    if (!argv)
        return opts;

    for (int i = 1; i < argc; ++i) {
        if (!argv[i])
            continue;
        if (qstrcmp(argv[i], "--self-check") == 0) {
            opts.selfCheck = true;
        } else if (qstrcmp(argv[i], "--ipc-self-test") == 0) {
            opts.ipcSelfTest = true;
        } else if (qstrcmp(argv[i], "--single-process") == 0) {
            opts.singleProcess = true;
        } else if (qstrcmp(argv[i], "--daemon") == 0) {
            opts.daemon = true;
        } else if (qstrcmp(argv[i], "--initial-ui-pending") == 0) {
            opts.initialUiPending = true;
        } else if (qstrcmp(argv[i], "--ui") == 0) {
            opts.ui = true;
        } else {
            const QString arg = QString::fromLocal8Bit(argv[i]).trimmed();
            if (!arg.isEmpty() && !arg.startsWith(QLatin1Char('-')) && opts.startupFile.isEmpty())
                opts.startupFile = arg;
        }
    }
    return opts;
}
