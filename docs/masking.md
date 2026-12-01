# Masks and inpainting

Everything here is built (#167); the design and its reasons are in
[spec 14.4](spec.md#144-masking-and-inpainting-167).

## What a mask is

A mask is a gray picture the size of the picture it goes with. **White is the part to change,
black the part to keep.** Gray is in between: it softens an edge when the result is put back.
Mask ports are drawn as hollow squares, and picture ports as filled squares.

You get a mask from:

- **Load Image**: paint on it (the Paint mask row on the node). With nothing painted, a picture
  with transparency gives its transparent part as the mask, as in ComfyUI.
- **Paint Mask**: paint over any picture, a generated one too.
- **Pad**: the new border of an outpaint.
- **Solid Mask**, **Image to Mask**, and the mask nodes that change one: Grow Mask, Feather Mask,
  Threshold Mask, Invert Mask, Combine Masks. **Keep Boxes in Mask** keeps the boxes (Find by Text's) that lie in a mask's white (Select by words, below).
- **Apply Mask as Alpha** is the other way round: it puts a mask into a picture's alpha channel, so
  the picture is transparent where the mask is 0 (a cutout). Save it as PNG or WebP to keep it.

<p align="center"><img src="images/inpaint-result.png" alt="Inpaint: the picture with the armchair painted over, the result, and the difference, which shows nothing outside the mask" width="760"></p>

## Painting

Paint mask opens the editor at full size, with the Canvas view's tools and keys. Brush (B) and
Eraser (E, or X to swap them) paint with a round brush: `[` and `]` change its size and Shift with
them its hardness, or Alt+drag does both; the bar over the picture has them as numbers, with the
brush's opacity. Lasso (L) fills a shape you draw, Rectangle (M or R) a box; Alt erases it. Ctrl+I
inverts, Shift+Delete clears, and each has a button in the top row, as Fill has. Ctrl+Z and
Ctrl+Shift+Z undo and redo each stroke. Hand (H), a middle drag or Space+drag pans, Zoom (Z) or the
wheel zooms, 0 fits and 1 shows 100%. `\` hides the mask's tint, Alt+`\` shows the mask alone. OK
keeps the mask, Cancel or Escape drops what you painted since opening.

<p align="center"><img src="images/mask-editor.png" alt="The mask editor over the Inpaint template's picture: the armchair painted in the accent color" width="760"></p>

The mask is saved as its own file beside your pictures, so the picture itself never changes, and
a saved workflow, a shared package and a template carry it. Paint Mask works the same way over a
picture that comes from another node, a generated one too:

<p align="center"><img src="images/mask-paint-node.png" alt="A Load Image node wired to a Paint Mask node: the mask output port is a hollow square, the picture ports filled" width="520"></p>

## Change a region: the Inpaint template

File > Browse templates > **Inpaint: change a region**.

<p align="center"><img src="images/inpaint-graph.png" alt="The Inpaint template: Load Image with its painted mask, the Inpaint (crop and stitch) group, Save Image and Preview" width="760"></p>

1. Put your picture in Load Image and paint over what should change. Paint a little past its edge.
   The template comes with an armchair painted over; click Paint mask to change it.
2. In the group's Prompt, say what should be there ("a mustard yellow velvet armchair").
3. Run. Only the painted part changes. The rest is your picture's own pixels, apart from the
   Blend width around the mask where the two are mixed.

The template's group, **Inpaint (crop and stitch)**, cuts out a box around the mask with room
around it (Padding), redraws that box at about 1 megapixel, whatever the size of your picture,
and puts it back with a soft edge (Blend). So a small region gets the model's full detail, and
no seam shows.

The group's settings, and what the template sets:

| Setting | Template | What it does |
| --- | --- | --- |
| Prompt | what should be there | Text Encode, with the crop as its reference: FLUX.2 Klein then keeps the shape and the light of what is there. Without the reference the new chair lost its legs and its place. |
| Steps, Guidance | 4 and 1 | FLUX.2 Klein is distilled. The group has no default for these, so each model's template sets them. |
| Denoise | 1 | 1 replaces what is under the mask. |
| Padding | 64 px | Room around the mask that the model sees. More gives more context and a smaller region at the same 1 megapixel. |
| Megapixels | 1 | The size the crop is redrawn at. 0 keeps the crop's own size. |
| Blend | 16 px | The soft edge outside the mask. Beyond it the picture is untouched. |
| Seed | random | |

<p align="center"><img src="images/mask-group.png" alt="Inside the Inpaint (crop and stitch) group: Crop to Mask, Text Encode, VAE Encode, Sampler, VAE Decode, Stitch" width="760"></p>

The group is made of six ordinary nodes (Crop to Mask, Text Encode, VAE Encode with the mask, Sampler,
VAE Decode, Stitch). Enter it to change any of them, or ungroup it.

## Extend a picture: the Outpaint template

<p align="center"><img src="images/outpaint-graph.png" alt="The Outpaint template: Load Image, Pad, Text Encode, VAE Encode with Pad's mask, Sampler, VAE Decode, Composite Masked, Save Image and Preview" width="760"></p>

**Outpaint: extend a picture** adds a border with Pad (256 px on the left and right, feathering
40), redraws only the border, and puts your picture back over the result with Composite Masked
through Pad's mask. The sample picture is 768 px square, so the padded one is about 1 megapixel,
the size FLUX.2 Klein works at. Set how much to add on each side in Pad, and describe the whole
scene in the prompt, not only the new part.

The prompt is not given the padded picture as a reference here. With it, FLUX.2 Klein at 4 steps
copied the gray border and left it gray; without it, the border is drawn from the prompt and the
picture around it. (The inpaint template is the other way: there the reference helps.)

## Tips

- **Seams.** Paint a little past the object, and keep Blend (Stitch) or a Feather Mask before
  Composite Masked. The model works on blocks of 8 or 16 pixels, so the exact edge always comes
  from the blend.
- **Small regions.** Use the crop-and-stitch group (or Crop to Mask and Stitch), not the whole
  picture, so the region is redrawn at the model's resolution. Crop to Mask gives the crop, its mask
  and a stitch handle (the diamond port) that remembers where the crop came from; wire the redrawn
  crop and that handle into Stitch. The crop must keep its shape (to within 2%) or Stitch says so.
  Padding 64 px, 1 megapixel and Blend 16 px are the defaults; Megapixels 0 keeps the crop's size.
- **Denoise.** 1 replaces what is under the mask. Lower keeps its shapes and colors. Below 1, put
  a Fill Masked (blur) before VAE Encode when the old content should not show through.
- **Outpainting.** Pad adds the room and fills it from the picture's own edge, stretched and blurred
  (Fill `edge-blur`, the default; `edge`, `gray` and `transparent` are the others), because an
  outpaint that starts from gray or from a blur across a one-sided hole pulls the gray in. Extend
  Edges does the same for any masked hole (a strip at the picture's edge, a removal beside it). The
  Canvas view's Expand uses the same fill (`fugue canvas resize`).
- **Color shift.** An edit can come back a little lighter, darker or tinted at the seam. Color Match
  (the picture, a reference, and the mask so only the kept part is measured) moves the picture's
  colors to the reference's; put it before Composite Masked or Stitch, and lower Strength to keep
  some of the new color. The reference is the original picture.
- **Wrong way round.** If the rest of the picture changed and the painted part did not, the mask
  is inverted: use Invert in the editor or an Invert Mask node.

## Models

These work with Fugue's helper:

- **Models made for inpainting**, which take the mask themselves: FLUX.1 Fill dev, SDXL Inpaint,
  SD 1.5 and 2 Inpaint, and Flex.2. Load Models loads FLUX.1 Fill
  (its T5 in Text encoder, CLIP-L in CLIP-L). SD and SDXL inpaint models are not loadable by it yet
  (gap G2 in
  [inpaint-outpaint-research.md](inpaint-outpaint-research.md#7-gaps-in-fugue-proposed-issues-not-filed)).
- **Any other picture model**, where the mask holds the rest of the picture in place at every
  step: FLUX.2 Klein 4B and 9B (the templates use 9B, checked at 4 steps on an RTX 3090: the masked
  part is redrawn and the rest is the picture's own), Qwen-Image Edit, FLUX.1 Kontext, FLUX.1
  dev, Z-Image, SDXL and SD 1.5 (the SDXL and SD 1.5 ones are not loadable by Load Models
  yet, as above). Which to use for each canvas action, and why, is in
  [inpaint-outpaint-research.md](inpaint-outpaint-research.md).

Video models take no mask. Generate Image takes a mask only from a provider that supports one,
and otherwise says so (`mask_unsupported`, naming the models that can). Today that is an Omarchy
model whose sd-server lists `mask_image`; the Fugue helper redraws through the staged nodes (VAE
Encode with a mask, then a Sampler) instead. The mask must be the size of the start image, and the
result is put back over the start image through it, so everything outside the mask is the start
image's, to the pixel; put a Feather Mask in front for a soft edge.

**Soft mask (gray as a strength).** The Sampler's advanced input *Soft mask* reads the mask's gray as how
much to change (differential diffusion): white is redrawn from the first step, black is kept, and a gray
cell is held to the picture until late in the run, so a 25% gray changes only a little. It gives smooth
transitions with no seam, where a hard mask plus Feather Mask puts a softened picture back. It needs a
latent from VAE Encode with a mask, and it does nothing for an inpaint model (FLUX.1 Fill, SDXL Inpaint),
which reads its mask as white or black. Off, gray is rounded to white or black as before.

## Remove a background

The pack **Remove Background** makes the mask for you: it finds the subject of a picture and gives it as a
mask (white is the subject, soft at its edge). It has two parts, both in the node menu under Image > Mask:

- The group **Remove Background**: a picture in, the **cutout** out (the same picture with a transparent
  background, RGBA) and the **mask**. Save the cutout as PNG or WebP (Save Image keeps the transparency). Its
  advanced inputs are Threshold (hard edge) and Edge shrink (pixels the edge is pulled inward and softened, to
  lose a fringe of the old background). Inside it are three plain nodes you can open with Tab: Remove Background
  Mask, Feather Mask and Apply Mask as Alpha. The template **Remove background** (Load Image, the group, Preview,
  Save Image) is the quickest start; opening it offers to install the pack.
- The node **Remove Background Mask**: only the mask. Wire its `mask` to the Inpaint group, Crop to Mask or
  Composite Masked like any other mask; **Invert** gives the background instead, to redraw everything but the subject.

Without the pack a workflow that uses the group opens, says plainly that the pack is missing and offers to
install it; nothing runs until it is installed.

It is an optional pack (Fugue's own program links no machine-learning code). Install it from
Settings > Packs or with `fugue pack add examples/packs/io.github.bmaltais.fugue-remove-background`. The setup
command it shows, `uv sync --no-dev --extra cpu`, makes a Python environment in the pack's folder with ONNX
Runtime (needs [uv](https://docs.astral.sh/uv/) and the network). For an NVIDIA GPU run
`uv sync --no-dev --extra cuda` in that folder instead and keep Device on Auto (it needs CUDA and cuDNN installed).

The model is not part of the pack. Open the node's Model picker: under Download it lists
**BiRefNet general, Swin-T** (224 MB, about 10 s for a 1 megapixel picture on a CPU) and **Swin-L** (973 MB, finer
edges, about 16 s). Picking one asks first, naming the licence (MIT, credit to the authors, commercial use
allowed), the size, the host (github.com) and the folder, and downloads only when you say so. A BiRefNet
`.onnx` file of your own goes in the `birefnet` models folder.

It needs about 8 GB of memory while it runs and frees it a minute after the last run. Threshold (advanced)
makes the edge hard: 0 keeps the soft edge, 0.5 cuts at half. For a cleaner seam, follow it with Grow Mask or
Feather Mask. The pack's folder has its own README with the tests.

## Remove an object

The pack **Remove Object** fills a masked part of a picture from its surroundings with LaMa, a model made for
this. Under Image > Mask it has the node **LaMa Fill** (a picture and a mask in, the picture with the masked part
filled out; only the masked pixels change) and the group **Remove Object** (Grow Mask, then LaMa Fill; Grow mask,
8 px, is its advanced input, so no rim or shadow of the object is left). It is the **pre-fill of the Remove
action**: LaMa makes a clean base, then the same FLUX.2 Klein pass polishes it, which is better than asking the
edit model to invent the fill when a large object sits against the edge of the picture. The scratch workflow
[inpaint-workflows/remove-lama](inpaint-workflows/remove-lama/workflow.fugue) is that wiring (it replaces Fill
Masked in the Remove workflow with LaMa Fill).

It is an optional pack like Remove Background: install it from Settings > Packs or with
`fugue pack add examples/packs/io.github.bmaltais.fugue-remove-object` (setup: `uv sync --no-dev --extra cpu`,
needs uv and the network; `--extra cuda` for an NVIDIA GPU). The model is not part of the pack: the Model picker
lists **LaMa big-lama, 512 x 512** (208 MB, Apache-2.0, about 3 s on a CPU) under Download, asks first naming the
licence, the size and the host (huggingface.co), and checks the file against its SHA-256. The model works at
512 x 512, so give it a crop around the mask for a large picture. MAT is not offered: its weights are for research
only. The pack's own README has the licences and the tests.

## Select an object by points or a box

The pack **Segment by Points or Box** cuts one object out of a picture and gives it as a mask (white is the object,
with a clean edge). It is SAM 2.1, an optional pack like Remove Background: install it from Settings > Packs or with
`fugue pack add examples/packs/io.github.bmaltais.fugue-segment`; the setup command, `uv sync --no-dev --extra cuda`,
makes its own Python environment (275 MB; it runs on an NVIDIA GPU when CUDA 13 and cuDNN 9 are installed, else on the processor). The node is in the node menu under Image > Mask.

Say which object with the node's three text inputs, in **pixels from the picture's top left** (x goes right, y goes down;
the picture's size is on its node):

| Input | What goes in it |
| --- | --- |
| Include points | One point per line, `x y`, inside the object. Add one on each part the first mask missed. |
| Exclude points | One point per line, `x y`, on what must stay out (the shadow, the object next to it). |
| Box | `x1 y1 x2 y2`: two opposite corners of a box around the object. With a box the points are optional. Several lines are several objects, joined in one mask (then leave the points empty): this is how Find by Text's boxes arrive. |

You need a Box or at least one Include point. A box and points together refine each other. The text inputs can also be
wired from other nodes, so a script or another node can give the points. There is no picker on the node's face (a pack cannot
ship interface code); read the pixel position from the picture's large view. On a canvas, **Points in Region** (`fugue/region-points`)
moves points and a box given in the canvas's pixels into the picture Canvas Region redrew (it may crop, scale and shrink it), and the
`select-object` template does it for `fugue canvas act <canvas> select-object --point x,y` (a click) or `--box x1,y1,x2,y2` (a drag).
A click gives the part under it (a shirt, a skirt, a face): SAM keeps its best-scored mask for the point. A box around the object gives
the whole object, and a rough one is enough: of SAM's three masks a box takes the one that covers its middle, not the background along its
rim, and asks again with its centre when all three are background (for a ring, a frame or a wreath, use points on it: its middle is empty); `--box` can go with a `--point` to refine it. The box is the edges of a
rectangle in canvas pixels (0 to the canvas's width and height), corners in any order; one that runs past the canvas is cut to it. The
Canvas view's tool **Object select** (W) makes the same request from a click or a drag on the picture (below).

The model is not part of the pack. Open the node's Model picker: under Download it lists **SAM 2.1 tiny** (117 MB) and **SAM 2.1
base+** (272 MB, finer edges). Picking one asks first, naming the licence (Apache-2.0, credit to Meta and the exporter,
commercial use allowed), the size, the host (huggingface.co) and the folder, and downloads only when you say so. A
bundle of your own (`.zip` with an encoder and a decoder, as in the same repository) goes in the `sam2` models folder.

On a CPU the tiny model looks at a picture in about 1.5 s (base+ about 2.5 s), on an RTX 3090 in under a tenth of a second; the node keeps what it saw, so changing the
points or the box and running again takes a twentieth of a second. It needs a few GB of memory while it runs and frees it a minute
after the last run. Invert gives everything but the object. Soft edge (advanced) gives the model's confidence instead of a hard
edge. For a cleaner seam, follow it with Grow Mask or Feather Mask. The pack's folder has its own README with the tests.

## Select by words

To cut out what you can name, use two nodes of the same pack, **Find by Text** then **Segment by Points or Box**
(both under Image > Mask; one install, `fugue pack add examples/packs/io.github.bmaltais.fugue-segment`). Find by Text
looks for what you name and gives a **box** around each match; Segment turns the boxes into the mask. Wire Find by Text's
`Boxes` to Segment's `Box` and leave Segment's points empty: each box is one object, and the mask is all of them together.

| Find by Text | What goes in it |
| --- | --- |
| Query | What to find, in a few words: `red balloon`. Several things: `glove, red balloon` (periods, commas and new lines separate). A short noun phrase works best. |
| Threshold | How sure the model must be, 0.05 to 0.95 (default 0.3). Lower finds more and more wrong ones; higher keeps the clear matches. |
| Most matches (advanced) | Keep only this many, the best first. 0 keeps all. Use 1 for "the clown", 0 for "every glove". |

The `Preview` output is the picture with each box, its phrase and its score drawn on it: look at it to choose the threshold. When nothing
matches, Boxes is empty and Segment says it has nothing to segment (a select action says "Nothing matched" instead, below).

To look only in a part of the picture, put **Keep Boxes in Mask** (Image > Mask, built in) between them: Find by Text's `Boxes` and Canvas
Region's `Mask` (the rectangle or selection it was given) go in, `Boxes` goes on to Segment. A box stays when the white inside it covers
**Overlap** (0.5) of the smaller of the box and the white, so a rough area drawn inside a big object keeps that object, and a neighbour that only
touches the area goes. Of the boxes that stay, one around everything gives way to the thing itself: a box at least five times the size of
another and around it goes when the small one came first (the better match), or when the big one lies mostly outside the white or covers the
whole picture; the only box always stays. The price: an area drawn inside a big object goes to a small weak match in it, if the finder gives one,
instead of the object (raise the Threshold, or draw around the whole object). At most 1000 boxes are kept. **Most boxes** (advanced) keeps the first few. None kept is an empty list, which a select action reports as "Nothing
matched". The `select-words` template has it.

The model is not part of the pack. Open Find by Text's Model picker: under Download it lists **GroundingDINO tiny** (360 MB,
half precision, the same boxes as the full-precision file) and the full-precision file (719 MB). Picking one asks first,
naming the licence (Apache-2.0, credit to IDEA-Research and the exporter, commercial use allowed), the size, the host
(huggingface.co) and the folder. A GroundingDINO `.onnx` file of your own goes in the `grounding-dino` models folder (the `.pth`
checkpoints of ComfyUI's custom node, which may sit in the same folder, are not read).

It looks once for each phrase: under a second each on an NVIDIA GPU, about 4 s on a CPU. It does best on one clear thing ("the dog",
"a red mug", "glove"), and finds each of several ("tree") but takes a whole thicket for one tree when they overlap: raise the threshold
until the Preview shows one box on each, or give Segment a box or points of your own. It follows names it knows, not
positions ("the left one") or reading text. The first stage gives only boxes, so Boxes can also feed a crop or a script.

## A mask as a canvas selection

**Canvas Select** (Image > Canvas) keeps any of these masks as a selection of a canvas: Canvas Region (the canvas, its
Padding left as it is: only its selection is selected), then
Remove Background Mask, or Find by Text and Segment, then Canvas Select with Region's canvas and stitch. It adds no layer. With a
top-level `action` block such a workflow is a select action, and a script runs it:

```
fugue canvas act canvas-0123456789ab select-words.fugue --prompt "the mug" --wait     # prints the selection's hash
fugue canvas act canvas-0123456789ab generative-fill --selection sha256:... --prompt "a red mug" --wait
```

When Find by Text finds nothing it ends with "Nothing matched “the mug”. Try fewer words.", and a mask with nothing in it with
"No clear subject found." when there were no words. See [canvas.md](canvas.md#in-a-workflow).

### In the Canvas view: Select subject and Select by words

**Select > Select subject…** finds the subject of the canvas and selects it. **Select > Select by words…** puts the task bar in
Select by words: type what to select ("the red mug"; several things with commas between them) and press Enter. Both are templates
(`select-subject`, `select-words`) that carry their pack. The first time, the bar says what is missing and offers it, as it does for any
action: **Install…** (Settings > Packs shows the pack, asks before it installs and asks again before it may run), then **Download**
with the size and the licences. Any select action of yours is in the bar's action menu too, under **Select**.

The result is the selection, shown as marching ants: no layer, no new version. Ctrl+Z brings back the area that was selected
before, a rectangle included. A row of the bar says how the result goes in: **New**, **Add**, **Subtract** or **Intersect** (Select
subject… of the menu always makes a new one). It is put in when you are not drawing: a stroke, a drag or a text field being edited is
finished first. If things changed while the run went:

| Since you asked | What happens |
| --- | --- |
| A new layer came, the size is the same | It is put in, and a notice says the canvas changed |
| You changed the selection | Add, Subtract and Intersect use it as it is now; New keeps yours and says so |
| The canvas changed size, or you look at an older version or Compare | It is not put in, and a notice says why |
| You closed the view or look at another canvas | Nothing |

Cancel, or a run that finds nothing, leaves the selection as it was. The GPU is a later slice (#238).

**A rough area to look in.** Select by words looks only in the area you selected when there is one: draw a rectangle (or any selection), choose
Select by words, type "the mug" and press Enter, and the right one of several mugs is picked. The row under the field has **In the area**,
on by default: click it to look in the whole picture instead. It shows only when there is an area to look in:

| What is selected | The area it looks in |
| --- | --- |
| A rectangle or a painted selection, mode **New** | That selection |
| The same, mode **Add**, **Subtract** or **Intersect** | None: the selection is what the result joins, so the whole picture is searched |
| A result is shown (Select by words, Select subject) | The area you drew for it, in every mode: other words look again there, not only in the result. None was drawn: the whole picture |

The result stays inside the area. When nothing matches in it the bar says so ("Nothing matched “mug” in the area. Try fewer words, or look in
the whole picture."). With **In the area** off the drawn area is kept, so you can turn it on again.
Changing the selection yourself (a stroke, a new rectangle, Deselect, Undo, Redo, another canvas) forgets the area, and what is selected then
is your selection, a result that Undo or Redo brought back too. To look inside a result, use **Intersect**.

### In the Canvas view: Object select (click or drag)

Pick **Object select** (W, the tool column, or Select > Object select) and **click** an object: the part of the picture under the pointer is
selected (a click on a shirt gives the shirt, not the person). **Drag a box** around an object, a rough one is enough: the whole object is
selected. A press that moves less than the system's drag distance is a click; the box has the pixels of both its ends, so a straight drag is a box too. Each is one run of the `select-object` template (SAM 2.1; the same
pack, trust and model download as Select by words, offered by the task bar the first time, the click kept until you press **Select**), and the
result is the selection, one Ctrl+Z step, as for Select subject.

| You do | The result |
| --- | --- |
| click, or drag a box | **New**: it is the selection |
| Shift+click or Shift+drag | **Add** |
| Alt+click or Alt+drag | **Subtract**: Alt is always Subtract, also on a part of an object that came along |
| Shift+Alt | **Intersect** |
| the options bar's **New, Add, Subtract, Intersect** | the mode of a click with no key; the lasso and the task bar's row of a select action use the same one |

A **marker** shows each click, a 12 px circle (+ for New and Add, a minus for Subtract) and each box as an outline, hollow while the
click waits, runs or is held, filled while its result is the selection shown; they go when anything else changes the selection, or the
canvas, the version or the tool. Clicks do not wait for each other to be cancelled: a new New drops what waits and what runs, Add, Subtract
and Intersect queue (eight at most, "Wait for the clicks before."), Escape and Cancel drop them all and cancel the run, and the selection stays as it
was; a click made while the cancelled run is still ending starts when it has ended. What waits was meant for the selection it was clicked on: a change of
the selection by hand (a stroke, a rectangle, Deselect, Undo) drops it, in words, and so does a result that was refused. Subtract or Intersect with nothing
selected, an older version shown, Compare, a point outside the canvas and another run of this window (the Graph's and a Batch's too) are said at once:
nothing runs, and nothing is dropped for it. A run of the command line is not seen here: the click waits in the queue behind it.
While Free Transform is on, a press starts nothing.
A click is about 0.4 s after the first, which takes about 5 s (the worker starts and looks at the picture). Not done: a hover preview, handles
on the box, and a second click that refines the object of the first (a click gives the part under it, so Shift+click adds another).

## From the command line

`fugue workflow new my.fugue --template inpaint-region` writes the template with its picture and
mask beside it; `fugue run my.fugue --wait` runs it. Change the prompt with
`--set inpaint.prompt="..."`. The painted mask is a file in `inputs/` like the picture, so
`--set load.mask=inputs/other-mask.png` changes it (an 8-bit gray PNG, white is redrawn).

## Not yet

Color matching for outpaints is a later issue. The
layered paint canvas is the Canvas view ([canvases](canvas.md)).
