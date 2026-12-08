#pragma once

// The models an action's `model` input can be given, for a panel that has no node to pick them for (the PhotoCraft panel, #847, docs/photocraft-panel.md).
//
// The Canvas task bar's Advanced popover draws the action's model input with the Graph's picker. A program that names the model on the command
// line (`fugue canvas act --set model=NAME`) takes one file of the model folders by its name, so what a panel can offer is: the action's own model,
// the other files on this computer that are the same family of model ("FLUX.2 Klein 4B": the same text encoder and VAE serve them, so the
// workflow runs unchanged), and the catalog's models of that family that are not here yet (a download the person agrees to first). Nothing else
// "fits": a file of another family needs another text encoder, and one nobody can name the family of is not offered. Files only: what a provider
// serves (omarchy-local-ai, a paired host's list) cannot be named on the command line.
//
// Pure functions of a library, the remembered hashes and a catalog (no window, no run), so a test gives them a folder and a catalog.

#include <QJsonArray>
#include <QJsonObject>
#include <QString>
#include <QVariantList>

#include <optional>

#include "engine/canvas_action.h"
#include "engine/document.h"
#include "engine/file_hashes.h"
#include "engine/model_catalog.h"
#include "engine/model_library.h"

namespace fugue::canvas {

// The model input of `action` as `document` holds it: the resource type it takes and the handle in it ("name" is the action's own model's file).
struct ModelInput {
    QString type;
    QJsonObject handle;
    QString name() const { return handle.value(QStringLiteral("name")).toString(); }
};
std::optional<ModelInput> modelInputOf(const Action &action, const Document &document);

// What a panel lists, own model first, then the others on this computer by name, then the catalog's not yet here:
//   {value ("" for the action's own, else the file's name: what `--set model=` takes), title (the catalog's name for the file, else its name
//    without the extension), file (its file name, for a tooltip), size (bytes, 0 when not known), here, own, note (the license line of a catalog
//    model), id (a catalog model's)}.
// Empty when the input's model has no family the table names: nothing is known to fit it.
QVariantList modelChoices(const ModelInput &input, const ModelLibrary &library, FileHashes &hashes, const ModelCatalog &catalog);

// The models the action has to have when `model` stands for its own (a file's name from modelChoices): `models` with the own model's handle taken out
// when `model` is on this computer, or put in place by the catalog's handle (with its source and size, so the download knows where from) when it
// is only in the catalog (its handle is `exact`: the file or a download, no stand-in, as the command line takes a name). A name that is neither leaves `models` as it is: Fugue refuses it when the action runs.
QJsonArray modelsWith(const QJsonArray &models, const ModelInput &input, const QString &model, const ModelLibrary &library, const ModelCatalog &catalog);

} // namespace fugue::canvas
