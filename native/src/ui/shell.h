// What the player adds to the Uni_GUI shell: title buttons, window options, its wording (ru / en)
// and the sync of the "window look" with the backend (port of ui/shell.py).
#pragma once
#include <QList>
#include <QObject>
#include <QPair>
#include <QTimer>
#include <QVariantMap>

namespace uni {

class Action;
class App;
class FileDialogs;
class UiBridge;

QVariantMap shellStrings();
// Window options of the "ОКНО" settings card; fixes the height, disables maximize / full screen.
void addWindowOptions(App& app);

// Open / add folder / export buttons; wording follows the language.
class TitleBar : public QObject {
    Q_OBJECT
public:
    TitleBar(App& app, UiBridge& bridge, FileDialogs& dialogs, QObject* parent = nullptr);

private:
    void retranslate();
    void refresh();

    App& m_app;
    UiBridge& m_bridge;
    QList<QPair<Action*, const char*>> m_buttons;
};

// The backend stays the owner of the look; the shell shows and edits it.  A backend value is pushed
// into the shell only when it *changes*, so the ~10 Hz state snapshots cannot undo a slider that is
// being dragged.
class ViewSync : public QObject {
    Q_OBJECT
public:
    ViewSync(App& app, UiBridge& bridge, QObject* parent = nullptr);

private:
    void pull();
    void push(const QString& key, const QVariant& value);
    void flush();

    App& m_app;
    UiBridge& m_bridge;
    QVariantMap m_seen;
    QVariantMap m_pending;
    QTimer m_timer;
};

}  // namespace uni
