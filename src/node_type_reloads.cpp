#include "node_type_reloads.h"

namespace fugue {

void followNodeTypeReloads(RegistryReloader &reloader, const AppObjects &objects) {
    QObject::connect(&reloader, &RegistryReloader::reloaded, &reloader, [objects] {
        if (objects.canvasModel)
            objects.canvasModel->refreshNodeTypes();
        if (objects.workflows)
            objects.workflows->refreshNodeTypes();
        if (objects.runs)
            objects.runs->refreshNodeTypes();
        if (objects.settings)
            objects.settings->packs()->refresh();
        if (objects.nodeLibrary)
            objects.nodeLibrary->refresh();
        if (objects.modelBrowser)
            objects.modelBrowser->changed();
        if (objects.canvasActions) // an action's nodes may be installed, or gone, now
            objects.canvasActions->refresh();
    });
    // The Get ready sheet installed or trusted a pack (#379): the same reload as the Packs page.
    if (objects.workflows)
        QObject::connect(objects.workflows->readiness(), &ReadinessSheet::packsModified, &reloader, &RegistryReloader::reload);
    // Queued: the save's own call (a menu, a button) is over before every row is made again.
    if (objects.canvasModel)
        QObject::connect(objects.canvasModel->groups(), &GroupEdit::librarySaved, &reloader, &RegistryReloader::reload,
                         Qt::QueuedConnection);
    if (objects.settings) {
        QObject::connect(objects.settings->packs(), &PacksModel::packsModified, &reloader, &RegistryReloader::reload);
        if (objects.canvasModel) // a library group renamed in Settings: the workflow shown follows its new id (#74)
            QObject::connect(objects.settings->packs(), &PacksModel::libraryGroupRenamed,
                             objects.canvasModel->groups(),
                             &GroupEdit::followLibraryRename);
        QObject::connect(objects.settings, &SettingsModel::changed, &reloader, &RegistryReloader::reloadSoon);
    }
}

} // namespace fugue
