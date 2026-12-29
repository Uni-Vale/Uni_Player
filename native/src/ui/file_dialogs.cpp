#include "file_dialogs.h"

#include <QFileInfo>
#include <QUrl>
#include <QVariantList>
#include <uniwindow/app.h>

#include "bridge.h"
#include "common/i18n.h"
#include "fs_browser.h"

namespace uni {

namespace {
QVariantList toList(const QStringList& paths) { return QVariantList(paths.begin(), paths.end()); }
}  // namespace

void FileDialogs::browseFiles() {
    PickOptions o;
    o.title = i18n::tr("Открыть аудио или видео");
    o.confirm = i18n::tr("Открыть");
    o.types = {{i18n::tr("Аудио и видео"), fsutil::audioExts()}};
    o.folder = m_bridge.lastDir("queue");
    m_app.pickFiles([this](const PickResult& r) { if (r) m_bridge.openPaths(toList(r.paths)); }, o);
}

void FileDialogs::browseFolder() {
    PickOptions o;
    o.title = i18n::tr("Добавить папку с музыкой");
    o.confirm = i18n::tr("Выбрать эту папку");
    o.folder = m_bridge.lastDir("queue");
    m_app.pickFolder([this](const PickResult& r) { if (r) m_bridge.openPaths(toList(r.paths)); }, o);
}

void FileDialogs::browseExport() {
    const QFileInfo suggestion(QUrl(m_bridge.exportSuggestion()).toLocalFile());
    PickOptions o;
    o.title = i18n::tr("Сохранить трек с текущей скоростью и эффектами");
    o.confirm = i18n::tr("Сохранить");
    o.types = {{i18n::tr("MP3 320 kbps"), {"mp3"}}, {i18n::tr("FLAC без потерь"), {"flac"}}, {i18n::tr("WAV"), {"wav"}}};
    o.folder = suggestion.path();
    o.name = suggestion.fileName();
    m_app.pickSave([this](const PickResult& r) {
        if (r) m_bridge.exportAudio(r.path(), QFileInfo(r.path()).suffix());
    }, o);
}

void FileDialogs::browseCoverSave() {
    const QFileInfo suggestion(QUrl(m_bridge.coverSuggestion()).toLocalFile());
    PickOptions o;
    o.title = i18n::tr("Сохранить обложку");
    o.confirm = i18n::tr("Сохранить");
    o.folder = suggestion.path();
    o.name = suggestion.fileName();
    m_app.pickSave([this](const PickResult& r) { if (r) m_bridge.exportCover(r.path()); }, o);
}

void FileDialogs::browseCoverPick() {
    PickOptions o;
    o.title = i18n::tr("Выбрать обложку");
    o.confirm = i18n::tr("Выбрать");
    o.types = {{i18n::tr("Изображения"), fsutil::imageExts()}};
    o.folder = m_bridge.lastDir("cover");
    m_app.pickFile([this](const PickResult& r) { if (r) emit cropRequested(r.path()); }, o);
}

}  // namespace uni
