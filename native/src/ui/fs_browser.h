// Media extensions offered in the file dialogs and path helpers (port of ui/fs_browser.py).
#pragma once
#include <QString>
#include <QStringList>

namespace uni::fsutil {

QStringList audioExts();                    // without the dot, sorted
QStringList imageExts();
QString pyDirname(const QString& path);     // os.path.dirname

}  // namespace uni::fsutil
