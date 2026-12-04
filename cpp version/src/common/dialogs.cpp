#include "common/dialogs.h"

#include <QDebug>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <cstdio>
#endif

namespace uni {

bool dialogsAllowed() {
    if (qEnvironmentVariableIsSet("UNI_AUDIO_NO_DIALOG")) return false;
#ifdef _WIN32
    // A message box in a session without a visible desktop would block forever.
    return GetProcessWindowStation() != nullptr && GetThreadDesktop(GetCurrentThreadId()) != nullptr;
#else
    return false;
#endif
}

void showErrorDialog(const QString& title, const QString& text) {
    qCritical().noquote() << title << ":" << text;
    if (!dialogsAllowed()) return;
#ifdef _WIN32
    MessageBoxW(nullptr, reinterpret_cast<const wchar_t*>(text.utf16()),
                reinterpret_cast<const wchar_t*>(title.utf16()), MB_ICONERROR | MB_OK | MB_SETFOREGROUND);
#else
    std::fprintf(stderr, "%s: %s\n", title.toUtf8().constData(), text.toUtf8().constData());
#endif
}

}  // namespace uni
