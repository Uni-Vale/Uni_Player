// User-visible startup errors.
//
// The player is a GUI process: if it fails before its window exists (lock not acquired, data
// directories not writable) a plain silent exit looks like "the program does not start" - which is
// exactly how it is reported by users.  These helpers show a native message box (Windows) / write
// to stderr (other platforms) and always log the text.
#pragma once
#include <QString>

namespace uni {

// Shows `text` in a blocking error box (Windows) or on stderr, and logs it as critical.
// UNI_AUDIO_NO_DIALOG=1 suppresses the box (used by automated tests / headless runs).
void showErrorDialog(const QString& title, const QString& text);

// True when a dialog may be shown: interactive session and not suppressed by the environment.
bool dialogsAllowed();

}  // namespace uni
