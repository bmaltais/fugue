# Recording the README's screenshots

The pictures in `docs/images/` are drawn by Fugue's own window with Qt's offscreen platform:
no compositor, no desktop session, no pointer. Each is a test that skips unless `FUGUE_SHOT_DIR`
names a folder, so CI runs them as skips. Nothing in them reads your files: the window, its
settings and templates folder are the test's own, and the templates are the bundled ones
(`git submodule update --init` first).

One command re-makes all of them (the table's tests and the header; not `inpaint-result.png` or the tour clips):

```sh
scripts/make-docs-images.sh              # builds the test targets, writes a scratch folder (printed) and a file / size / WxH table
scripts/make-docs-images.sh --install    # the same, into docs/images/
```

It runs each test from `build/` (they find `templates/` there) with `FUGUE_SHOT_DIR`, `QT_QPA_PLATFORM=offscreen` and a scratch
home. About a minute once built. Read the PNGs before `--install`; the Templates window's count may differ in a sandbox.
By hand, one test at a time:

```sh
bin/build test_readme_shots test_canvas_run test_canvas_mask_node
export FUGUE_SHOT_DIR=$PWD/docs/images QT_QPA_PLATFORM=offscreen
(cd build && ./test_readme_shots hero)  # the ones in the table below, from build/
```

| File | Test |
| --- | --- |
| `hero.png`, `hero-light.png` | `test_readme_shots hero` (`FUGUE_SHOT_TEMPLATE=<folder>` picks another template) |
| `templates.png` | `test_readme_shots templatesDialog` |
| `node-library.png` | `test_readme_shots nodeLibrary` |
| `group.png` | `test_readme_shots group` |
| `results.png`, `results-light.png` | `test_canvas_run savesFinishedWorkflowsWhenAsked` |
| `inpaint-graph.png`, `outpaint-graph.png` | `test_readme_shots maskTemplates` |
| `mask-editor.png` | `test_canvas_mask_node saveTheEditorOnTheTemplatesPicture` (the editor open on the Inpaint template's Load Image; the window, not trimmed) |
| `mask-paint-node.png` | `test_readme_shots paintMaskNode` |
| `mask-group.png` | `test_readme_shots maskGroup` (inside Inpaint (crop and stitch)) |
| `inpaint-result.png` | not a test: the sample, a real result of the template and their difference side by side, from a `fugue run` on the 3090 (ImageMagick) |
| `header.webp` (and `header.webm`, not referenced) | not a test: `scripts/make-header.sh` (runs `test_canvas_run savesHeaderFrames`: the text-to-image template's real window, nodes taken away one by one, then the finished run with the fake provider's picture; ImageMagick and ffmpeg lay the frames next to the brand wordmark) |
| `menubar-out.png`, `menubar-handle-hover.png`, `menubar-in.png`, `menubar-in-menu.png` | `test_chrome_window picturesOfTheBarOutAndIn` (top-left crops for reading, not committed) |

The graph shots are trimmed to the nodes in the test (`tests/readme_shot.h`). The results come
from the fake provider, which hands back the picture the z-image-turbo template ships as its
preview (made with Fugue from the same prompt). Re-make the pictures after a change to the look,
and read each PNG before committing: no personal paths, no error banner, nothing cut off.

## Animated clips

The clips (`docs/images/tour-*.avif`) are tours of the real window, recorded by the
[omarchy-plugin-devkit](https://github.com/bmaltais/omarchy-plugin-devkit) (the `scripts/devkit`
submodule, `git submodule update --init`). Fugue runs in the devkit's **headless sway backend**: no
window, monitor, focus or seat on your desktop, so your pointer and keyboard stay yours. Do not
use the devkit's `pointer`, `DEVKIT_BACKEND=hyprland`, `DEV_WINDOW` or `DEV_WATCH` for this: those
use a window of your compositor and can move your real pointer.

```sh
export DEVKIT_BACKEND=headless                   # the default for an app; says it twice
nice bin/build                                   # or FUGUE_BIN=/path/to/fugue (default: build/fugue)
scripts/devkit/bin/dev status                    # "down" or "up headless ..." before you start
scripts/devkit/bin/tour tours/wire.sh            # records into /tmp/tour-wire.avif
scripts/devkit/bin/sheet /tmp/tour-wire.avif     # a contact sheet to look at (then Read the PNG)
scripts/devkit/bin/tour tours/wire.sh --install  # copies it to docs/images/
```

| Clip | Tour | Shows |
| --- | --- | --- |
| `tour-wire.avif` | `tours/wire.sh` | node search (Tab), add Number and Preview, drag a link between their ports (a crop of the canvas) |
| `tour-run-template.avif` | `tours/run-template.sh` | File > Templates…, a template, Run: with stand-ins (below) the run finishes in seconds and the picture is the template's own preview; `TOUR_REAL=1` makes it a real generation with the machine's models |
| `tour-group.avif` | `tours/group.sh` | open a template (stand-ins, below), rubber-band a block of nodes, Node > Group > Make group (the sandbox's settings use the standard navigation so a left-drag selects) |

**No GPU, no models, no provider: stand-ins.** By default the two template tours need none (`tour_stand_in` in `tours/lib.sh`):
the sandbox gets a `providers.json` with one local helper, `FUGUE_HELPER` is `tours/stand_in_helper.py` (the tests' `fake_fugue_helper`,
which answers every job at once, with the picture it writes swapped for the template's `preview.webp`), and `tours/stand_in_models.py`
writes a few bytes for each model the template names and tells Fugue's hash memo they have the right hash, so the template counts
as ready. Build the helper with `nice bin/build fugue fake_fugue_helper` (it is looked for beside `FUGUE_BIN`, or set
`FAKE_HELPER_BIN`). `TOUR_REAL=1` skips all of it: the first ready template, a real helper and the models in the settings' folders
(a run of minutes). The run tour is finished when a new picture is on a node (the run pill stays as "Done in 0:12").

### Driving the window

The same hidden session can be kept open and driven a step at a time, to check a change as a person would use it. Software
drawing only: for the GPU's look use `bin/look-shot`. A worktree needs `git submodule update --init scripts/devkit`.

```sh
export FUGUE_BIN=$PWD/build/fugue                # or another checkout's
DEV_SIZE=1280x800 scripts/devkit/bin/dev up      # ends itself after DEV_TTL seconds (1800)
scripts/devkit/bin/dev find 'menuTitle-*'        # visible items by objectName: name x y width height
scripts/devkit/bin/dev press menuItem-node.tidy  # click it by name (rpress: right button)
scripts/devkit/bin/dev chord ctrl+a              # dev key has no modifiers
scripts/devkit/bin/dev drag 'node-A/outputDot-value' 'node-B/inputDot-value'
scripts/devkit/bin/dev drag 300,300 500,420      # or points: a mask stroke, a rubber band
scripts/devkit/bin/dev gone runPillBox 60        # wait until nothing matches
scripts/devkit/bin/dev shot out.png; scripts/devkit/bin/dev errors; scripts/devkit/bin/dev down
```

`find`, `press`, `rpress`, `gone`, `chord` and `drag` are `devkit.conf`'s; the rest (`click`, `type`, `key`, `scroll`, `move`,
`status`, `reload`) are the devkit's. Each exits 1 and names the target when it is not there. One session per worktree: each
checkout drives its own app, sandbox home and probe, and every command acts on the session of the worktree it is run in
(`DEV_SESSION=NAME` for a second one from the same worktree; every command of it needs the same name).

`dev find` also lists the items of the program's other windows (the Settings window popped out of its sheet, #942; the PhotoCraft panel;
the Model library), after the main window's, each in its own window's coordinates. `dev press`, `rpress` and `drag` add where that window
sits in the session (the devkit's `app_window_origin`, from the compositor's tree), so a centred window that does not fill the screen is hit
where it is. They take the first window of Fugue unless `FUGUE_DEV_WINDOW`, a regular expression on the title, names another:
`FUGUE_DEV_WINDOW='^Fugue PhotoCraft$' scripts/devkit/bin/dev press photoCraftMore` (`^Fugue Settings$`, `^Fugue Model library$`).
`fugue photocraft` opens the panel alone, so there it is the first window. A point `X,Y` given to `drag` is on the screen, as before.

### How a tour finds its targets

No tour clicks a fixed pixel. `tours/lib.sh` (sourced by each tour) asks the window where an item is, by `objectName`, the
way the shot tests find items:

- **The probe** (`src/tour_probe.cpp`, the one app-side hook): when `FUGUE_TOUR_PROBE` names a folder (the tours set it in
  `tour_prepare`; it is unset otherwise, so the app does nothing), a 150 ms timer answers the queries in `<folder>/ask` in
  `<folder>/reply`: per query, each visible item with that objectName and its rectangle in window coordinates. A query is
  names joined by `/` (searched below one another) and `*` is a wildcard. It reads the item tree only and writes nothing
  but the reply file.
- `probe_wait`, `click_on QUERY` and `menu_command COMMAND` use it. `click_on` waits for the item to stop moving (dialogs
  slide in), then clicks its middle. `menu_command` opens the menu titles (`menuTitle-N`, a view's own `...MenuTitle-View`)
  until one holds `menuItem-<command>`, so a reordered bar still works; the devkit has no key chords. A target that never
  shows fails the tour at once, naming it.
- The templates dialog is searched by the template's id (the search matches ids), checked to leave one card, and opened with
  Return (a click on the card lets its release land on what the closing dialog uncovers).
- Ready check (with `TOUR_REAL=1`; otherwise the first choice the app lists): `run-template.sh` and `group.sh` pick the first of `TOUR_TEMPLATE_CHOICES` whose models `fugue template list`
  says are all here (or the one in `TOUR_TEMPLATE=<id>`), before anything is recorded. When none is, they stop with the missing
  model names, so a tour never films a "Get ready" sheet (and never presses Install). `group.sh` also needs the ids of the
  nodes to select, a table at its top. On a machine whose models are all present the first choice is Klein 4B; on one with
  neither Klein it is Image Upscale (Real-ESRGAN), which needs no download.
- The run waits for the run pill (`runPillBox`) to appear and go, and fails if it stays (an error). A worktree has no
  `build-helper-<backend>/`, so `tour_find_helper` points `FUGUE_HELPER` at the main checkout's, read in place.
- Pointer moves that cannot be found by name stay: the rubber band's corners come from the nodes' rectangles, and `wire.sh`'s
  two clicks on the empty canvas (where the nodes go) are inside its crop.

`devkit.conf` sets the sandbox: Fugue gets an empty home with a copy of your settings file (so
the models are found in place, never written), and the recorder fails the run if your real
`~/.config/fugue`, `~/.local/share/fugue` or `~/Documents` change. Fugue draws with software GL
there, so a tour waits generously; a run takes 1 to 4 minutes. Left-drag and Tab work; menus are clicked. Look at each
contact sheet before committing: no personal paths, no error banner, no blank frame.
