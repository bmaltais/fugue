# The PhotoCraft panel

Fugue's fill, from inside [PhotoCraft](https://github.com/storytold/photocraft) (epic #847). A **compact Fugue window** that runs
the companion program, `fugue-photocraft`, and shows what it says: whether PhotoCraft is there, which picture and selection it has,
whether the models of Generative fill are here, the fill as it goes (with the live preview frame), and the result or the plain
reason there is none. Select an area in PhotoCraft, type what to put there, press Enter: the result comes back as one masked layer
and one undo removes it.

The window follows the Omarchy theme, the language and right-to-left like every Fugue window. The PhotoCraft protocol is not in
it: the companion owns that ([bmaltais/fugue-photocraft](https://github.com/bmaltais/fugue-photocraft), which talks to PhotoCraft's
control channel and calls `fugue canvas act`). The window runs three of its commands and reads their JSON.

## Opening it

- `fugue photocraft` opens the panel alone, in a window of its own. Like `fugue --app` ([spec 12.18](spec.md#1218-an-app-as-its-own-application-398-epic-397)) it keeps no tab session and no recovery copies, does not record its project as the last one, and closing it quits.
- **File > PhotoCraft panel…** (`app.photocraft`) opens it from the full window, a window of its own beside it (a transient child, as Settings is). It is made the first time and kept.

It is 90u wide (360 px at text size 12) and has a **fixed width**: sway and Hyprland float a window of a fixed width with no rule, which is
what a strip kept beside PhotoCraft wants. Its height follows its parts. Its title is the fixed English `Fugue PhotoCraft`, for a window
rule (every window of the program has the app id `fugue`): `windowrule = float, title:^Fugue PhotoCraft$` (Hyprland), `for_window [title="^Fugue PhotoCraft$"] floating enable` (sway).

## The companion

Found each time it is run, so installing it while the window is open is enough:

1. the environment variable `FUGUE_PHOTOCRAFT` (a run's own choice beats a kept one),
2. the setting `photocraft_companion` of `settings.json` (a `preferences` key),
3. `fugue-photocraft` on `PATH`.

Both are a **command line**, split into words as a shell would (quotes, no expansion): `uv run --directory ~/github/fugue-photocraft fugue-photocraft`
works as well as a path. Only the first word is looked up (a leading `~/` is the home folder). A choice of 1 or 2 that names a program that is not there is said as it is
(`FUGUE_PHOTOCRAFT names “/nope”, which is not there.`) and is never replaced by the next one. When nothing is found the window says so in plain words, with what to install
(github.com/bmaltais/fugue-photocraft) and where to name it, and offers nothing else.

Every process the panel starts gets `FUGUE_BIN` set to the program that runs the window (`QCoreApplication::applicationFilePath()`), so the companion uses this Fugue
and not an older one on `PATH`. The environment is otherwise the window's own (`FUGUE_HOME`, `XDG_RUNTIME_DIR` and the rest), which is where the companion keeps its
token and exchange folder.

## What the window shows

Top to bottom:

1. **The status line.** `PhotoCraft 0.23.1 · nook.jpg · selection 200 × 330`, or `· nothing selected`, or `· no picture open` (the picture's name is shown in isolation marks so it stays in place in a right-to-left sentence). When PhotoCraft is not running with Fugue,
   or the companion is missing, a notice says so, and a **Start PhotoCraft** button runs `launch`. The notice's words come from the companion's stable `code`, worded by this window
   (`not_launched`, `not_answering`, `unsupported_version`, `refused`); the companion's `reason` is a second line only for `refused` and `unsupported_version`. A code this version does not know, or none (an older companion), shows the `reason` as it is.
2. **The models.** Whether the models of Generative fill are here, from the same question the Canvas task bar asks (`CanvasActions`, `readinessOfAction`): `The models for Generative fill are here.`, or
   `Generative fill needs 3 models, 8.9 GB. License: Apache-2.0.` (`License not stated.` when no catalog says; the sentence is `CanvasActions::downloadLicense`, which the task bar shows too) with **Get ready**, which is the task bar's own **Download** (`CanvasActions::download`, through the window's download line: the same files, the same
   progress `Downloading …`, the same notice on failure). A broken action (a pack missing) says why. The models are first read when the window is shown.
3. **The prompt, the seed, Generate.** Enter in the prompt generates, **Shift+Enter** is a new line. The seed is **Random** (none is sent: Fugue picks) or **Fixed**: the number is sent as `--seed`, and
   − and + step it by one (held at the ends of the range) as the App view's seed does (`engine/list_map.h`, `steppedSeed`), the dice a new number. **Generate** is disabled while it cannot run, and the reason is shown beside it:
   `Start PhotoCraft first.`, `Open a picture in PhotoCraft.`, `Select an area in PhotoCraft.`, `Get the models first.`, `Describe what to put in the selection.`
4. **While a fill runs:** its state in words (`Sending the picture…`, `Fugue is working · step 2 of 4`, `Placing the layer…`, `Cancelling…`), a progress bar (it fills with `step` of `of`, and sweeps while the companion does not know the count), the newest preview frame as a thumbnail,
   and **Cancel**. The prompt and the seed wait.
5. **The last result:** `Added layer “…” · 6.1 s`, or the failure's reason with **Show file** (the folder the companion kept its result in, when it says `saved_to`), or `Cancelled. The picture is as it was.` It stays until the next fill starts.

A line of the fill that Fugue cannot read is shown as `The companion said something Fugue cannot read.` with the line, and the fill goes on.

**Placement.** The panel floats centred; move it beside PhotoCraft's picture yourself, because on Wayland an application cannot place its own window.

## Keys

Enter generates (in the prompt); Shift+Enter is a new line. **Escape cancels a fill that is going and otherwise does nothing: it never closes the window.** Ctrl+W closes it, Ctrl+Q quits. The main window's shortcuts are not
active in it (a transient child would otherwise get them: `ModalGuard`, the property `ownKeys`). Tab walks the prompt, the seed's parts and Generate in reading order.

## How it works

`PhotoCraftPanel` (`src/photocraft/photocraft_panel.h`, `App.photoCraft` in QML) owns one process per command and one value, a `photocraft::State`
(`photocraft_state.h`), that changes only through `transition()`, a table of which event moves which phase to which:

| Phase | Meaning | Takes |
| --- | --- | --- |
| Checking | the first status has not come | Status, StatusFailed, NoCompanion |
| Unavailable | no companion, or its status could not be read | Status, StatusFailed, NoCompanion |
| NotRunning | PhotoCraft is not running with the control channel on | Status, StatusFailed, NoCompanion, **Launch** |
| Starting | `launch` is running, then PhotoCraft is coming up | Status, StatusFailed, NoCompanion, Launched, **LaunchFailed** |
| NoDocument | PhotoCraft runs, no picture is open | Status, StatusFailed, NoCompanion |
| NoSelection | a picture is open, nothing is selected | Status, StatusFailed, NoCompanion |
| Ready | a selection: Generate may go | Status, StatusFailed, NoCompanion, **FillStart** |
| Running | a fill is going | FillStep, FillProgress, FillBadLine, **FillEnd**, CancelAsked |
| Finished | the fill ended (done, failed or cancelled) | Status, StatusFailed, NoCompanion |

An event a phase does not take changes nothing (a status that was already on its way when Generate was pressed, a second ending line). The last result is kept through the phases that follow a fill, until the next one starts.
Checking and Starting are the two phases beyond the ones the design named: the window must not show Start PhotoCraft before the first answer, and must not offer it again while `launch` runs.

- **`status --json`** (`{connected, version, document, selection, reason, code}` (`code` is `null`, or `not_launched`, `not_answering`, `unsupported_version`, `no_document`, `no_selection`, `refused`), under 300 ms) is asked once a second, only while the window is shown and no fill or launch is going, and never two at once (a poll that finds one still running waits); one that does not answer in 5 seconds is ended and said. It is asked once more as soon as a fill ends.
- **`launch --json`** (`{pid, port}`, or `{error}` with a non-zero exit): Start PhotoCraft. PhotoCraft may take a while to open its control channel after `launch` has answered, so it is Starting until a status says connected, for up to 20 seconds, and then NotRunning with the reason.
- **`fill --prompt TEXT [--seed N] --json`**: JSON lines on stdout. `state` events, `progress` events (`step`, `of`, `preview`; `of` is the companion's estimate of the frame count and may be null, so `step k of n` is said only with `n`), and one of `done`, `failed` or `cancelled`. An exit with no ending line is a failure, in the last line of the companion's stderr. An `event` this version does not know is ignored.
  **Each preview frame is read as its line arrives** and kept in memory (a scaled copy in a private temporary folder), because the companion deletes its preview files when the fill ends; a missing file is no preview, never an error.
- **Cancel** sends SIGINT to the companion's **process group** (the fill is started in its own), as Ctrl+C does, so a wrapper such as `uv run` passes it on; one that has not ended 10 seconds later is killed. Closing the window with a fill going cancels it the same way.

Parsing the companion's JSON is a boundary (`photocraft_json.h`): a wrong type, a line that is no JSON or a missing key is a reason in words, never a crash and never a guess.

## Tests

`tests/photocraft/test_photocraft_panel.cpp`: the table (every phase against every event), the JSON, the companion found, and the processes against a fake companion (`tests/photocraft/fake_companion.sh`, a shell script: a scene written as files, the calls read back from a log).
`test_photocraft_window.cpp`: one offscreen window test that the pieces show in each state, Enter and Shift+Enter, Escape, Get ready and right to left. To drive the panel by hand against the fake: `FAKE_PC_DIR=<a folder> FUGUE_PHOTOCRAFT=tests/photocraft/fake_companion.sh fugue photocraft`.
