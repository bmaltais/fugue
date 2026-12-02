# The PhotoCraft panel

Fugue's actions, from inside [PhotoCraft](https://github.com/storytold/photocraft) (epic #847): Fill, Remove, Expand, Upscale and Cut out. A **compact Fugue window** that runs
the companion program, `fugue-photocraft`, and shows what it says: whether PhotoCraft is there, which picture and selection it has,
which action is chosen and whether its models are here, the run as it goes (with the live preview frame), and the result or the plain
reason there is none. Select an area in PhotoCraft, type what to put there, press Enter: a Fill comes back as one masked layer
and one undo removes it. The other actions are one press away in the picker at the top.

The window follows the Omarchy theme, the language and right-to-left like every Fugue window. The PhotoCraft protocol is not in
it: the companion owns that ([bmaltais/fugue-photocraft](https://github.com/bmaltais/fugue-photocraft), which talks to PhotoCraft's
control channel and calls `fugue canvas act`). The window runs four of its commands and reads their JSON.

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
3. `fugue-photocraft` on `PATH`,
4. **the companion Fugue ships**, so nothing needs installing by hand: the package `fugue_photocraft` of
   [bmaltais/fugue-photocraft](https://github.com/bmaltais/fugue-photocraft) (the `photocraft` submodule, pinned by each release; Python standard library only, Apache-2.0)
   is installed to `share/fugue/photocraft/fugue_photocraft/` with its `LICENSE` and `NOTICE` beside it (`/usr/share` for a package, inside the AppImage; a build
   folder links the submodule's `src` as `photocraft/src`, as it links `templates`). It is found beside the running binary as the bundled templates are
   (`bundledCompanionFolder()`) and run by `python3` of `PATH` as `python3 -I -m fugue_photocraft` (the folder is put on the module path from inside, because
   `-I` ignores `PYTHONPATH`; no launcher is installed, Fugue starts it itself).
   It needs **Python 3.10 or newer**. When `python3` is missing, does not run or is older, the window says so in one plain line (`The PhotoCraft companion needs
   Python 3.10 or newer, and python3 here is 3.9.`) and, under it, what to do. The version is asked once for each `python3` file as it was last changed.
   Any companion of 1 to 3 beats it, so an installed or newer one is always used.

Both are a **command line**, split into words as a shell would (quotes, no expansion): `uv run --directory ~/github/fugue-photocraft fugue-photocraft`
works as well as a path. Only the first word is looked up (a leading `~/` is the home folder). A choice of 1 or 2 that names a program that is not there is said as it is
(`FUGUE_PHOTOCRAFT names “/nope”, which is not there.`) and is never replaced by the next one. When nothing is found the window says so in plain words, with what to install
(github.com/bmaltais/fugue-photocraft) and where to name it, and offers nothing else.

Every process the panel starts gets `FUGUE_BIN` set to the program that runs the window (`QCoreApplication::applicationFilePath()`), so the companion uses this Fugue
and not an older one on `PATH`. The environment is otherwise the window's own (`FUGUE_HOME`, `XDG_RUNTIME_DIR` and the rest), which is where the companion keeps its
token and exchange folder.

## What the window shows

The look is the Canvas task bar's ([ui-ergonomics.md](ui-ergonomics.md), the 2026-12-02 layout review): 1u between rows of a chunk, 3u between chunks (the head: status, picker, models; the form; Generate; the run; the result), the Canvas view's tone for the choosers, and nothing said when there is nothing to say. While PhotoCraft cannot be reached (Checking, NotRunning, Starting, Unavailable) the window is that one notice and **Start PhotoCraft**; the picker and the form come when PhotoCraft answers. Top to bottom:

1. **The status line.** `PhotoCraft 0.23.1 · nook.jpg · selection 200 × 330`, or `· nothing selected`, or `· no picture open` (the picture's name is shown in isolation marks so it stays in place in a right-to-left sentence). When PhotoCraft is not running with Fugue,
   or the companion is missing, a notice says so, and a **Start PhotoCraft** button runs `launch`. The notice's words come from the companion's stable `code`, worded by this window
   (`not_launched`, `not_answering`, `unsupported_version`, `refused`, `agent_link_off`: PhotoCraft runs but does not let agents in, `PhotoCraft does not let Fugue in yet.`); the companion's `reason` is a second line only for `refused`, `unsupported_version` and `agent_link_off` (it carries the menu path that lets agents in). A code this version does not know, or none (an older companion), shows the `reason` as it is.
2. **The action picker.** One press chooses what to do: **Generative fill**, **Remove**, **Expand**, **Upscale**, **Remove background**, as the companion's list offers them. It is the Settings window's own choice control (`settings/Choices.qml`: four short texts or fewer a segmented chooser, five or more raised chips that wrap; here with `markCurrent`, a check before the chosen chip, because the tone alone is about 1.1:1 against the other chips), so every action is in sight and a switch is one press (a menu would be two) and the strip stays as it is (five names are one or two rows of chips). A companion that offers one action shows no picker. The chosen action is kept across opens (`photocraft.json` in the state folder). When the list cannot be read, or has no action Fugue has words for, a notice says so with **Try again**, and there is no form.
3. **The models, only when there is something to do.** Whether the models of the chosen action are here, from the same question the Canvas task bar asks for its Fugue action (`CanvasActions`, `readinessOfAction`). When they are here nothing is shown (the task bar says nothing then either; the model's `modelsText` still reads `The models for Generative fill are here.`). Otherwise
   `Generative fill needs 3 models, 8.9 GB. License: Apache-2.0.` (`License not stated.` when no catalog says; the sentence is `CanvasActions::downloadLicense`, which the task bar shows too) with **Get ready**, which is the task bar's own **Download** (`CanvasActions::download`, through the window's download line: the same files, the same
   progress `Downloading …`, the same notice on failure). A broken action says why; a pack it needs and lacks says `Needs the Remove background pack. Install it in Settings > Packs.` (the **Install…** of the task bar needs the full window's Settings, which this window has not: it is not offered here). The models are first read when the window is shown, and again when another action is chosen.
4. **The form, from the chosen action's row.** The prompt shows only when the row's `prompt` is not `none`, and is needed only when it is `required` (Enter in it generates, **Shift+Enter** is a new line); its words (`What to put in the selection`, `Describe it (optional)`) are the field's placeholder, as the task bar's, and it is two lines tall until the text needs more. Each of the row's inputs is a segmented chooser worded by Fugue, its label at the left of it (all labels as wide as the widest, so the choosers line up) (`Grow the canvas on` Left, Right, Top, Bottom; `Grow by` 25%, 50%; `Scale` 2×, 4×; Upscale's `Method` Fast or Best detail picks the Fugue action, `upscale` or `upscale-best-detail`, whose models the line above shows, and the scales it offers: 2×, 3× for Best detail); the choice of each is kept while the window is open, and the companion's default is what stands first. The seed shows only when the row takes one, as one row, `Seed` and **Random** (none is sent: Fugue picks) or **Fixed**; Fixed adds the number under it, sent as `--seed`, and
   − and + step it by one (held at the ends of the range) as the App view's seed does (`engine/list_map.h`, `steppedSeed`), the dice a new number. **Generate** (the task bar's word for every action) is disabled while it cannot run, and the reason is shown beside it:
   `Start PhotoCraft first.`, `Open a picture in PhotoCraft.`, `Select an area in PhotoCraft.` (only for an action whose `selection` is `required`; with `optional` or `none` a picture is enough), `Get the models first.`, `Describe what to put in the selection.`
5. **While an action runs:** its state in words (`Sending the picture…`, `Fugue is working · step 2 of 4`, `Placing the result…`, `Cancelling…`), a progress bar (it fills with `step` of `of`, and sweeps while the companion does not know the count), the newest preview frame as a thumbnail,
   and **Cancel**. The picker, the prompt, the inputs and the seed wait.
6. **The last result**, by how the action answers (`result`) and what was asked: `Added layer “…” · 6.1 s` (a layer), `Opened “…” in PhotoCraft · 12.3 s` (another picture), `Expanded right by 25% · 8.0 s` (a grown canvas); or the failure's reason with **Show file** (the folder the companion kept its result in, when it says `saved_to`), or `Cancelled. The picture is as it was.` It stays until the next run starts.

A line of the run that Fugue cannot read is shown as `The companion said something Fugue cannot read.` with the line, and the run goes on.

**Fugue's words, not the companion's.** The companion only names things. Each known action, input and choice has Fugue's own translated words in `photocraft_actions.cpp` (the task bar's labels where it has them); a name Fugue has no words for is left out: an action is not shown, an input is not shown and not sent (the companion uses its own default), a choice is not offered. A row whose `selection`, `prompt` or `result` has a value this version has no meaning for is left out as well, so a newer companion may offer more without a half-worded form.

**Placement.** The panel floats centred; move it beside PhotoCraft's picture yourself, because on Wayland an application cannot place its own window.

## Keys

Enter generates (in the prompt); Shift+Enter is a new line. **Escape cancels a run that is going and otherwise does nothing: it never closes the window.** Ctrl+W closes it, Ctrl+Q quits. The main window's shortcuts are not
active in it (a transient child would otherwise get them: `ModalGuard`, the property `ownKeys`). Tab walks the prompt, the seed's parts and Generate in reading order.

## How it works

`PhotoCraftPanel` (`src/photocraft/photocraft_panel.h`, `App.photoCraft` in QML) owns one process per command and one value, a `photocraft::State`
(`photocraft_state.h`), that changes only through `transition()`, a table of which event moves which phase to which:

| Phase | Meaning | Takes |
| --- | --- | --- |
| Checking | the first status has not come | Status, StatusFailed, NoCompanion, ActionChanged |
| Unavailable | no companion, or its status could not be read | Status, StatusFailed, NoCompanion, ActionChanged |
| NotRunning | PhotoCraft is not running with the control channel on | Status, StatusFailed, NoCompanion, ActionChanged, **Launch** |
| Starting | `launch` is running, then PhotoCraft is coming up | Status, StatusFailed, NoCompanion, ActionChanged, Launched, **LaunchFailed** |
| NoDocument | PhotoCraft runs, no picture is open | Status, StatusFailed, NoCompanion, ActionChanged |
| NoSelection | a picture is open, nothing is selected, and the chosen action needs a selection | Status, StatusFailed, NoCompanion, ActionChanged |
| Ready | Generate may go: a selection, or an action that needs none | Status, StatusFailed, NoCompanion, ActionChanged, **FillStart** |
| Running | an action is going | FillStep, FillProgress, FillBadLine, **FillEnd**, CancelAsked |
| Finished | the run ended (done, failed or cancelled) | Status, StatusFailed, NoCompanion, ActionChanged |

What a selection means is part of the state: `State::need` (None, Optional or Required: the chosen row's `selection`) is set by **ActionChanged**, and the one function `phaseOfStatus(status, need)` turns a status into NoSelection or Ready, so the same status is `NoSelection` for Fill and `Ready` for Cut out and no condition sits anywhere else. ActionChanged in NoDocument, NoSelection and Ready reads the last status again with the new rule (no new status is needed); in the other phases it only keeps the rule for the next status; in Running it is not taken (the picker waits). **FillStart** carries the `Request` (the action, how it answers, the choice of each input), which the result keeps.

An event a phase does not take changes nothing (a status that was already on its way when Generate was pressed, a second ending line). The last result is kept through the phases that follow a fill, until the next one starts.
Checking and Starting are the two phases beyond the ones the design named: the window must not show Start PhotoCraft before the first answer, and must not offer it again while `launch` runs.

- **`status --json`** (`{connected, version, document, selection, reason, code}` (`code` is `null`, or `not_launched`, `not_answering`, `unsupported_version`, `no_document`, `no_selection`, `refused`), under 300 ms) is asked once a second, only while the window is shown and no fill or launch is going, and never two at once (a poll that finds one still running waits); one that does not answer in 5 seconds is ended and said. It is asked once more as soon as a fill ends.
- **`launch --json`** (`{pid, port}`, or `{error}` with a non-zero exit): Start PhotoCraft. PhotoCraft may take a while to open its control channel after `launch` has answered, so it is Starting until a status says connected, for up to 20 seconds, and then NotRunning with the reason.
- **`actions --json`** (a list of rows `{name, fugue_action, selection, prompt, seed, inputs: [{name, choices, default}], result}`; `selection` and `prompt` are `required`, `optional` or `none`, `result` is `layer`, `grow` or `document`): asked once for each companion, before its first status (the form is built from it), and again when the companion changes (its command line), on **Try again**, never in a loop on a list that fails; one that does not answer in 10 seconds is ended and said. It is a table that the window is built from (`photocraft_actions.h`, `shownActions`): a row is shown when Fugue has words for its name, and a bad list (not JSON, not a list, a row with a wrong type or a missing key) is shown as an error with Try again, never a crash and never a guess.
- **`run NAME [--prompt TEXT] [--seed N] [--input k=v]... --json`** (`fill` is `run fill`; the panel always sends `run`): the prompt only when the row takes one and there is some, the seed only when the row takes one and it is Fixed, an `--input` for each input the form shows, in the row's order (`--input side=right --input amount=25%`). JSON lines on stdout. `state` events, `progress` events (`step`, `of`, `preview`; `of` is the companion's estimate of the frame count and may be null, so `step k of n` is said only with `n`), and one of `done` (`layer` and `document`, a name or null, and `seconds`), `failed` or `cancelled`. A refusal arrives as `failed` in plain words. An exit with no ending line is a failure, in the last line of the companion's stderr. An `event` this version does not know is ignored.
  **Each preview frame is read as its line arrives** and kept in memory (a scaled copy in a private temporary folder), because the companion deletes its preview files when the fill ends; a missing file is no preview, never an error.
- **Cancel** sends SIGINT to the companion's **process group** (the fill is started in its own), as Ctrl+C does, so a wrapper such as `uv run` passes it on; one that has not ended 10 seconds later is killed. Closing the window with a fill going cancels it the same way.

Parsing the companion's JSON is a boundary (`photocraft_json.h`): a wrong type, a line that is no JSON or a missing key is a reason in words, never a crash and never a guess.

## Tests

`tests/photocraft/test_photocraft_panel.cpp`: the table (every phase against every event, and the selection rule), the JSON (the list of actions too), Fugue's words for them, the companion found, and the processes against a fake companion (`tests/photocraft/fake_companion.sh`, a shell script: a scene written as files, the calls read back from a log).
`test_photocraft_window.cpp`: offscreen window tests that the pieces show in each state, Enter and Shift+Enter, Escape, Get ready, a list that cannot be read, right to left, and that the form follows each action (the prompt, the seed, a chooser for each input, whether a selection is needed). To drive the panel by hand against the fake: `FAKE_PC_DIR=<a folder> FUGUE_PHOTOCRAFT=tests/photocraft/fake_companion.sh fugue photocraft`.
