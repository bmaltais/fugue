# Canvas view menus: what other editors offer, and what Fugue builds (#232 slice B)

Source: the public user documentation and menu references of Adobe Photoshop (helpx.adobe.com: File, Edit, Layer, Select
and View menus), Photopea (photopea.com/learn), Krita (docs.krita.org, Main menu), Affinity Photo (affinity.serif.com
help) and Krea (krea.ai editor). **Limit of this table:** it was written on 2026-11-22 from those documents' menu lists
as known then; the pages were not re-fetched one by one (the author had no sub-agent and a short budget), so "who has
it" names a menu, it is not a verified feature comparison. Krea's editor has no menu bar (its actions sit in a
toolbar), so it counts for tasks, not for menu names.

Rule for the Canvas view's menus: a canvas is **autosaved** (every edit is a revision), so Save, Save as, Revert and
Open recent have no meaning here. A task is **built** when it is cheap on what exists. A feature Fugue should have later
is a **placeholder**: a greyed row, not a command (no handler, no key, nothing in the shortcut map), whose tooltip says
"Not built yet (#N)", with an issue of its own. The rest is **skipped**, with the reason.

## File

| Item | Who has it | Decision | Why |
|---|---|---|---|
| New canvas… | Ph, Pp, Kr, Af | built | `NewCanvasDialog` (slice A) |
| Open canvas (this root's canvases) | Ph Open, Pp, Kr, Af | built | the canvas picker's rows (`canvasMenu.js`) as the canvas button's menu |
| Import picture… | Ph Open, Kr Open, Af | built | `importPicture` |
| Export as… (PNG, JPEG, WebP flattened; .ora with layers) | Ph Export As, Pp, Kr, Af | built | by the file's extension, as `fugue canvas export` does |
| Export > Export with quality and scale… (Save for web) | Ph, Pp, Af | built, #247 | `CanvasExportDialog` (picture mode): format, quality, size, background, a preview and the size in bytes; `fugue canvas export` with options |
| Export > Export layers as files… | Ph, Kr, Af | built, #248 | the same dialog in layers mode: one picture per layer into a folder, named from the layer names; `fugue canvas export --layers` |
| Export > Export PSD | Ph, Pp, Kr, Af | placeholder, #227 | issue exists |
| Rename canvas… | Pp, Kr | built | `CanvasStore::rename` (new) |
| Duplicate canvas | Pp, Af, Kr | built | `CanvasStore::duplicate` (new): the whole history under a new id |
| Clear canvas | Ph Edit > Fill, Kr Edit > Clear | built | `CanvasStore::clear` (new): one undoable revision, asks first |
| Delete canvas… | none (files go in the file manager) | built | `CanvasStore::remove` (new): permanent, asks first, danger style |
| Close canvas | Ph, Pp, Kr, Af | built | the dialog closes; an area shows the empty state |
| Place embedded / linked | Ph, Pp, Af | placeholder, #236 | place a picture as a layer |
| Canvas size… / Document properties | Ph, Kr, Af | placeholder, #240 | the resize revision |
| Edit in external editor | Krita plugins | Edit in (#847 slice 8, built; was placeholder #215) | built |
| Share / Publish | Ph Share, Af | built (#249) | **Share…** asks "As it is now…" (the layers, no history) or "With history…", then where; a `.fuguepack` that Open and Import picture… read back |
| Automate / Batch | Ph Automate, Kr scripts | built (#250) | **Canvas > Automate > Batch…** (a submenu, so Photoshop's other Automate rows have a home): an action, a folder of pictures, a folder for the results and a format; `fugue canvas batch` is the same engine (`engine/canvas_batch.h`). Photoshop's Batch also takes a source of Opened Files or Import and per-file naming options; Fugue takes a folder, names the result after the picture (`-2`, `-3` when taken) and never overwrites |
| Open recent | Ph, Pp, Kr, Af | skip | the canvas list is newest first and one click away |
| Save, Save as, Revert, Save a copy | all | skip | autosaved revisions; Undo and History revert; Export is the copy |
| Print | Ph, Kr, Af | skip | no print path in Fugue; Export is the way out |

## Edit

| Item | Decision | Why |
|---|---|---|
| Undo, Redo | built | `canvas-view.undo` and `redo` |
| Cut, Copy, Copy merged, Paste (as layer or canvas) | placeholder, #236 | paste and place |
| Fill…, Stroke… | placeholder, #236 | move and transform |
| Free transform (Ctrl+T), Transform ▸ (Flip, Rotate 90°) | built (#236) | `Transform ▸` moved from Layer to Edit on 2026-12-02, beside Free transform, as Photoshop's Edit has them |
| Preferences | skip | Settings is the window's |

## Select

| Item | Decision | Why |
|---|---|---|
| All (Ctrl+A) | built | the whole canvas |
| Deselect (Ctrl+D) | built | clears the rectangle, the Region node's rectangle and the painted selection |
| Inverse (Ctrl+Shift+I) | built for the painted selection only | `invert()`; the rectangle has no inverse yet (disabled with the reason) |
| Quick Mask (Q), Use selection | built | existing |
| Subject, by words | built (#238) | select actions (templates with their packs); Sky is words ("the sky") |
| Modify (border, smooth, expand, contract, feather), Transform selection | built (#251) | on the painted selection (a rectangle is painted into it first); each asks a pixel amount; Transform has numbers, no handles |

## Layer

| Item | Decision | Why |
|---|---|---|
| Add layer mask (Ctrl+Shift+M), Invert mask (Ctrl+I), Overlay (\\), Mask alone | built | existing commands, in a **Layer mask ▸** submenu since 2026-12-02 (Photoshop's Layer > Layer Mask) |
| Reveal all, Hide all (mask) | built | `fillMask`, `clearMask`, in Layer mask ▸ |
| Duplicate layer (Ctrl+J), Delete layer | built (2026-12-02) | the Layers panel's own `canvas-layers.duplicate` and `canvas-layers.delete`, as rows (the follow-up of #252 done); the Layer menu opens with New layer, Duplicate layer, Delete layer, as Photoshop's and Krita's do |
| Rename, Raise, Lower, Show or hide | stay in the Layers panel | the panel has them with keys (Ctrl+] and Ctrl+[ move since 2026-12-02) |
| New layer (Ctrl+Shift+N), Merge down (Ctrl+E), Flatten, Group (Ctrl+G), Ungroup (Ctrl+Shift+G), Layer properties… | built, #252 | engine ops (`canvas_layer_ops`, `canvas_layer_merge`) and `fugue canvas layer new/merge/flatten/group/ungroup`; Photoshop's keys; a group is one row, its composite is what readers see |

## View

| Item | Decision | Why |
|---|---|---|
| Fit (Home), 100% (1), Zoom in (+), Zoom out (-) | built | the view's own keys, shown as text |
| History, Layers panels | built, checked | |
| Compare, Show candidate, Advanced details | built, checked | |
| Snap to the node's multiple | built, checked | the options bar's Snap |
| Tools: Hand, Zoom, Rectangle region, Mask brush, Mask eraser, Quick Mask | built, checked | the strip's commands |
| Rulers, Grid, Guides, Snap to them, Clear guides | built, #253 | `Ruler`, `GridLines`, `GuideLines`, `GuidesModel`; Photoshop's keys (Ctrl+R, Ctrl+', Ctrl+;, Shift+Ctrl+;); guides kept in the canvas's folder, not a revision |
| Screen modes, Rotate view | skip | |
