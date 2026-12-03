# Canvases

A canvas is a layered picture that Fugue keeps as a chain of revisions: a change never edits a
canvas in place, it makes a new revision and the old ones stay. The canvas work
([epic #206](canvas-research.md)) so far is the store, the command line, the two nodes that read a
region from a canvas and write a result back, and the review of what they wrote. The design and its reasons
are in [spec 14.5](spec.md#145-the-canvas-revision-store-206-208).

**What the canvas is for, and what it leaves to an image editor** (owner, 2026-12-02). The canvas is built for AI work:
selections and masks, layers, the revisions with their candidates, the canvas actions, Compare, and the nodes that read
and write it. It does not grow the tools of a full image editor: no adjustment layers, layer styles, type, vector shapes
or a full brush engine. Those belong to an editor such as PhotoCraft, Krita or GIMP, reached through a Photoshop file
(.psd), and to the PhotoCraft companion (#847), which runs Fugue's actions from inside PhotoCraft. A request for such a
tool in the canvas is answered with that route, not built.

```
fugue canvas new --name Sketch --size 1024x768     # prints the canvas id, canvas-0123456789ab
fugue canvas new --size 1920x1080 --background white   # filled: transparent (default), white, black or #rrggbb
fugue canvas import photo.png                      # a canvas from a PNG, JPEG or WebP (one layer), an .ora or a Photoshop .psd
fugue canvas log canvas-0123456789ab               # the revisions, newest first
fugue canvas show canvas-0123456789ab@sha256:ab12cd34   # one revision: tree hash, layers, tiles
fugue canvas export canvas-0123456789ab out.ora    # the head as an .ora (never replaces a file)
fugue canvas export canvas-0123456789ab@head out.png  # flattened: .png, .jpg (on white) or .webp
fugue canvas export canvas-0123456789ab out.psd    # layers kept, for Photoshop, Affinity, Photopea, Krita, GIMP (docs/psd-research.md)
fugue canvas export canvas-0123456789ab team.fuguepack            # a package to share: the layers as they are now (head only)
fugue canvas export canvas-0123456789ab team.fuguepack --history  # ... with every revision, so the other person can undo
fugue canvas import team.fuguepack                 # a package's canvas, as a new canvas (a new id when yours is taken)
fugue canvas export canvas-0123456789ab out.webp --quality 80 --scale 50%   # lossy WebP at half size
fugue canvas export canvas-0123456789ab --format jpg --quality 60 --estimate   # the size it would be, nothing written
fugue canvas export canvas-0123456789ab shots --layers   # one picture per layer into the folder shots
fugue canvas batch generative-fill photos results --prompt "a red hat"   # an action over every picture of a folder
fugue canvas actions                               # the task bar's actions, with the models and pack each needs
fugue canvas act canvas-0123456789ab generative-fill --rect 100,80,512,512 --prompt "a red hat" --wait   # the bar's Generate, headless
fugue canvas act canvas-0123456789ab expand --expand right --percent 25 --count 3 --wait
fugue canvas act canvas-0123456789ab expand --ratio 16:9 --wait   # grow to a shape (a big jump is rounds); --margins 128,0,128,0 on several sides
fugue canvas list                                  # the canvases, newest first
fugue canvas candidates canvas-0123456789ab        # revisions nobody points at (scripts)
fugue canvas diff canvas-0123456789ab@sha256:ab12cd34   # what a revision changed, against its parent
fugue canvas accept canvas-0123456789ab            # the one candidate becomes the head (scripts)
fugue canvas drop canvas-0123456789ab@sha256:ab12cd34   # hide one (it is kept)
fugue canvas layer list canvas-0123456789ab        # the layers, top first, with their positions
fugue canvas layer set canvas-0123456789ab "Fill 1" --blend multiply   # one new revision
fugue canvas undo canvas-0123456789ab              # back to the revision before; redo goes forward
fugue canvas rm canvas-0123456789ab                # delete the canvas and all its revisions (not undoable)
fugue cache clear --kind canvas --dry-run           # the pictures no canvas uses any more (a deleted canvas's): what would be freed
fugue cache clear --kind canvas                     # take them back; files younger than 1d (--older-than, at least 1h) stay
fugue canvas resize canvas-0123456789ab --to -256,0,1280,1024   # grow 256 px to the left: one revision, a pre-filled "Expanded area" layer at the bottom
```

`<id>@<revision>` names a revision by `head`, its full hash, or the first 8 hex digits or more.

A canvas lives in your Fugue folder (`~/.local/share/fugue/canvases`), or in the project's own
folder when you work in a project ([projects](spec.md#142-projects)). Pictures are kept as 256 px
tiles named by their pixels, so a revision that changes one corner of a large canvas stores only the
tiles it touched, and the same pixels are stored once however many revisions or canvases hold them.
Two canvases with the same pixels and layer settings have the same **tree hash**, shown by
`fugue canvas show`.

Deleting a canvas (`fugue canvas rm`, or Delete in the window) removes the canvas and its revisions, but not its pictures: they
stay in the shared tile folders, because another canvas may have the same pixels. `fugue cache clear --kind canvas` takes back the
ones no canvas uses any more. It is never run by itself, and `--kind all` does not include it, since these pictures cannot be made
again. It reads every revision of every canvas first, so nothing a canvas (or a saved selection) needs is removed, and it stops
without removing anything if a canvas cannot be read. Files younger than `--older-than` (default 1 day, never less than 1 hour) always stay, so a canvas
you are working in, or an import that is still writing, is safe; `--dry-run` lists what would go. A selection you saved is kept.

## In a workflow

Two nodes in the `Image/Canvas` category use a canvas by its id (Canvas Region's Canvas is a drop-down in
the window, see below):

- **Canvas Region** takes a rectangle (X, Y, Width, Height; 0 runs to the edge), a mask you connect, or a selection
  painted in the Canvas view (Selection, see Tools below),
  adds Padding around it, and gives you that part of the canvas as a picture, the mask of the part to
  change, and a stitch. Scale and Cap set the size it is redrawn at (a small region is drawn larger,
  up to the megapixel cap); Target size (megapixels, 0 off) instead redraws it at about that size, up or down, as
  Crop to Mask does, so a small selection reaches the model's size (the Cap still brings it down). Padding is held at
  Feather + 16 or more (the node warns `padding_raised`) because Canvas Write's blend stops at the region's box; Feather softens the mask's edge outward. Its Revision is `head` unless you
  give a hash.
- **Canvas New** (`fugue/canvas-new`) makes a new canvas from a picture: one layer at the picture's own size, named
  by **Canvas name** (a taken name gets a number; the layer keeps the plain name, `Upscaled`, and is `Layer 1` only when the name is empty). Every run makes another canvas (the node is not cached: it is a sink that
  changes the store), and it never reads or changes the canvas the picture came from. Outputs: `canvas` (the new canvas's
  handle) and `id`. A picture over the canvas limit (16384 px a side, 67 megapixels) is `canvas_too_big`, writing nothing.
- **Canvas Select** (`fugue/canvas-select`) keeps a mask as a selection of the canvas: white is selected, gray partly. Wire
  Region's canvas and stitch into it with the mask you made from Region's picture; the mask goes into the stitch's box and
  only what Region's rectangle or selection covers is selected (its padding is context; under 5% white is not selected). It changes no layer and makes no version. Its `selection` output is the selection's hash,
  which Canvas Region's **Selection** and `fugue canvas act --selection` take. Every run stores it again. A mask with nothing
  at half white or more is `selection_nothing`.
- **Keep Boxes in Mask** (`fugue/keep-boxes`, Image > Mask) keeps the boxes of Find by Text that lie in a mask's white. Wire Find by Text's
  Boxes and Region's Mask into it, and its Boxes into Segment: a select action then looks only in the area it was given. A box is
  kept when the white inside it covers Overlap (0.5) of the smaller of the box and the mask's white; none kept is an empty list, not an error.
- **Canvas Write** puts a picture on the canvas as a new layer, blended in through a layer mask
  (Blend pixels soften the seam): the layer holds the whole redrawn picture and the mask decides how
  much of it shows, so you can turn the mask off later to see all of it. **Bake the blend into the
  layer** (an advanced input) puts the blend into the layer itself instead, with no mask. The layer is
  named after the prompt that made it (or Fill 1, Fill 2, ... when there is none), unless you give
  it a name. Wire Region's canvas, stitch and your generated picture into it.
  With **Onto** set to a layer's name (Canvas Write 1.6.0) it adds no layer: the **Layer mask** picture becomes that
  layer's layer mask, one revision Undo takes back. With **Onto the pixels of layer** (1.7.0, advanced) the picture goes into
  that layer's own pixels instead, inside the stitch's box and blended through the mask, also one revision; if something
  else changed the canvas meanwhile it is written again onto the new head when that layer is untouched there, otherwise the run
  says so and writes nothing. Inside a stitch's box the mask changes only where the selection is; a locked
  layer refuses. The task bar's **Remove background** uses it (Remove Background Mask from the pack, then Write onto the current
  layer): the subject stays, the background is hidden by the mask, nothing is deleted.
- **Points in Region** (`fugue/region-points`, Image > Mask) moves points and a box from the canvas's pixels into the picture Region redrew. Wire
  Region's Stitch into it and its Include, Exclude and Box into Segment by Points or Box: a click or a drag on the canvas then lands on the same
  spot of the cropped, scaled or shrunk picture the model sees. A point outside Region's box is left out; a box that crosses its edge is cut to it.
  With no Box, no include point left is `points_outside`; a Box wholly outside Region's box is `points_outside` too, and a Box with no area is `input_invalid`.

A fill is Canvas Region, then a node that redraws the picture (Generate Image or Edit Image, fed the
region's picture and mask), then Canvas Write, which takes Region's canvas and stitch and the redrawn
picture.

`head` is looked up once, when the workflow is compiled, and the revision's hash is what the run
uses and what `compiled.json` records. So running the same compiled workflow again is a cache hit and
writes nothing a second time, and a run can be replayed exactly. Canvas Write never edits a canvas: it
makes a new revision from the one Region read and moves the head to it: the fill is a layer on the
canvas at once, to hide, edit or delete (Undo removes it too). If something else moved the head
meanwhile, the layer is added onto the head as it is now, as a new revision. Only if that is
impossible (the canvas changed size) the run says so in plain words (`canvas_head_moved`) and writes
nothing. There is no review step: a run is a layer, delete it or Undo. The next run reads the head as it has become. To keep reading one revision (to try several fills of the same picture), give
Region that revision's hash, or freeze it.

Region's picture keeps the canvas's transparency. A stitch from Region also goes to Stitch. Region
reads the canvas as it looks (the visible layers, with their opacity, blend modes and masks); its
**Layer** input (advanced) reads one layer by name instead, its own pixels.

In the window, Canvas Region's **Canvas** is a drop-down of the canvases of the folder you are working in
(the Default's, or the project's own: a canvas belongs to the one it was made in). Each row has the name,
the size, the time of the last change and the id. **New canvas…** opens the New canvas dialog (below); **Import picture…** makes a canvas straight from a PNG, JPEG, WebP, `.ora` or `.psd`. The
canvas is put in the input. The input still holds the id (a workflow file is the same as before). An id this
folder has no canvas by, such as one copied from the Default into a project, shows as `canvas-… (missing)`
and the list is there to pick the right one. The list follows `fugue canvas new` and runs as they happen.

### New canvas

**File > New canvas…** (Ctrl+Alt+N) opens Photoshop's New Document dialog, from anywhere in the window; Canvas Region's **New canvas…** opens the same one. Give a name (Untitled 1, Untitled 2, … never one this folder already has) and say where the canvas starts:

- **Blank**: pick a preset (Square 1024 × 1024, Landscape 4:3, Wide 16:9, Portrait 3:4, HD, 4K) or type a width and a height, then a background: Transparent, White, Black or a Color. A canvas is at most 16384 px a side and 67 megapixels; the line under the fields shows the size in megapixels and says when it is too much. A transparent canvas is one empty layer, any other background one filled layer called Background.
- **Clipboard**: when you have copied a picture, the dialog opens on it with its size filled in, and Create makes the canvas from it (a screenshot, a picture copied from a browser). **File > Paste as new canvas** skips the dialog: it makes the canvas at once, named Pasted 1, Pasted 2, ….
- **A file…**: a PNG, JPEG, WebP, `.ora` or `.psd` file, as Import picture… does, named after the file.

The size, background and color of the last canvas you made are there the next time. A canvas made from the File menu opens in the Canvas view (in the active Canvas area when there is one).

**Pick region…**, the last entry of that list, opens the canvas at the node's revision (`head` is read as it is now) in a large view with a rectangle on it, so the region is dragged out instead of typed. Drag inside the rectangle to move it, drag a handle to resize it (Shift keeps its shape, Alt resizes from the center), or type X, Y, Width and Height under the picture; Free, Original, 1:1, 4:3, 3:2, 16:9 and Turn lock its shape, and **Snap to 16** (the node's Multiple of) puts its edges on multiples of 16. The dashed outer box is what the node will cut (the rectangle and its Padding), and the line under the picture says the size the model will get (Scale, Cap and Multiple of applied, as the node does). Zoom and pan work as in every large view; a large canvas is drawn from a smaller copy, the numbers stay in the canvas's pixels. **Apply** writes X, Y, Width and Height in one step (Undo takes all four back); Cancel or Escape change nothing. With a mask connected the node uses the mask's bounds and the window says so; with X, Y, Width or Height linked to another node there is nothing to apply.

## Fill a region

A fill lands on the canvas at once. The `generative-fill` template (File > Templates…, or
`fugue workflow new fill.fugue --template generative-fill`) is Canvas Region, a FLUX.2 Klein redraw
and Canvas Write. Put your canvas's id and the rectangle in Canvas Region and run it.

## Harmonize a collage

Harmonize (the `harmonize` template, category Canvas actions) makes a picture assembled from pasted parts look like one
photograph: one light direction, colour grade, shadows, sharpness and grain, with every object and face kept. Select the
pasted parts and press Generate (or select nothing to treat the whole picture as pasted); the result is a layer called
**Harmonized**. Its prompt only adds to a built-in instruction ("make this one photograph: blend any pasted part into the
scene and remove hard edges and halos ..."). For a flat picture made elsewhere (a Photoshop collage as a jpg or png), the
`harmonize-image` template (File > Templates…, Image editing) does the same from a Load Image with a painted mask of
the pasted parts and saves the result at the original size; paint nothing for a mild whole-picture pass.
In `harmonize-image` the painted mask is resized (Resize, node `mask_work`) to the size of the working picture (Resize to
Megapixels, node `work`) before the seam map is built, so the VAE Encode gets a picture and a map of one size for any
picture; the canvas action cuts both from the same region.

How it works (nothing new in the node set): the mask's edge becomes a seam band (Grow Mask outward minus inward, 48 px
of the picture each way, Advanced nodes `outer` and `inner`) that the model redraws at the full Strength; the pasted
parts inside it are redrawn at about 0.75 of it, and the rest of the picture at about 0.5, through the Sampler's soft mask
(differential diffusion: gray in the mask is held until later in the run). Before the model sees the picture, the seam band
is blurred (Blur 30 px blended in through the band), because FLUX.2 Klein copies a hard edge that its reference shows,
even at strength 1: softening what it is shown is what lets it blend. Colour Match then moves the result back to the
picture's own colour statistics so the grade does not drift. Strength is the Sampler's noise level, default 0.9 (the
Refine "restyle" preset of 4.7: at 0.7 a blurred ring of the seam band stays visible). Measured only on one made-up
collage (a cat photo pasted on the reading nook as a disc, 1 MP, 3090, about 12 s).
Limits: the whole-picture pass without a mask cannot find seams, so a hard-edged paste stays; a very bright or
differently lit part (a blown window) keeps some of its own light; band widths are in the picture's pixels (use about
four times as much on a 4K picture) and the model works at 1 MP, so a large picture comes back resampled (upscale it
afterwards, or work on a crop).

When a run's layer lands on the head, a Canvas view that is looking at the head (File > Canvas…, or a Canvas area)
goes along to it and says so for a moment, "Layer <name> added", with **Undo** (the head back one step; Ctrl+Z over the
Layers panel does the same). Delete a layer you do not want in the Layers panel. An older workflow that has Canvas
Write's former **Keep as candidate** saved lands on the head all the same: the value is ignored, with no error and no notice.
While an earlier step is shown, the Layers panel says so and offers **Back to latest**: layers are changed on the latest
version.

For scripts (film teams), the store still has candidates, revisions nobody points at, which the command line makes and
reads; the window does not review them:

- `fugue canvas candidates <id>` lists them, newest first.
- `fugue canvas diff <id>@<candidate>` says what a candidate adds: the layer, how many tiles, and
  the rectangle they cover.
- `fugue canvas accept <id>@<candidate>` makes it the head. If something else became the head
  meanwhile and the candidate only added a layer, the layer is placed on the new head as a new
  revision; if the candidate changed more than that, `canvas_conflict` says so.
  `fugue canvas drop <id>@<candidate>` hides it. Neither deletes anything: a dropped one can
  still be accepted, and every revision stays in `fugue canvas log` or `candidates --all`.

In the window, File > Canvas… is the picture of one canvas (the newest at first), its Layers panel with Undo and
Redo, and a **History** panel you can open from the bar: each change in words, newest first ("Layer added: A wooden
table", "Opacity 50%: Fill", "Layer deleted: Sketch"), whoever made it. Click a step to look at the canvas as it was
then (read only) and **Back to latest** to return; **All revisions** lists every revision, the ones kept apart by the
command line too. The picture
zooms with the wheel and pans with the middle button or Space held (Home or 0 fits, 1 is 100%, + and - zoom); a left
drag draws a region. The canvas button opens the
list of your canvases, with **New canvas…** and **Import picture…** under it; with no canvas yet the picture's place
offers the same two. Export… is in File > Export, and **Compare** opens the views of Compare Images (slider, horizontal slider, side
by side, flip and difference) against the step before; the view you pick last comes back next time. The view follows the Canvas
Region node you select in the graph, or by itself the only one that reads this canvas (a node with no canvas chosen reads the **Active canvas**, the one in the Canvas view you used last, so a drag
on one does not change its canvas): its rectangle (and the padded box the node cuts) is drawn on the picture;
A node reads the latest version unless you pinned it to a step; only then a line under the picture says which step and **Use for region** points it at the step you are looking at (the latest version, if you are on it), as one
undo step. With no node followed a drag still draws a rectangle: with several Region nodes the view asks which one it
is for, with none it offers **Add a Canvas Region node** (one undo step); until then the rectangle is not kept. A node
that reads another canvas says so, with **Show** its canvas and **Use** this canvas **for this node**. That rectangle is
the next work area, and you pick it on the picture: drag in empty space to draw a new one, drag inside it to move it
or a handle to resize it (Shift keeps its shape, or makes a new one square; Alt works from the center). The size
and position in the status line, the padded box and its small label (the model's size is in the tooltip of the frame) follow the pointer, and **Snap to 16** (the node's
Multiple of) puts the edges on multiples of 16. Letting go writes X, Y, Width and Height in one undo step, with no
Apply; Esc during a drag leaves the node as it was. The wheel zooms and the middle button (or Space held) pans, and
neither moves the rectangle. It works on whichever revision you are looking at. With X, Y,
Width or Height linked to another node, or while Compare is on, it is only drawn; with no Canvas Region selected the
view says so. The view refreshes by itself when a run moves the head.

Under the picture there is one thin **status line**, as Photoshop's: the zoom and the canvas size ("32% · 2000 × 2000") and, while you drag or when a rectangle is set, its size and place ("456 × 777 at 0, 253"). **Advanced details** at its end opens, for those who want the numbers, the context and the size the model gets, what the node reads, the revision shown and what changed in it. Nothing else of that kind is written under the picture; only what you must act on is (a linked input, Compare on, an error).

The Canvas view's **History** panel (View > History) lists the revisions of the canvas, newest first, and **All revisions** adds the ones kept apart (a candidate the command line made, open or dropped); click one to see it at full size, read only, with **Back to latest** to leave it. **File > Open canvas…** in the view's own menu lists your canvases, and **New canvas…** and **Import picture…** make one. There is no separate history window any more (#228, D1); **Compare** is the view's. **File > Export > Export as…** saves the revision you are looking at: a flattened PNG, JPEG or WebP, or an .ora or .psd with its layers, by the file's extension.

`fugue canvas export <id>[@<revision>] <file>` writes the same flattened picture from the command line by
the file extension: `.png`, `.jpg` or `.webp` (a JPEG has no transparency, so it is flattened onto white
and the command says so; WebP is lossless); `.ora` and `.psd` keep the layers. It never replaces a file.

**File > Export > Export with quality and scale…** (Save for Web) is the same command with a window: PNG, JPEG, WebP or
the layers kept (.ora, or Photoshop .psd); a quality (JPEG, and WebP unless Lossless); a size as 25, 50, 100 or 200 percent or in pixels
(width and height keep the canvas's proportions); a background under the transparency (a JPEG has none, so it
is white unless you choose another color); and a preview of the picture as it will be written, with its size in bytes,
made again as you change a choice. **Export…** asks where and never replaces a file. On the command line the same
choices are `--format`, `--quality 1-100` (`--lossless` for WebP), `--scale 50%`, `--size 800x600`, `--width`,
`--height` and `--background transparent|white|black|#rrggbb`; `--estimate` prints the size and writes nothing.

**File > Export > Export layers as files…** (Layers to Files) writes one picture per layer into a folder you choose, PNG or WebP,
named `<prefix>-<place>-<layer name>`, for example `Harbour-01-Sky.png` (the bottom layer is 01; characters a file name cannot hold become `_`).
You choose whether hidden layers are written, whether each layer's layer mask is applied, and the prefix (the canvas's name at first). A
layer is written as its own pixels: its opacity and blend mode are not applied. A mask layer (a selection) is not a picture and is left out, and the
dialog says so. If any of the names is taken the whole export is refused before the first file is written. On the command line:
`fugue canvas export <id> <folder> --layers [--format png|webp] [--only-visible] [--no-masks] [--prefix <text>]`.

**Canvas > Automate > Batch…** (Photoshop's Automate > Batch) runs a canvas action over every picture of a folder. Choose
the action (one whose models are not on this machine is greyed), type the prompt if it has one, choose the folder of pictures and the
folder for the results, and a format (PNG, JPEG, WebP or the layers as .ora). **Run** makes each picture a canvas, runs the
action on all of it (the whole picture is the selection), writes the result to the results folder under the picture's name
(`harbour.png` becomes `harbour.png` there, or `harbour-2.png` when that name is taken: nothing is replaced) and removes
the temporary canvas. It runs in the background, one picture at a time, through the same queue as every run, so it waits
for the GPU and shows in the Queue area. The dialog lists each picture as Waiting, Running, Done, Failed (with the reason)
or Cancelled, and a progress bar; a picture that fails never stops the others. **Cancel batch** ends the run under way and marks
the pictures not started as cancelled; **Hide** closes the dialog and leaves the batch running (reopen it to see where it is).
An action that works on a crop frame beyond the canvas (Expand) cannot be batched.

`fugue canvas batch <action> <in-folder> <out-folder>` is the same without a window: `<action>` is an action file or the id of a
bundled one, `--prompt <text>`, `--seed <n>` and the picture options of `canvas export` (`--format`, `--quality`, `--scale`,
`--size`, ...) apply, `--keep` leaves each temporary canvas in the store with the result as its head, and the command prints one line
per picture (one JSON event per line with `--json`). Its exit code is 1 when any picture failed or was cancelled.

`fugue canvas act <canvas> <action>` runs ONE action on a canvas exactly as the task bar's Generate does, without a window: the same
code binds the canvas, the head, the selection (`--rect x,y,w,h`, or `--selection mask.png`, white is selected, kept by content in
the store as the lasso's is, or the hash of one it holds), the prompt and seed, the layer an action works on (`--layer`), Count (`--count 3`: three layers, the
first visible, the others hidden), Expand (`--expand right --percent 25`: the canvas grows by one revision, then the strip is written; `--ratio 16:9 [--orientation portrait]` or `--margins 128,0,128,0` grow it to a shape or on several sides, in rounds when a side grows by over about half, which needs `--wait`)
and any Advanced input (`--set steps=8`, `--set strength=Light`, `--set model=RealESRGAN_x4plus.safetensors`: a model by its file name, found in the
model folders and hashed once like the picker's pick, or a whole resource handle; a name no folder has is a plain `usage` error listing the names). Without `--wait` the runs are queued and the command returns; with
`--wait` it blocks, prints progress on stderr (Ctrl+C cancels the runs), and says the new head and the new layers (or, for Upscale,
the new canvas). An action that ends in Canvas Select makes a selection instead of a picture: `--wait` prints its hash (`selection` in
`--json`), the canvas stays as it is, and the next `act` takes it with `--selection sha256:...`; `--selection-out mask.png` also writes it as a picture the size of the canvas (white is selected, gray partly), for a program that takes it to another application (a file already there is refused before the run, never replaced); Count above 1 and `canvas batch` are
refused, and one that finds nothing says so ("Nothing matched “mug”. Try fewer words.", and with `--rect` or `--selection` "Nothing matched “mug” in the area. Try fewer words, or look in the whole picture."). A missing model or pack is refused before anything changes, saying what to fetch; a model whose same weights are in another file on disk runs with that file, said on stderr and
as `on_disk` in `--json` (`--no-use-on-disk` opts out, `--use-on-disk` forces it when the setting is Ask me; `canvas batch` takes both). `fugue canvas actions` lists the
actions and what each needs. This is the way for a script or an agent to run the whole bar path, headless, on the GPU or on a
stand-in action with no model (tests/cli/test_cli_canvas_act.cpp).

## Layers

Every run that writes to a canvas lands as a layer, like a layer in Photoshop or Krita, and you can
hide it, change its opacity or blend mode, rename, delete, duplicate or reorder it. None of that edits
the canvas: each change is a new revision of the head (the pixels are not copied; the new revision
shares them), so Undo goes back one change and the history keeps every step.

From the command line, a layer is its position (0 is the bottom, `fugue canvas layer list` shows them)
or its name:

```
fugue canvas layer list canvas-0123456789ab
fugue canvas layer set canvas-0123456789ab 2 --visible false
fugue canvas layer set canvas-0123456789ab "Fill 1" --opacity 0.6 --blend screen   # two revisions
fugue canvas layer rename canvas-0123456789ab 2 Sky
fugue canvas layer dup canvas-0123456789ab Sky          # "Sky copy", right above it
fugue canvas layer move canvas-0123456789ab "Sky copy" --to 0   # to the bottom
fugue canvas layer rm canvas-0123456789ab 3
fugue canvas layer set canvas-0123456789ab Sky --lock true      # protect it (--lock false lets go)
fugue canvas layer merge canvas-0123456789ab "Fill 2"           # into the layer under it
fugue canvas undo canvas-0123456789ab
fugue canvas redo canvas-0123456789ab
```

The blend modes are Normal, Multiply, Screen, Overlay, Soft light, Darken, Lighten and Add, the same
as Krita's and GIMP's: an `.ora` you export keeps them, and one you import from Krita or GIMP keeps
its own (a mode Fugue does not draw yet, such as Color Dodge, is drawn as Normal and kept as it was).

A layer can have a **layer mask**: white shows the layer, black hides it, grey in between. It is part
of the layer (it moves and is deleted with it) and can be turned off to see the layer whole
(`--mask off`, `--mask on`) or deleted (`--mask delete`). Other programs have no layer mask in an
`.ora`, so an export gives them the layer as it looks with its mask applied, and keeps the mask for
Fugue to read back. A `.psd` does have layer masks, so a Photoshop file keeps the layer's own pixels and its mask apart.

**Photoshop files (.psd, #227).** `fugue canvas export <id> out.psd` (or Photoshop (.psd) in Export with quality and
scale…) writes every paint and picture layer and every group (as a layer group) with its name, visibility, opacity, blend mode and layer mask, its own
pixels unblended, and the merged picture; 8-bit RGB, deterministic, at most 30000 px a side (more is refused in plain
words). A mask layer is a selection, not a picture, so it is left out and the answer names it. `fugue canvas import
x.psd` (and Import picture…, New canvas… from a file) reads such a file back and lists, one warning each and never
silently, what it could not keep: groups that are not plain (a group that holds only layers is a real group again; any other has
its layers kept in order with its visibility and opacity folded in), adjustment layers (dropped), text and smart objects (kept as pixels), layer effects, vector masks and clipping
(dropped), blend modes Fugue lacks (shown as Normal; the ones with an OpenRaster name are kept for exporting). It reads
8-bit RGB only and refuses 16-bit, CMYK, grayscale and `.psb` with the way to convert them. Details, limits and the
checklist for trying it in real programs: [psd-research.md](psd-research.md).

In the window, the Canvas view (File > Canvas…, or a Canvas area) has a **Layers** panel at the right
of the picture, top layer first, with a small picture of each layer (and of its mask), its name and
an eye:

- Click the eye to hide or show a layer; **Alt+click** it to look at that layer alone (only a view:
  nothing changes, and the strip "Showing … alone" ends it).
- Click a layer to select it, Ctrl+click to add one, Shift+click for a range. Under the list,
  **Opacity** is a field you drag left or right (Shift for fine steps, Ctrl for steps of 10%), click
  to type a value, or double-click for 100%; **Blend** picks the blend mode; a layer with a mask has
  **Mask on/off** and **Delete mask**, and Shift+click on its mask picture does the same.
- Double-click a name (or F2) to rename it; drag a layer up or down to reorder; **Duplicate**, the
  arrows and **Delete** are under the list, and a right click on a layer opens the same with their
  keys.
- While the pointer is over the panel: H hides or shows, X or Delete deletes, Ctrl+J duplicates,
  Ctrl+`]` and Ctrl+`[` move up and down (Ctrl+D is Deselect and `[` and `]` are the brush size, as in Photoshop), F2 renames, Ctrl+Z and Ctrl+Shift+Z undo and redo. Elsewhere those
  keys keep their meaning in the graph.
- Each change is a new revision of the head and shows at once; **Undo** and **Redo** at the top of
  the panel go back and forward. Layers are changed on the head only: on an older revision the list is there to look at.
- The lock beside the eye (Ctrl+/) protects the layer: a **locked layer** cannot be deleted, merged (as the upper or the lower
  one), flattened, moved or transformed, or have its layer mask painted, replaced or deleted. Showing, opacity, blend, a name,
  order and Duplicate stay open. Locking is a revision like the rest, so Undo takes it back, and the lock is kept in an `.ora` (and a
  `.fuguepack`). The layer list says "locked" in `fugue canvas layer list`.
- **Generate reads this layer only** (the row's menu; again on the same layer, or the x in the notice, goes back) makes the
  task bar's Generate read that layer's own pixels, as Canvas Region's **Layer** input does, instead of the whole picture. It is a
  view state, like Show alone, not a revision; it ends with the canvas, and when the layer is renamed or deleted. Only a paint layer
  whose name no layer above shares can be read this way.
- Hover a layer to see where it came from (the Canvas Write that made it, and when).

## Tools, masks and Quick Mask

A transparent canvas shows a **checkerboard** under the canvas's own rectangle in the Canvas view, so its transparency and its edge can be seen (Photoshop's transparency grid). The squares keep one size on screen (8 px, `CheckerItem`: Photoshop and GIMP do the same) whatever the zoom and move with the pan; it is under every layer and is only drawn, never part of an export, a thumbnail or the picture the picker samples. An opaque canvas covers it. Choosing a tool with the pointer gives the focus back from the task bar's words field to the canvas, so Ctrl+Z undoes on the canvas and the words stay.

The Canvas view has a narrow column of tools at the left of the picture, with Photoshop's keys (they work while the
pointer is over the view; over the Layers panel the panel's own keys win). The tooltip of each says its key:

- **Hand** (H, or hold Space with any tool): drag the picture to pan. **Zoom** (Z): click to zoom in, Alt+click to
  zoom out. The wheel zooms and the middle button pans with every tool.
- **Rectangle region** (M or R), the tool you start with: the region rectangle described above.
- **Lasso** (L): drag freehand around the area; letting go closes the outline and it becomes the selection (a soft, anti-aliased edge).
  A new lasso replaces the selection (or does what the options bar's **New, Add, Subtract, Intersect** says), **Shift** adds to it, **Alt**
  subtracts, **Shift+Alt** intersects; Escape drops a drag; Ctrl+Z takes the step back. It is
  the same selection Quick Mask paints (below), shown as marching ants, and the task bar's Generate uses it (the Region gets it as its
  `selection` input and the live frame follows its bounds). Select > Inverse, Deselect and Modify work on it. A rectangle drawn after
  it replaces it.
- **Object select** (W): click an object to select the part under the pointer, drag a box around it to select the whole object, with a
  model (the `select-object` action; [masking](masking.md)). Shift adds, Alt subtracts, Shift+Alt intersects; the options bar's row of modes
  is the same as the lasso's. A marker shows each click. Escape drops the clicks that wait and cancels the run. Over a canvas W picks this tool; elsewhere
  it is still the workflows panel's key.
- **Mask brush** (B) and **eraser** (E; X swaps them): paint a layer mask, or the Quick Mask selection. `[` and `]`
  make the brush smaller and larger; Alt+drag on the picture sizes it (left and right) and sets its hardness (up and
  down). Size, Hardness and Opacity are in the bar over the picture.
- **Quick Mask** (Q), at the foot of the column.

The bar over the picture shows the current tool's settings and what the brush paints.

**A selection limits the mask brush** (as in Photoshop). With a selection active (a lasso, a Quick Mask selection, or a region
rectangle) the brush, the eraser, Invert, Reveal all and Hide all change the layer mask only inside it; the part outside stays as it
is. A selection's soft edge (a feathered one) lets that part of a stroke through, so the paint fades out at the edge. A painted
selection wins over the rectangle. Each stroke group is still one revision. The same clip is in the engine
(`MaskPaint::setClip`), so every paint path uses it.

**Paint a layer mask.** Select a layer and press **Add mask** (under the Layers list, in the layer's right-click menu,
or Ctrl+Shift+M): the layer gets a mask that shows it all, and the brush takes it ("Mask of <layer>" in the bar; the
mask's thumbnail gets a frame). A click on the mask thumbnail of a layer that has one does the same. The brush hides
the layer where you paint and the eraser shows it again; the hidden part has the accent color while **Overlay** is on (\ turns it
off to see the result). The strokes you make in a row are one step: when you stop for a moment they become a new
revision of the canvas (History names it "Painted: <layer>"), and Ctrl+Z takes it back. The `⋯` menu has Invert
(Ctrl+I), Reveal all and Hide all, one step each.

**Paint the area to change (Quick Mask).** Press Q, or the Quick Mask button: the same brush now paints a selection, in
the selection, which no revision keeps (the options bar says "Selection"). **A stroke is the selection the moment you let go**:
the ants outline what you have painted at once, and follow the stroke as it grows. Strokes add to the selection (the brush
adds, the eraser subtracts, X swaps them); a rectangle selected before the first stroke is painted in first, so the stroke adds to
it; to start again press Ctrl+D. Each stroke is one step of the selection's own undo (Ctrl+Z, also after leaving Quick Mask;
Deselect is a step too, so Ctrl+Z after Ctrl+D brings the selection back). The red tint is optional: **\** turns it on
in Quick Mask (it is off to start, and separate from a layer mask's Overlay); it shows by itself when the ants have nothing to outline
(a stroke under 50% opacity has no 50% edge). With a Canvas Region node followed, **Use selection** (also with Quick Mask off, while
a painted selection exists) gives it the selection as the area to change, as one undo step of the workflow: the next run redraws the
painted part, and its result lands as a layer; the Graph's node is not written by a stroke, only by Use selection. The task bar's
Generate uses the selection with no step. Drawing a rectangle afterwards replaces it. Press Q again to give the brush back to a layer mask
or the tool before; the selection stays, with its ants, until you clear it (**Select > Deselect**, Ctrl+D, or Escape) or change canvas.

**A layer as the selection.** Ctrl+click a layer's mask thumbnail in the Layers panel (Ctrl+Shift+click adds, Ctrl+Alt+click
subtracts), or the layer's row menu: **Selection from layer mask** (the mask as it is) and **Selection from layer** (the layer's
alpha). It replaces the selection, as a lasso does, and is the same one step of its undo.

Canvas Region's **Selection** input (advanced) is what Use selection writes: the hash of the stored selection. With
it, the Mask input and the rectangle are not used; the selection's bounds are in X, Y, Width and Height so the frame
and the size the model gets read right. A replay of the run reads the same selection.

**Marching ants (#313).** Whatever is selected shows as an animated dashed outline, black and white so it reads on any picture:
the rectangle's sides, or the edge of the painted, lasso or layer-mask selection (the mask at 50%: a feathered edge is outlined
in its middle). The dashes move slowly (8 px a second, 8 redraws a second) and only while a selection exists; they follow pan
and zoom, show with Quick Mask on or off (the rectangle only while no painted selection exists: the painted one is what Generate uses), are hidden while a rectangle is dragged, and
**Select > Deselect** removes them. The outline of a mask is computed for the part in view only, on a grid of two screen
pixels, so a huge canvas costs what a small one does; at 100% and below it can lie up to one pixel off the true edge.
Not yet: there is no reduced-motion setting.

## Modify and transform a selection

**Select > Modify** and **Select > Transform selection…** (#251) change the selection by a number you type, with Photoshop's
meanings. Each asks in a small dialog (Enter applies, the last amount is offered again) and is one step of the selection's own undo
(Ctrl+Z in the view). They need a selection: the painted one, or a rectangle (the free one, or the Region node's), which is
painted into the selection first (the free rectangle goes; the Region node's area stays until Deselect). The result shows as the
marching ants (#313); Quick Mask is not switched on.

- **Expand** and **Contract**: every edge moves out or in by N pixels (round corners). A selection against the picture's edge is not eaten from that side.
- **Feather**: the edge fades over about N pixels each side of where it was (a Gaussian). A selection reaching the picture's edge stays solid there.
- **Border**: a band N pixels wide centered on the edge (an odd width puts the extra pixel outside); the inside is let go.
- **Smooth**: blurs by N and keeps what is more than half selected: rounds corners and drops specks.
- **Transform selection**: Scale in percent and Rotate in degrees about the selection's center, then Move right and down in pixels. There are no handles to drag yet, and no live preview: Undo takes it back. What leaves the picture is lost.

An amount is 1 to 250 pixels. The work is `engine/mask_ops.h`: Expand and Contract run the Grow Mask node's own 3x3 pass (`morphPass`, shared), alternating the tapered and the full footprint so the growth looks round (the node alone makes a diamond).

## The menu bar

The Canvas view has its own menu bar at the top, in the File > Canvas… dialog and in an area alike (#232). Every option of
the view is a row of a menu, with its key beside it; what does not apply to the canvas now is greyed.

- **Canvas** (it was File; the window's File is the workflows', #262): New canvas…, Open canvas… (the picker), Import picture… (also a `.psd` or a `.fuguepack`, below), **Export** (Export as…: PNG, JPEG, WebP flattened, .ora or .psd
  with layers, by the extension; Export with quality and scale… and Export layers as files…, #247 and #248, above; never replaces a file), **Share…** (asks, then where: a `.fuguepack` of the canvas as it is now, or with its history; see Sharing a canvas), Rename canvas…, Duplicate canvas (the whole history, under a new
  id; the copy is shown), **Clear canvas…** (asks; one undoable step that leaves one empty layer of the same size),
  **Delete canvas…** (asks; permanent; the next canvas is shown, or the empty state) and Close canvas (the dialog closes; an
  area shows no canvas).
- **Edit**: Cut, Copy, Copy merged and Copy selection as mask, Paste as new layer, Paste as new canvas and Free transform (below), and Undo and Redo of the canvas's own history, as the keys do. It stays here, and not only in the window's Edit, because the canvas has its own history and the File > Canvas… dialog covers the window's bar.
- **Select**: Select all (Ctrl+A: the whole canvas as the rectangle, or the whole Quick Mask), **Deselect** (Ctrl+D, and
  Escape when nothing is being dragged or run: it clears the free rectangle, sets the Canvas Region node's area back to 0, 0, 0, 0 = the
  whole canvas as one undo step, and clears a painted selection), Inverse (Ctrl+Shift+I, the painted selection), Quick Mask
  and Use selection, **Modify** and **Transform selection** (below).
- **Layer**: New layer, Duplicate layer (Ctrl+J), Delete layer, Layer properties…, a **Layer mask** submenu (Add layer mask, Reveal all, Hide all, Invert mask, Mask overlay, Mask alone), Group, Ungroup, Merge down, Flatten. The layers panel keeps its own rows (rename, order, the eye and the lock).
- **View**: Fit, 100%, Zoom in, Zoom out, History, Layers, Compare, Advanced details, Snap region, and
  **Tools** (Hand, Zoom, Rectangle region, Mask brush, Mask eraser, swap, brush size); then the rulers, grid and guides below.

**Rulers, grid and guides (#253).** View > Rulers (Ctrl+R) puts a ruler along the top and the left of the picture, in the
canvas's own pixels; it follows zoom and pan. Drag from a ruler onto the picture to pull out a guide (from the top ruler a
horizontal one, from the left a vertical one; its position shows in a chip while you drag). Drag a guide to move it; drag it
back onto a ruler, or off the picture, and let go to remove it (View > Clear guides removes all). View > Guides (Ctrl+;)
shows or hides them, View > Grid (Ctrl+') shows a grid, and while it is on the options bar has a **Grid** spacing field (the
default is 64 px; the grid is not drawn, and does not snap, while its lines would be closer than 6 screen pixels).
View > **Snap to guides and grid** (Shift+Ctrl+;) pulls the Rectangle region's edges (the selection) to a guide or grid
line that is shown and within 8 screen pixels; a move keeps the rectangle's size and follows the edge nearer a line. It works
with, and wins over, **Snap to 16** (the node's Multiple of) when a line is close. Guides and the grid's spacing belong to the
canvas: they are kept in `guides.json` in the canvas's folder, not in a revision (no history step, Undo does not take them
back; Duplicate canvas copies them), and a damaged file reads as no guides. Guides, grid and rulers are shown only for one
picture, not while comparing. A press within 6 pixels of a guide with the Rectangle region or Hand tool takes the guide, not
the frame.

**Copy a selection (#327).** Edit > **Copy** (Ctrl+C while the Canvas view is the one in use; the Graph's Ctrl+C still copies nodes) puts
the selected pixels of the current layer on the system clipboard as a picture, as Photoshop's Copy: the picture is cut to the selection's
bounds and the selection is its alpha (a lasso gives a cut-out, a feathered edge fades out, the layer's own transparency stays, its layer
mask is applied, its opacity and blend mode are not). **Copy merged** (Ctrl+Shift+C) does the same with every shown layer flattened. The
selection is the painted one (lasso, Quick Mask, selection from a layer), else the rectangle, else the whole canvas: with nothing selected
Copy takes the whole layer. **Copy selection as mask** (Edit menu, no key) puts the selection itself on the clipboard as a gray picture
of the canvas's size, white where it is selected, so it lines up with the canvas when used as a mask. Nothing is stored in the canvas
and no undo step is made; a notice under the picture names what was copied, and a refusal (no layer picked, a mask layer, a selection
that holds nothing) says why. What was copied pastes anywhere: Ctrl+V in the Graph makes a **Load Image** node holding it, with both parts: when the copy came from a
painted selection (lasso, Quick Mask, selection from a layer) the clipboard also carries the selection, and the paste keeps it as the
node's painted mask (white is the part to change, the picture's size), so the node's **Image** output is the pixels and its **Mask**
output the selection from one Ctrl+C and one Ctrl+V. (A rectangle or no selection adds no mask: it would be all white.) A copied mask
alone (Copy selection as mask) pastes as a gray picture: wire its Image output to Image to Mask. Ctrl+V in the Canvas view makes the
picture a new layer, and other programs take it as a PNG.

**Cut (2026-12-02).** Edit > **Cut** (Ctrl+X while the Canvas view is the one in use; the Graph's Ctrl+X still cuts nodes) is Copy's
picture on the clipboard and the same pixels taken out of the current layer, as ONE revision (producer `canvas-view:cut`, history "Cut:
<layer>"); Undo brings them back, and Paste as new layer puts the piece down again. The pixels go as the Eraser takes them: the layer's own
alpha is multiplied by what is not selected (a feathered edge fades, a rectangle clears fully; the layer's mask, opacity and blend mode are
not touched). Unlike Copy, Cut needs a selection (a painted one or the rectangle): with none the row is off and the key does nothing,
since a whole-layer cut by a stray key is a bigger loss than a whole-layer copy; it is off too for a locked layer, a mask or group layer, or
an earlier revision. The window's Edit > Cut is the Graph's (as its Copy is).

**Paste and place a picture (#236).** Edit > **Paste as new layer** (Ctrl+V while the Canvas view is the one in use: the pointer is
over it or it has the focus, as for every key of the view; the Graph's Ctrl+V still pastes nodes) puts the clipboard's picture on the
canvas as a new layer above the current one (on top when none is picked), centered in what the view shows of the canvas, named
"Pasted 1", "Pasted 2"... A picture file dropped on the picture, or Canvas > **Place picture…**, does the same and names the
layer after the file. Each is ONE revision (producer `canvas-view:paste`, history "Layer pasted: Pasted 1"); Undo takes it back.
Edit > **Paste as new canvas** makes a canvas of the clipboard's picture (the same as File > Paste as new canvas). The picture is
**kept whole**: one bigger than the canvas is shown cut at the canvas's edge, and its off-canvas part stays in the layer's original
(below), so it can be scaled down later. A picture comes from outside and is checked first: at most 16384 px a side and 64
megapixels (the canvas's own limit), a file at most 256 MB and only a PNG, JPEG, WebP, GIF, BMP or TIFF by its name, its size read
from the header before anything is decoded; a refusal says why under the picture and changes nothing.

**A layer's original (#236).** A pasted picture, and a layer after a transform (below), keeps the pixels it started from: the layer
record has an optional `"source"` ({width, height, tiles, an optional mask's tiles, the placement (cx, cy, width, height, angle,
flipX, flipY, filter) and `rendered`}), written only for a layer that has one, so every tree from before keeps its hash. The
source's tiles are blobs like any other (shared by content, carried by a package and a duplicate). The layer's own tiles stay the
picture a revision SHOWS (the original placed, cut at the canvas), so the composite, nodes, a flattened export, **.ora and .psd read the
shown layer as they always did and never see the original**: a file exported and opened elsewhere has the transformed pixels, canvas
sized, with the layer's mask; the original stays in Fugue (and in a `.fuguepack`). `rendered` is a hash of the shown tiles and mask
the placement produced: a layer painted on, or given another mask, since then no longer matches it, and its next transform starts
from the layer as it is then (Photoshop's rasterise-on-paint).

**Transforming a layer (#236).** Edit > **Transform** has Flip horizontal, Flip vertical, Rotate 90° clockwise and Rotate 90° counterclockwise for the
current paint layer (a group, a mask layer and a picture layer say in words that they cannot be moved or transformed: transform the group's layers, or
merge it into one layer first). A layer is drawn from its **original**: a pasted picture's own pixels; for a plain layer, the first transform takes
the smallest rectangle that holds every pixel that is not transparent (Photoshop's Free Transform box) as the original and draws it again, its
layer mask cut to the same rectangle and **transformed with it** (where the layer has nothing the mask hides nothing). Every later transform
starts again from the original, so scaling a layer down to a tenth and back to its size gives the original pixels exactly, and a picture
bigger than the canvas that was scaled down shows all of it. The picture is resampled on premultiplied alpha (a transparent edge leaks no color) with
**Lanczos** (the default) or **bicubic**, their support widened when shrinking, or **nearest** (for pixel art; a turn then has no soft edge);
a quarter turn and a flip lose nothing, any other angle is resampled a second time at the turned positions with a one pixel soft edge. Only the part the
canvas shows is computed. A layer may reach past the canvas edge: the layer's tiles are cut there (the canvas is the picture), the original keeps the
rest; a layer is at most 32768 px a side and 16384 x 16384 px. Each transform is ONE revision (producer `canvas-view:transform`; History says
"Layer moved: Fill", "Layer scaled: …", "Layer rotated: …", "Layer flipped: …", or "Layer transformed: …" for several at once). A layer painted on, or
given another mask, since its last transform has no current original: its next transform starts from the layer as it is. Growing the canvas
(Canvas size) moves the original with the layer. The sizes and the placement are kept to a thousandth. Not yet: transforming a group, a mask layer
or a selection together with a layer, and a command line verb (`fugue canvas layer transform`).

**Move and Free Transform (#236).** The **Move** tool (V, in the tool strip under Zoom) moves the current layer: a drag anywhere on the picture, and the
layer is drawn at its new place while the canvas under it has the layer left out; when the button is let go it is ONE revision ("Layer moved: Card").
Shift holds one axis. The arrow keys nudge it one pixel, with Shift ten, each a revision, while the picture has the focus. **Edit > Free transform**
(Ctrl+T, any tool) opens the layer's box: eight handles (a corner or an edge scales from the opposite one, the box's own edges when it is turned), a drag
inside moves it, and a drag just outside a corner turns it about its center. **Shift** keeps the proportions (and turns by 15° steps, and moves along one
axis), **Alt** works from the center, and the size never goes under 1 px or flips (Edit > Transform flips). The options bar has X and Y (the center),
W and H (with a **Link** toggle that scales the other side along when one is typed), Angle, the resampling (Lanczos, Bicubic, Nearest) and Apply and
Cancel; the numbers and the drag are the same box. **Enter** or Apply keeps it as ONE revision, **Escape** or Cancel leaves the layer as it was; another
tool picked, or Apply with nothing changed, writes nothing extra (a box nobody changed makes no revision), and another layer or canvas ends the box.
**Snapping** uses the view's guides and grid (View > Snap to guides and grid, #253) through the same targets as the Region frame: a move is pulled by the
nearest of its bounds' edges and middle, a handle drag of an unturned box by the edge it moves; nothing snaps with Shift, Alt or a turned box. The pull
is not clamped to the canvas (a layer may reach past it; `snap::snapFloating`). Only a paint layer can be moved or transformed: a group, a mask layer
and a picture layer say so in words and nothing opens. The preview shows the layer without its layer mask and blend; the revision has both.

A greyed row with the tooltip "Not built yet (#N)" is a feature that is planned and tracked in issue N; it is not a command and has
no key ([the research](canvas-menus-research.md) says what the other editors have and what was decided). The top bar keeps the
canvas picker, Fit and 100%; each tool's own settings stay in the options bar.

## The task bar: Generate on the canvas

You can change the canvas without opening a workflow (#231, [design](canvas-actions-design.md)). Draw a rectangle on
the picture, or paint a selection with Quick Mask, and a bar appears under it (above it when there is no room; across
the foot of the picture in a small area):

- the **action** menu: **Auto** (picks the action from the selection and the prompt) and the actions: every template
  whose workflow carries an `action` block (the bundled Generative fill, and any of your own or your project's), listed
  again each time the menu opens;
- a **Select** group in that menu: the actions that make a selection instead of a picture ([Select subject and Select by
  words](masking.md#in-the-canvas-view-select-subject-and-select-by-words), also in the Select menu). With one chosen the button is
  **Select**, the field holds what to look for, and one more row says how the result goes into the selection;
- the **prompt**: type what should be in the selection and press Enter (Ctrl+Enter is still Run of the Graph); **leave it
  empty and Generative fill fills the selection from what is around it** (the same instruction Remove uses, so the result is a
  removal when there is something to take away). Up and Down in an empty field bring back earlier prompts; the clock button lists
  the last 20;
- **Generate**, which becomes **Cancel** while it runs (Escape too); a cancelled run adds nothing;
- **Advanced**: a popover with the action's other settings (see below), **Count** and **Edit workflow** (opens the chosen
  action's graph as a new tab of the Graph and shows the Graph; Save asks where, and a bundled action is never written; from
  the File > Canvas… dialog, which hides the Graph, the dialog closes);
- `⋯`: **Clear prompt history…** (it asks first).

While it runs, the selection's outline moves and the bar says "Generating… 45%" ("Generating 2 of 3… 45%" with Count 3). With the Sampler preview setting on,
the sampler's step frames also show inside the selection (clipped to it, over the dimmed outline) and fade into the layer when it lands. The result is a layer on the latest
version, named from the prompt, with the selection's soft edge as its layer mask; Undo takes it back. Generate works on
the latest version only: on an older step the bar says so and offers **Back to latest**. When something goes wrong the
bar says it in one line ("Not enough GPU memory. Try a smaller selection."). On first use it says which models are
missing, how large they are and their licences ("Generative fill needs 3 models, 8.9 GB. License: Apache-2.0.") with **Download**, which goes through the
window's download line; Generate stays off until they are here. A model whose same weights are on disk in another file (another quantization, or the
same one from another publisher; never a fine-tune) needs no download: the bar says which file it uses ("Using flux-2-klein-4b-Q8_0.gguf (same model, Q8_0) from your disk.").
The first time it reads the file ("Reading … 45%", once) and then runs. Settings > General > "When a model is missing but the same model is on disk" turns this off (Ask me).

An action is an ordinary workflow with an `action` block (see the design): the bar copies it, puts in the canvas, the
latest version it showed (by full hash), the selection (a rectangle, or the painted selection stored by content), the
prompt and a random seed, takes the Canvas Region's padding and scale from the router
([research 6](inpaint-outpaint-research.md#6-the-router)), and queues it as an ordinary run: it shows in the queue
panel under the action's name and waits for the GPU like any run. The bundled Generative fill
(the `generative-fill` template of fugue-workflows, category Canvas actions; `share/actions/generative-fill.fugue` is the same
workflow compiled into Fugue, used only when the library lacks it) is the recommended workflow of the research: FLUX.2 Klein
4B Q8, 4 steps, the selection redrawn near 1 MP with the crop as its reference, a Blend of 16. If you generate again
with exactly the same prompt, seed and selection on the same version after an Undo, the cached result is placed again.
The prompts you type are kept per project, 200 per action, and never shared with another project.

### Refine, Remove and Expand

Three more actions are in the action menu (templates `refine`, `remove` and `expand`, category Canvas actions; same
model, FLUX.2 Klein 4B Q8, 4 steps, as Generative fill):

- **Refine** redraws the selection lightly, keeping its shapes and colours (strength 0.7: a noise level, 0.55 polishes,
  0.9 restyles). The prompt is optional: left empty it asks to refine the details. The strength is the action's Advanced
  input, offered as **Light** (0.55), **Default** (0.7) or **Restyle** (0.9).
- **Remove** takes out what is selected and fills it from its surroundings: no prompt, a fixed instruction, the selection
  blurred into the surroundings first and at least 128 px of them in view. **Remove with LaMa** (template `remove-lama`, the
  action menu lists it beside Remove) is for hard removals: a LaMa pack ([Remove Object](../examples/packs/io.github.bmaltais.fugue-remove-object),
  big-lama: code and weights Apache-2.0) does that first fill and the same Klein pass polishes it. It needs the pack (the bar offers to install it
  and asks first) and a 208 MB LaMa model, which the bar offers to download. It has Remove's inputs. The PhotoCraft panel offers the two as Remove's **Method**, Klein or LaMa.
- **Generative fill with no prompt** fills the selection from its surroundings: its fallback instruction (Remove's) goes to the Text Encode in place of your words, past the wrapper that fits an object inside the selection. The router gives it Remove's room (at least 128 px of surroundings in view), and `fugue canvas act generative-fill` does the same with no `--prompt`. Its Advanced **Strength** (0.05 to 1, the sampler's noise level; 1, the default, redraws the area in full, lower keeps more of what is under it) works as before, with or without words.
- **Expand** grows the canvas, then continues the picture into the new border. It needs no selection: the bar shows a
  **Grow the canvas** row: how the canvas grows, **One side** (Left, Right, Top or Bottom, and how much, 25% or 50% of the
  picture's size on that side) or **to a shape**, Original, 1:1, 5:4, 4:3, 3:2 or 16:9. A shape grows the shorter axis the same on both
  sides (in multiples of 16, so it can miss the shape by up to 16 px), so the picture is centred; 5:4, 4:3, 3:2 and 16:9 have a second button, **Landscape** or
  **Portrait** (16:9 turned round is 9:16); Original, and a picture that already has the shape, grow a quarter more on every side.
  Generate first grows the canvas (one step in History, Undo takes it back; the new area is pre-filled from the edge
  pixels as a layer called "Expanded area") and then fills the new border plus 32 px of the old picture, with the whole
  picture in view (with only a band of it beside the strip the model often gave the stretched pre-fill back as a smeared strip, #847); on several sides the redrawn part is the whole ring of new border at once (a mask selection of it),
  so the corners are one piece and the old picture stays as it is. The prompt is optional (a description of the whole scene
  helps). **A big jump is rounds**: no side grows by more than about half the picture's size in a round, so 16:9 from a portrait
  picture is two rounds (each grows, then fills), the bar says "1 of 2", "2 of 2", and Count makes its variations in the last
  round. It is one growth: if any round fails, is cancelled or its result is not placed, the whole growth is taken back (the head moves back to the revision
  before the first round, as Undo does, and the bar says "The canvas is back to its size: Expand was cancelled."; Redo brings the
  growth back, a round at a time). When the canvas changed meanwhile (a variation of Count landed, you edited it, even under a
  round's layer) it is left as it is. `fugue canvas act` does the same and says so in its error. Nothing crops: a negative margin is refused (a crop is the crop
  tool's). Measured on FLUX.2 Klein 4B (2026-12-02, 2 pictures, 2 seeds, 16:9 from a portrait picture): one pass per side took about 38 s and left a smeared strip in three of four; one ring in one pass took 9 s but was blurrier (the whole canvas is redrawn at about 1 megapixel); a ring in rounds kept the picture's resolution and gave four clean results in about 20 s.

- **Upscale** makes the whole picture (every visible layer, flattened, as it looks now) 2 or 4 times bigger and puts it on
  a **new canvas** named Upscaled (Upscaled 2 and so on when taken), which then opens; the canvas you came from is not
  touched, and a selection is ignored. A canvas keeps its size and its revisions are never edited, so a bigger picture is
  a new canvas, not a new revision of the same one. The bar's Advanced popover has **Scale** (2x or 4x, default 2x) and
  the upscale model (Real-ESRGAN x4plus, a 67 MB download the bar offers). The model always works at its own factor; a
  2x result is its 4x result scaled down, which keeps it sharp. **Upscale (no model)** is plain Lanczos resampling: it
  adds no detail, needs nothing to download and no GPU. A result over 16384 px a side or 67 megapixels is refused in
  words and no canvas is made: choose 2x. The result has one layer, named Upscaled: the layers of the source are flattened.
  The new canvas comes from **Canvas New** (below), a sink node any workflow can use.
  **Upscale, best detail** is the same action with SeedVR2 7B (INT8, Restore Image) at 2x or 3x: it redraws detail a plain
  upscale cannot, takes about 15 GB of graphics memory, and refuses a result over 16.8 megapixels (use Upscale for a big photo).

- **Create** and **Create layer** make a picture from your words (FLUX.2 Klein 4B, 4 steps: the model Generative fill
  uses, so there is nothing more to download). The prompt is needed; **Size** (Advanced) is the shape of the picture, Square
  (1024 x 1024), Landscape (1216 x 832) or Portrait (832 x 1216). **Create** puts it on a **new canvas** named Create, which then
  opens, and leaves the canvas you came from untouched (as Upscale does; a selection is ignored). It needs no Region: an
  action of nothing but new canvases that takes no selection reads nothing of the shown canvas, so it has none (the check lets
  that one case go). **Create layer** adds the picture as a layer: in the selection's box when there is one (the selection's shape is the layer's mask, no blend),
  else over the whole picture. The picture is made at Size and fitted to **cover** the area, what overflows cut from the middle,
  so the area is always filled and never has empty bands; the box carries the room of 16 px Canvas Region always leaves round
  a selection, which the mask cuts away, so an edge of the picture is not shown. Count (1 to 4) makes variations, as for a fill. Create layer never reads the picture under the
  selection, so the router decides nothing for it (its room and scale are for a redraw of what is there, as Harmonize's): its
  Region keeps the workflow's own padding and scale, as a select action's does.

### Advanced and Count

**Advanced** (next to `⋯`) opens a popover for the action that is chosen. It lists the inputs the action binds that the bar
has no field for (Strength, Model, Steps and so on), each drawn as it is in the Graph: the drag number, the model picker with
its Download rows. An action can also offer a setting as a few words (Refine's Strength); those are buttons. What you set
stays with the action and the project until **Reset** puts the action's own values back; the action's file is never changed.
**Count** (1 to 4, for an action with a seed) makes that many layers from one Generate: the same picture and selection, a
different seed each (a fixed seed counts up). The first layer is shown, the others land hidden, named "<name> (2 of 3)"; show
one with its eye in the Layers panel. Cancel stops all of them; a run that fails ends the rest. The Region and the text encoding are
read from the cache after the first run, so only the sampling is repeated. The `‹ 2 of 3 ›` strip is a later step.

An action author puts a word setting in the block with `choices` and `choice_values` (the number each word stands for, for an
input whose targets take a number) and a `default` that is one of the words; see the [design](canvas-actions-design.md#12-minimal-schema).

## Fugue from inside PhotoCraft

The PhotoCraft panel ([photocraft-panel.md](photocraft-panel.md), epic #847) is a compact Fugue window for working in
[PhotoCraft](https://github.com/storytold/photocraft) while Fugue does the filling: select an area in PhotoCraft, type what to put there, press Enter,
and the result comes back as one masked layer that one undo removes. `fugue photocraft` opens it, or File > PhotoCraft panel… in the full window. It runs the
companion (`fugue-photocraft`, which owns the PhotoCraft side and calls `fugue canvas act generative-fill`) and shows what Fugue knows: the models of the fill (here, or
**Get ready**, the task bar's own download), the live preview frames and plain reasons. It is the same fill as the Canvas view's task bar, on a picture that lives in PhotoCraft.

## Edit in an editor

**Canvas > Edit in** hands the shown revision to an image editor that opens Photoshop files (PhotoCraft first, then Krita, GIMP and the like: any
program whose desktop entry lists `image/vnd.adobe.photoshop`), and takes each save back. The row is hidden when none is installed. Fugue
writes the revision as a .psd to `<canvas folder>/edit-in/<revision>.psd`, starts the program on it through its desktop entry and watches the
file. A **save** comes back as ONE new revision of the same canvas (producer `canvas-view:edit-in`), on the Head as it is then, so Compare and Undo
work as for any canvas action; a notice with Undo says so. What a .psd cannot hold (the selection layers, a layer's lock, origin and exact
opacity) is carried over from the revision the file was made from, so a save that changed nothing is not a revision. A line over the picture says
the editor has the file and has **Stop**; the file stays and Edit in again on the same revision opens it as it is, and what is in it then is not
a save: only a change made after it opened counts (an Undo is not reversed by an old file). Edit in on another revision makes that revision's file
and the line says that saves to the earlier file no longer come back. The command palette's Edit in uses the first editor, PhotoCraft when it is installed.

Fugue's .psd reading drops what a canvas does not have (adjustment layers, layer effects, vector masks, clipping; text and smart objects stay as their
pixels; [psd-research](psd-research.md)). So a save that would lose any of that is not taken silently: one question lists what would be lost
and offers **Bring back the picture** (the editor's own merged image, as one layer), **Bring back the layers** (without what is lost) or
**Keep editing**. A file whose layers cannot be read at all (too many, too many pixels, a compression Fugue does not read) offers only the picture.
The same question comes when the canvas changed in Fugue after the file was opened, or when the revision opened was not the Head (the Head moved): it
says that bringing the file back replaces those changes, and Undo gets them back. Edit in again while a question waits shows that question. A save that loses nothing, on a canvas that did not move on, comes back at once.
One session per canvas; it goes on while the view shows another canvas and ends when it is stopped, the editor cannot be started, or the
canvas is deleted; an editor that fails to start after the program was launched ends it with what the launcher said. A duplicate of the canvas does not copy the file.

## Sharing a canvas

A canvas travels in a `.fuguepack`, the same kind of file as a shared workflow (spec 11.5), so a teammate opens it with Fugue.
**Canvas > Share…** (the Canvas view) asks what goes in: **As it is now…** (the layers, their masks and properties, with no
history: one revision) or **With history…** (the head and every revision it came from, so the other person can undo your
steps). Candidates and what an Undo left for Redo stay out. `fugue canvas export <id> <file>.fuguepack [--history]` does the
same; the file is never written over another.

Opening a package that carries a canvas (File > Open, a double click, **Import picture…** in the Canvas view or
`fugue canvas import <file>.fuguepack`) imports it as a canvas of your own, under its name or the `--name` you give. It never
replaces a canvas of yours: when the package's id is one you already have, the canvas gets a new id and the notice says so.
A package is untrusted input: its files are read only by the hashes its manifest lists, never by their own names or paths;
every revision, tree and tile must be what its hash says and every tile the size its place gives, or nothing is imported
(`canvas_corrupt`); names outside the package's folder, links, and files or packages past the size limits are refused
(`invalid_document`), and all of it is checked before a canvas appears in your store. Layout and checks: `src/engine/canvas_package.h`.
