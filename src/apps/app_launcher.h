#pragma once

// How the App view's app is started from outside the window (#398, epic #397, spec 12.18): "Add to launcher" and "Remove from
// launcher" (a desktop entry, apps/launcher_entries.h) and "Open in Fugue" (the full window, in a process of its own). One
// object for the page's two buttons, in the normal window's App view and in the app's own window; QML only asks.
//
// The app it works on is the shown tab's: its file when it has one, else the template folder it was opened from (resolveApp
// names it by the template's id when the catalog has it). In an app's own window the app is the one `--app` named, which also
// covers a package. A tab with neither (a new unsaved workflow) is not available: there is nothing a launcher could start.

#include <QHash>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QtQmlIntegration/qqmlintegration.h>

#include <functional>
#include <optional>

#include "apps/app_ref.h"
#include "apps/launcher_entries.h"

namespace fugue {

class AppView;
class Workflows;

class AppLauncher : public QObject {
    Q_OBJECT
    QML_ELEMENT
    QML_UNCREATABLE("made in C++, read through App")
    // The shown app can have an entry and be opened in the full window.
    Q_PROPERTY(bool available READ available NOTIFY changed)
    // The app has an entry now.
    Q_PROPERTY(bool listed READ listed NOTIFY changed)
    // The shown app is a package (a `.fugueapp` from a file) that is ready to run and not kept yet: Keep this app is offered (#394).
    Q_PROPERTY(bool keepable READ keepable NOTIFY changed)

public:
    // Starts a new Fugue with these arguments: its process, 0 when it could not be started.
    using Spawn = std::function<qint64(const QStringList &arguments)>;
    // When a process began, 0 when there is none (engine/queue.h, processStartTime): a process id is used again, its start is not.
    using Began = std::function<qint64(qint64 process)>;

    // `entries` is where the entries go (a test gives a scratch folder); `spawn` starts a new Fugue with these arguments (the
    // default starts this program, detached).
    // `roots` empty: the templates are looked up through the roots Workflows has now (they change when new templates are fetched).
    AppLauncher(AppView *view, Workflows *workflows, QList<TemplateRoot> roots, const Registry *registry, LauncherEntries entries = LauncherEntries(),
                Spawn spawn = {}, QObject *parent = nullptr);

    bool available() const { return m_app.has_value(); }
    bool listed() const { return m_app && m_entries.has(refOf()); }
    bool keepable() const;

    // The window of an app opened by `--app`: that app, whatever the shown tab says.
    void setApp(const AppRef &app);

    // "Keep this app" (#394): installs the package the shown app was opened from into the person's apps (the apps folder, as a
    // template) and adds its launcher entry, so it starts by name from then on. Offered once the app is ready (the one Get ready
    // sheet has run). The packs it carries were installed by that sheet; the folder keeps them too.
    Q_INVOKABLE void keep();
    Q_INVOKABLE void add();
    Q_INVOKABLE void remove();
    // The full window, with the app's workflow in a tab (`fugue --edit <ref>`).
    Q_INVOKABLE void openInFugue();
    // The app's own window, in a process of its own (`fugue --app <ref>`, the saved app): This app's corner list in the left bar. `unsaved`:
    // the tab has changes its file does not, which the new window will not show, so the notice says so. While the window this one started
    // for the app is still open, a second press says that instead of starting another (a Wayland client cannot raise another's window).
    Q_INVOKABLE void openOwnWindow(bool unsaved = false);
    void setBegan(Began began) { m_began = std::move(began); } // a test's; the real one asks the kernel

signals:
    void changed();
    // One quiet line: a failure, or the entry made or removed.
    void notice(const QString &text);

private:
    void refresh();
    QList<TemplateRoot> roots() const;
    // A new Fugue in the project this window runs in: a project's root is in the environment, the Default's is said, because a Fugue
    // started with no word of it opens the project a person last worked in.
    qint64 start(QStringList arguments) const;
    // What the entry is for: the kept app's id once kept, else the app's own ref.
    QString refOf() const { return m_kept.isEmpty() ? m_app->ref : m_kept; }

    AppView *m_view;
    Workflows *m_workflows;
    QList<TemplateRoot> m_roots;
    const Registry *m_registry;
    LauncherEntries m_entries;
    Spawn m_spawn;
    Began m_began;
    struct Window {
        qint64 process = 0;
        qint64 began = 0;
    };
    QHash<QString, Window> m_windows; // each app's own window this one started, by the app's ref
    std::optional<AppRef> m_app;
    std::optional<AppRef> m_fixed;
    QString m_candidate;
    QString m_kept; // the template id of the shown package once kept
};

} // namespace fugue
