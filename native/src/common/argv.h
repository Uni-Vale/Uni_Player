// argv[1:] as Unicode strings (the ANSI argv on Windows loses names outside the code page).
#pragma once
#include <QString>
#include <QStringList>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#endif

namespace uni {

inline QStringList commandLineArgs(int argc, char** argv) {
    QStringList result;
#ifdef _WIN32
    int count = 0;
    if (LPWSTR* wide = CommandLineToArgvW(GetCommandLineW(), &count)) {
        for (int i = 1; i < count; ++i) result << QString::fromWCharArray(wide[i]);
        LocalFree(wide);
        return result;
    }
#endif
    for (int i = 1; i < argc; ++i) result << QString::fromLocal8Bit(argv[i]);
    return result;
}

}  // namespace uni
