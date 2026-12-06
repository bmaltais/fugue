#pragma once

// What an ssh host's (or a RunPod pod's) folders look like from here, from the host's last `models` answer (host_models.h) and the
// instance's settings: the model folders with the files found in each, and the fetch cache's room. Read-only text for the provider's
// row and for its Test (spec 8.7, "An SSH host"); no new helper operation: the list already says each file's root and the cache's room.

#include <QList>
#include <QString>
#include <QStringList>

#include "engine/host_models.h"
#include "engine/providers.h"

namespace fugue {

struct HostFolder {
    QString path;  // as the `models` setting has it, or as the helper reported it (an absolute path on the host)
    int files = 0; // model files the host's list holds under it
};

struct HostFolders {
    bool known = false;      // the host's list was read; false: the counts are not known (not "none")
    bool configured = false; // the `models` setting names them; false: the host's usual ones, the folders seen in its list
    QList<HostFolder> folders;
    int found() const;       // folders with at least one file
    QStringList empty() const; // paths of folders with none (missing, or nothing in them: the helper does not tell which)
};

// The `models` setting split at colons (empty entries dropped).
QStringList hostFolderSetting(const ProviderInstance &instance);
// The folders and their counts. A root the helper reported matches a setting entry that is the same path, or "~/x" for ".../x".
HostFolders hostFolders(const ProviderInstance &instance, const HostModelList &list);
// "Model folders found: 2 of 3. No models in /data/b." or "" when the list is not known.
QString hostFoldersText(const HostFolders &folders, const HostModelList &list);
// The fetch cache in one line: "Fetch cache: 310 GB free, limit 200 GB", or "No fetch cache: models must already be on the host".
// "" when nothing can be said yet (a host that was never asked, a helper too old to list).
QString hostCacheText(const ProviderInstance &instance, const HostModelList &list);

} // namespace fugue
