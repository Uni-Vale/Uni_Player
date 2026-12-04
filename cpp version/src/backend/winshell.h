// Windows shell identity (port of uni_audio/winshell.py): AppUserModelID + Start-menu shortcut.
// Both functions are no-ops on other platforms.
#pragma once

namespace uni::winshell {
void setProcessAppId();        // SetCurrentProcessExplicitAppUserModelID("UniAudio.Player")
void ensureShortcutAsync();    // creates/refreshes "UNI Audio.lnk" on a detached COM thread
}
