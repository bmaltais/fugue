---
name: fugue
description: >
  Build, validate, run and inspect Fugue workflows (node graphs for local AI image, video,
  audio and text generation) and write Fugue nodes, all through the `fugue` command line with
  no window. Use when the user asks for a Fugue workflow or `.fugue` file, to run or debug one,
  to see what nodes Fugue has, to fetch a run's results, or to make a Fugue node or pack.
  Triggers: fugue, .fugue, workflow graph, node pack, fugue run, fugue validate.
---

# Fugue

Fugue is a node-based app for local AI. A workflow is one JSON file (`.fugue`); the `fugue`
command reads, checks and runs it with no display. Add `--json` to any command: stdout is then
exactly one object, `{"ok": true, "data": ...}` or `{"ok": false, "errors": [...]}`. Exit code 0 is
success, 1 any failure. Read an error's `message`, `valid` (the full list of options) and `hint`
before guessing a fix.

## The loop

1. Discover node types: `fugue node list` (`--type <port type>` filters), then
   `fugue node describe <type id>` for the exact manifest: inputs with type, default, range,
   choices, outputs, and whether it is a sink. Never guess an input name or a type; describe it.
2. Write the `.fugue` file (format below), or start from `fugue workflow new <file>` or
   `fugue template list` and `fugue workflow new <file> --template <id>`. To redraw part of a
   picture start from `inpaint-region` (a painted mask file in `inputs/`, white is redrawn), and
   to extend one from `outpaint`, and to fill a region of a canvas (`fugue canvas new`, then the canvas id and rectangle in Canvas Region; the window picks the id from the root's canvases, File > New canvas… (Ctrl+Alt+N) or the picker's, the Canvas view's and History's New canvas… opens a Photoshop-style dialog (name, preset or size, background, or the clipboard's picture, or a file; File > Paste as new canvas makes one from the clipboard at once), a canvas belongs to the Default or project it was made in, and its Pick region… entry drags the rectangle out on the canvas) from `generative-fill`, which lands the result on the head as a layer, with no candidate to review (File > Canvas… in the window, or a Canvas area beside the Graph from View > Areas, shows the canvas, follows a run's layer onto the head with a "Layer … added" notice and Undo, has a History panel of the changes in words (no revision hashes in the window; `fugue canvas log` has them), follows the only Canvas Region of the canvas by itself (a drag with none offers Add a Canvas Region node), makes a canvas with New canvas… or Import picture…, sets the selected Canvas Region to read the revision shown, and has a Layers panel: eye, Alt+click solo, opacity, blend, rename, reorder, duplicate, delete, layer mask on/off, undo and redo, each change one revision of the head; a tool strip at the left with Photoshop's keys: Hand H, Zoom Z, Rectangle region M or R, Mask brush B, eraser E, X swaps, Quick Mask Q; Add mask (Ctrl+Shift+M) and the brush paint a layer mask, one revision per group of strokes; Quick Mask paints a selection that Use selection writes into Canvas Region's `selection` input; Select > Modify (Border, Smooth, Expand, Contract, Feather: one pixel amount each) and Select > Transform selection… (scale %, rotate, move) change the painted selection, or a rectangle painted into it first, one undo step each, window only); View > Rulers Ctrl+R, Grid Ctrl+', Guides Ctrl+; and Snap to guides and grid Shift+Ctrl+; show rulers in canvas pixels, a grid (spacing field in the options bar) and guides pulled from a ruler and dragged back to delete; guides and the grid spacing are kept per canvas in `guides.json` in the canvas's folder, not a revision, and the region frame snaps to them; Edit > Paste as new layer (Ctrl+V while the Canvas view is the one in use; the Graph's Ctrl+V still pastes nodes), Canvas > Place picture… and a picture file dropped on the view put a picture on the canvas as a new layer ("Pasted 1", one undo step) that keeps its original pixels; Layer > Transform flips and turns the current layer by quarter turns (a transform is drawn again from the original, with its layer mask, one undo step, Lanczos by default); the Move tool (V) drags the current layer and Edit > Free transform (Ctrl+T) opens a box with eight handles, a turn outside a corner (Shift: proportions and 15° steps, Alt: from the center), X, Y, W, H and Angle in the options bar, Enter to keep it as one revision and Escape to leave it, snapping to the view's guides and grid (window only); docs/masking.md has the rest.
3. `fugue validate <file> --json`. Nothing runs. Fix every error it names, then re-validate.
   `fugue workflow describe <file>` summarizes nodes, links and sinks.
4. `fugue run <file> --wait` streams events (JSON lines) and ends with `run.done`; without `--wait`
   it prints a run id and returns. With `--json` a text model's answer comes as `node.text` events while it is written: add each `text` (or start
   again with it when `reset` is true), `stage` (`thinking`, `writing`) means nothing to show yet; a model's first answer is only shown at its end. The answer itself is `node.done`'s `outputs.text`:
   take it from there (`fugue run f.fugue --wait --json | jq -ac 'select(.event=="node.done" and .node=="write").outputs.text'`; `-a` keeps control characters as escapes, `-r` would
   send a model's to your terminal). Without `--json` the words go to stderr. `--set <node>.<input>=<value>` overrides one value for that run.
   `--to <node>` runs only up to a node.
   `--sweep <node>.<input>=v1,v2` (once or twice, with `--to <node>` and `--wait`) runs the workflow once per value and prints the path of one labelled sheet of the pictures; a cell that fails is a blank tile.
5. `fugue runs result <run-id> --json` gives each sink's values and output file paths. Use
   `fugue runs status <run-id>` for per-node state and `fugue runs events <run-id>` to replay events;
   `fugue runs list` shows recent runs; `fugue runs cancel <run-id>` stops one.

A run executes the sinks (Save, Preview) and what they need; a node no sink depends on is skipped
(`not_part_of_output`).

## The workflow file

```json fugue-example
{
  "fugue": 1,
  "graph": {
    "nodes": {
      "subject": {"type": "fugue/text", "version": "1.0.0", "inputs": {"text": "a lighthouse"}},
      "prompt": {"type": "fugue/text-concat", "version": "1.0.0",
                 "inputs": {"a": {"from": "subject.text"}, "b": "oil painting", "separator": ", "}},
      "show": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "prompt.text"}}}
    }
  }
}
```

- `graph.nodes` is an object keyed by node id: lowercase letters, digits, `-` and `_`, starting with
  a letter, at most 32 characters. Choose readable ids. Each node has `type`, `version` (copy it
  from `node describe`) and optional `inputs`; an input left out takes its default.
- An input value is a literal (string, number, boolean), a link `{"from": "<node id>.<output name>"}`,
  `{"auto": "random"}` for a seed input, or an array for a list input. `null` is not a value:
  leave the input out. An object is a link only if it has the key `from`.
- Links must match port types exactly; there are no implicit conversions. A single value feeding a
  list input is wrapped; a list cannot feed a single input.
- Leave `layout` out: the canvas places nodes that have no position. Write the file yourself;
  an open Fugue window picks up changes to it. A person can lay the nodes out by their links with Node > Tidy.
- Optional per node: `mode` (`"bypass"` or `"mute"`), `provider` (pin a provider instance). A workflow-level Run on choice (graph.run_on in the file: local or a provider instance name; absent is automatic) sends the helper-run stage nodes to that host.
- A model input left unset means any ready model of that type. Run `fugue model list` to see what
  is on disk, and `fugue model get <file|template id>` to download the models a workflow names.

## What needs a person

An agent cannot do these. They fail with `needs_confirmation` when there is no terminal, and no flag
answers for the human: `fugue pack add|update|remove|trust`, `fugue template prepare <id>` and `fugue workflow prepare <file>` (they list everything a template or workflow needs and ask once), `fugue pair <ssh-host>` (it changes another machine), running a pack's setup, adding a
provider or key, starting or stopping a model server. A run that reaches an untrusted pack fails
with `pack_untrusted`. If a workflow needs a pack or a model server, say what to install or start
and ask the user to do it; do not work around it. Fugue reads anywhere under the home folder and
writes only under the current directory, the output folder and `~/Documents/Fugue`; other paths
fail with `permission_denied`.

## Commands

| Command | Does |
| --- | --- |
| `fugue run <file>` | Start a run (`--wait`, `--first`, `--to`, `--provider`, `--on <name|local|auto>` (where the stage nodes a helper runs go: a paired host or RunPod instance, this computer, or automatic; a host that is down refuses the run, no fallback; a host that lacks models refuses with the list, and `--fetch-missing` has it download the ones with a known source first, and `--upload-missing` sends the ones with no known source from this computer (opt-in: the files leave this machine; a RunPod pod without a network volume does not keep them); a file the host has by the model's name and exact size but has not hashed is used at once and hashed in the background, and one of the name and another size refuses until `--use-host-files` says to use it), `--set`, `--sweep <node>.<input>=v1,v2` (one or two axes; needs `--to` and `--wait`; one sheet of pictures), `--continue-pauses` (a Pause or Choose Images with no stored answer fails the run with `needs_person`, since a command line has no person to ask; this passes every pause through and Choose Images passes every picture), `--allow-remote <instance>` for this run only when a node would send pictures or prompts to a service off this machine; a missing model whose same weights are on disk is swapped for that file, for this run only, saying so on stderr, unless the setting "When a model is missing but the same model is on disk" is Ask me (the settings key is use_on_disk, with the values use or ask): `--use-on-disk` forces it and `--no-use-on-disk` opts out; `validate` and `app run` take both) |
| `fugue validate <file>` | Compile and report errors and warnings; runs nothing. Also the GPU memory the run would hold at its peak per place, and whether it fits (`GPU memory: about 18.5 GB of 24 GB on This computer (19.9 GB free): fits`; the --json reply has it as gpu_memory), and how long the run would take from the runs before it (`Run time: about 40 s`, `at least 40 s` when a node has not run before, `nothing to run: every node is cached`; none when no node that would run has run; the --json reply has it as run_time) |
| `fugue compile <file>` | Print the compiled graph |
| `fugue workflow new <file>` | Write an empty workflow, or a template's (`--template <id>`) |
| `fugue workflow describe <file>` | Nodes, links, sinks, what is missing |
| `fugue workflow export <file>` | Package to share (`--share`, `--out`, `--no-prompts`, `--no-layout`) |
| `fugue runs list` | Recent and queued runs |
| `fugue runs status <run-id>` | State and per-node progress |
| `fugue runs events <run-id>` | The event stream (`--follow` to keep reading) |
| `fugue runs result <run-id>` | Sink values and file paths |
| `fugue runs cancel <run-id>` | Cancel a run |
| `fugue node list` | Installed node types (`--type`) |
| `fugue node describe <type id>` | Full manifests; `<id>@<major>` picks a major |
| `fugue node new <name>` | Scaffold a pack with a node (`--id`) |
| `fugue node test <path>` | Run a node's tests |
| `fugue pack list` | Installed packs, each with its `origin` (`own`, or `inherited from Default` in a project that inherits `packs`: read-only, trusted as the Default trusted that exact version, remove/update/trust refused with a message naming the Default). An inherited pack runs from the Default's folder, so what it writes there lands in the Default's folders; the list warns |
| `fugue pack add <folder or git-url>` | Install a pack (a person confirms; `--ref`) |
| `fugue pack update [id]` | Update packs (a person confirms; `--ref`) |
| `fugue pack remove <id>` | Remove a pack (a person confirms) |
| `fugue pack trust <id>` | Trust a pack (a person confirms) |
| `fugue pack info <id>` | What a pack may do, in plain lines, and whether it runs in the sandbox (`sandboxed`, `community`, `needs`) |
| `fugue pack sandbox-off <id>`, `fugue pack sandbox-on <id>` | Run a trusted pack version without its sandbox (a person confirms; never for a community pack), or back in it. `fugue node test --no-sandbox` runs a node under test as you |
| `fugue pack secret list [<pack>]`, `set <pack> <name> [--origin <https://host>]` (value on stdin), `clear <pack> <name>` | The keys a pack declares: names and set or not, never values |
| `fugue pair <ssh-host> [--port <n>] [--models <dir>[:<dir>...]] [--from-release] [--from-main] [--build] [--dirty] [--listen <address>] [--key-file <path>] [--name <name>]`, `fugue pair <ssh-host> --remove [--forget-key]` | Set a paired host's helper up (or upgrade, or remove it) over ssh: installs it (a release asset, or the rolling helper-main build with `--from-main`, checked against the release's SHA256SUMS after Fugue verifies its signature (`release_unverified` when it does not; `host_busy` while another `fugue pair` or host update of that host runs on this machine), else built on the host from HEAD, or the files as they are with `--dirty`), makes a key on the host, starts its systemd user unit on the tailnet address and adds the `fugue-helper` provider here. A person confirms the plan (`needs_confirmation` with no terminal; the hint holds the plan, with every command the host will run and the unit file) |
| `fugue pair --ssh <destination> [--name <name>] [--jump <hosts>] [--models <dir>[:<dir>...]] [--cache <dir>] [--from-release] [--from-main] [--build] [--dirty] [--upgrade]`, `fugue pair --ssh <destination> --remove [--uninstall]` | Add, upgrade or remove an SSH host: installs the helper over ssh like `fugue pair`, but with no unit, tailnet or key (Fugue starts it for each session), and adds the `ssh` provider here (`ssh://<destination>`, `helper`, optional `jump`, `models`, `cache`). A rerun upgrades and keeps the entry's settings. It opens a real session and prints the GPU, the engine build and whether it matches, and warns when the host also runs `fugue-helper.service` (two helpers share its GPU). `--remove` drops the entry; `--uninstall` also the program. A person confirms the plan (`needs_confirmation` with no terminal) |
| `fugue model list` | Models on disk and offered by providers, then each paired helper's kept list as `source: "host"` entries (`--host <name>` lists only that helper's, `--refresh` asks the helpers again first, `hosts` says when each list was fetched; a host file a run read by name and size before the host hashed it says "matched by name and size, not verified yet", `matched: "name_and_size"` in JSON) (`--type`, `--hash`, `--family <name>`; JSON gives each file's `family`, and `recommended` with a `reason` on the file to pick among quantizations of the same model); each file and each searched folder says whether it is the project's own or inherited from Default; a project that inherits `models` reuses the Default's remembered hashes for files in the inherited folders (so `--hash` and runs do not read them again), and writes its own hashes only in its own folder |
| `fugue model get <file or template id>` | Download the missing models a workflow or template names (`--into`), or with `--on <host>` have a paired host fetch them itself (its helper needs `--cache`) |
| `fugue model find-folders` | The model folders you already have (ComfyUI, Forge, Automatic1111, SwarmUI, Stability Matrix, InvokeAI and plain folders), found by folder names and file sizes: `{folders: [{tool, path, alsoReached, models, size, counts (by resource type), countCapped, network, layout}], searched, capped, elapsedMs}`. Read-only: no model file is opened or hashed and no setting is written. It looks in the usual install folders, then `~` (4 levels), `/mnt`, `/media/$USER` and `/run/media/$USER` (each drive 5 levels), never on a network drive, within 3 s for the search and 2 s for each folder's count (`capped`, `countCapped`); `--only <path,...>` limits it to those places. Add what it finds with `fugue settings set model_paths ...` |
| `fugue template prepare <id> [--on <host>]`, `fugue workflow prepare <file> [--on <host>]` | List what a template or workflow needs (packs, trust, setup, models) and ask once; a person confirms. `--on <host>` (or the workflow's own `graph.run_on`) counts that host's model list: each model it lacks is "Get it on <host>" (the host fetches it), even if the file is here |
| `fugue template list` | Templates, with the models and packs each needs; `origin` is `own`, `online`, `bundled` or `inherited from Default` (a project that inherits `templates`) |
| `fugue template update` | Fetch new and changed templates from fugue-workflows now (only the changed files are downloaded), whatever the Get new templates setting says; `{result: updated\|current, commit, previous, folder, files, downloaded}`. Failures keep what is there. Refused while `FUGUE_TEMPLATES` is set |
| `fugue cache status` | What the caches hold (results, thumbnails, runs): bytes, files, oldest, and the results per workflow and node |
| `fugue cache clear` | Clear a cache, results unless `--kind results\|thumbnails\|runs\|all`; `--workflow`, `--node`, `--older-than 30d`, `--dry-run` first. Saved outputs, frozen results and a run going or queued are never removed |
| `fugue workflow freeze <file> <node>`, `fugue workflow unfreeze <file> <node>` | Keep the result a node shows (spec 10.4): its key goes in the node's `frozen` and the cache keeps that result, never evicted or cleared, served whatever changes upstream, until unfrozen. The key is the node's last run's (a randomized seed has one only there), else the check's; `freeze_no_result` says to run it first. Refused with a code and words: `freeze_inside_group`, `freeze_group`, `freeze_not_shown` (bypassed or muted), `freeze_no_outputs` (a sink: Save, Preview, Pause), `freeze_canvas_node`, `freeze_on_host` (its result stays on a paired host). {file, node, key, frozen, was_frozen, from}; unfreeze reaches a node inside a group (`<instance>/<node>`) and adds still_held (true when another node or workflow holds the key) |
| `fugue cache frozen`, `fugue cache release <key> [--force] [--dry-run]` | The frozen results, each with its holders and their state (holds, not_held, file_gone or unknown) and releasable; release frees one (the key or its first 8 hex digits) that nothing holds any more, as a deleted workflow leaves; one still held is refused (`freeze_held`) without --force |
| `fugue runpod status [--provider <name>]` | The RunPod pod a `runpod` provider rents: `state` (`stopped`, `starting`, `ready`), pod_id, `gpu`, price_per_hour, elapsed_s, cost_usd, budget_usd, idle_in_s, end_reason; it also ends a pod that is idle or over its budget |
| `fugue runpod gpus [--provider <name>]` | The GPU types RunPod offers in the provider's cloud: `id`, `name`, memory_gb, price_per_hour, `availability` (the provider's data center's stock when it has one) |
| `fugue runpod datacenters [--provider <name>]` | RunPod's data centers: the valid ids for the provider's `datacenter`, with name, region, whether network volumes live there and the stock (`NONE`, `LOW`, `MEDIUM`, `HIGH`) of the provider's GPUs in each |
| `fugue runpod start [--provider <name>]` | Rent the pod and wait until its helper answers. It costs money: a person confirms on a terminal, after every GPU with its catalog price (`needs_confirmation` without one, no flag answers) |
| `fugue runpod stop [--provider <name>]`, `fugue runpod terminate [--provider <name>] [--pod <id>]` | End the pod (`--pod` a stray one `status` listed) (RunPod's terminate; the network volume stays) so it stops billing; no confirmation, as it saves money |
| `fugue project list` | The registered projects (folder isolation, spec 1.4.2): name, folder, state, what each inherits; the current one is marked |
| `fugue project show` | One project (no name: the one this session is in); `--project <name or path>` anywhere on the line runs a command inside one, `FUGUE_PROJECT` likewise, never together with `--home` |
| `fugue project new <name>` | Make and register a project (`--in <dir>`, `--inherits models,packs,preferences`) |
| `fugue project add <dir>` | Register the project in a folder |
| `fugue project remove <name>` | Take it off the list; its files stay |
| `fugue project inherits <name> <items>` | Set what it inherits (`models`, `packs`, `templates`, `prompts`, `preferences`, or `none`); all five words take effect now: inherited model folders, packs (with the Default's trust), templates and prompts are read-only and installs, downloads and saves go to the project's own |
| `fugue canvas new` | Make a canvas (`--name`, `--size <w>x<h>`, default 1024x1024, at most 16384 a side and 67 megapixels; `--background transparent` (default, one empty layer), `white`, `black` or `#rrggbb`: one filled layer called Background); prints the canvas id and its first revision |
| `fugue canvas import <file>` | Make a canvas from an OpenRaster file, a Photoshop `.psd` (8-bit RGB; what it could not keep comes back as warnings, one each: a group that holds only layers stays a group; other groups are flattened, adjustment layers dropped, effects dropped...) or a PNG, JPEG or WebP picture (one layer) (`--name`), or from a `.fuguepack` that carries a canvas (as a new canvas with its shared revisions; a new id, `renamed: true`, when its id is taken here; never replaces one) |
| `fugue canvas export <id>[@<revision>] <file>` | Write a revision (head by default) by the file extension: `.ora` or `.psd` (layers; the same revision gives the same bytes; a `.psd` is 8-bit RGB with groups, layer masks and blend modes, at most 30000 px a side, mask layers left out and named in `data.notes`) or a flattened `.png`, `.jpg` or `.webp` (JPEG has no transparency, so it is flattened onto white and the answer says so; WebP is lossless, at most 16383 px a side); never replaces a file. Options: `--format png\|jpg\|webp\|ora\|psd`, `--quality 1-100` (jpg, and webp unless `--lossless`), a size as `--scale 50%` (or 0.5), `--size <w>x<h>`, `--width` or `--height` (the other keeps the proportions), `--background transparent\|white\|black\|#rrggbb` (jpg cannot be transparent), `--estimate` (print the size in bytes, write nothing; no file needed with `--format`). `--layers` writes one picture per layer into the folder named instead of a file, as `<prefix>-<place>-<layer>.png` or `.webp` (`--only-visible`, `--no-masks` to leave the layer masks unapplied, `--prefix`; mask layers are left out and named in `data.skipped`); it is refused whole when a file name is taken | `.fuguepack` is a package to share instead of a picture (`--history` adds every revision, else the head's layers only; untrusted on import: hashes and sizes are checked, `canvas_corrupt`); `--history` with any other target, and a package with `--layers`, `--format`, `--quality`, `--scale`, `--size`, `--width`, `--height`, `--background`, `--lossless` or `--estimate`, is `usage`
| `fugue canvas batch <action> <in-folder> <out-folder>` | Run a canvas action (an `action` workflow file, or the id of a bundled one such as `generative-fill`) over every picture directly in a folder (`.png`, `.jpg`, `.webp`, `.bmp`, `.tif`, `.ora`, by name): each becomes a temporary canvas, the action runs on the whole of it, the result is exported into the output folder (made when missing) and the temporary canvas is removed (`--keep` leaves them, the result as the head). `--prompt <text>` (needed when the action has a prompt that is not optional), `--seed <n>` (else a random seed for each picture), and the picture options of `canvas export` (`--format png\|jpg\|webp\|ora`, `--quality`, `--scale`, `--size`, `--width`, `--height`, `--background`, `--lossless`; PNG by default). An output is named after its input and never replaces a file (`name-2.png`, `-3`, ...). One line per picture (with `--json`, one JSON event per line: `batch.started`, `item.started`, `item.done` with `status` `ok`, `failed` or `cancelled`, `output` and `error`, then `batch.report`); a picture that fails does not stop the rest; Ctrl+C ends the run under way and the pictures not started are reported `cancelled`; exit 1 when any failed or was cancelled | `file_not_found` (no such action or folder), `input_invalid` (no pictures, or a prompt is needed), `action_invalid` (not an action, it needs a crop frame, or it makes a selection); each run goes through the queue, so it waits for the GPU like `fugue run` |
| `fugue canvas actions` (or `fugue canvas act --list`) | List the canvas actions the Canvas view's task bar offers (bundled ones, those of the template library, `*.fugue` files with an `action` block): per action its `id`, `name`, `description`, `selection` (`required`, `optional`, `bounds` for Expand, or `none` for Upscale), needs_prompt, has_seed, has_layer, makes_selection (it ends in Canvas Select: the result is a selection, not a layer), `needs` (`models`, models_missing, `pack`: the pack that is not installed, else empty), `broken` and `reason`, and its `inputs` (`key`, `label`, `advanced`, `choices`, `default`). The plain text is one line per action with what it needs | |
| `fugue canvas act <canvas>[@<revision>] <action> [--prompt <text>] [--seed <n>] [--count 1-4] [--layer <name\|position>] [--rect x,y,w,h \| --selection <mask.png\|sha256:hash>] [--expand left\|right\|top\|bottom --percent 25\|50 \| --pixels <n>] [--set <input>=<value>]... [--wait]` | Run a canvas action on a canvas exactly as the task bar's Generate does (the same binding code): `<action>` is an id from `canvas actions`, or a workflow file with an `action` block. `--rect` is the selection rectangle in canvas pixels; `--selection` is a PNG the size of the canvas (its first channel, white is selected, kept by content in the store as the lasso's is), or the `sha256:` hash of a stored selection (what a select action printed). `--count` (1 to 4, an action with a seed) queues N runs, the first layer visible and the others hidden, named `... (n of N)`, with seeds `--seed`, `--seed`+1, ... (random each without `--seed`). `--layer` names or numbers (0 is the bottom) the layer an action on a layer works on (Remove background), or the one layer Canvas Region reads. `--expand` + `--percent` (25 or 50 of that side) or `--pixels` grow the canvas for Expand: one revision first, then the new strip is written. `--set steps=8` sets an Advanced input of the action's block (a choice by its word: `--set strength=Light`); `--set model=<file name>` picks a model file by its name as listed by `fugue model list` (or just the file name; found in the model folders and hashed once, the hash remembered; not found is `usage` with `valid` listing the names; a whole resource handle as JSON also works); `--set <node>.<input>=<value>` sets an input of a node in the run's copy (JSON when it parses, as `run --set`). Without `--wait` the runs are queued (they wait for the GPU like `fugue run`) and `{canvas, action, previous, runs: [{run, seed}], status: "queued"}` comes back at once. With `--wait` it blocks until they end (progress lines on stderr; Ctrl+C cancels them) and `--json` data is `{canvas, action, status: "ok", previous (the head it ran on), head (the head now), layers: [{name, visible}] (the layers that are new), canvases: [id] (only for Upscale: the new canvas it made; the canvas it ran on is as it was), selection: hash (only for a select action: the stored selection's `sha256:` hash, for the next `--selection`; no layer and no new revision), expanded: {revision, width, height} (Expand), runs, notice}`. Exit 1 with the words the bar shows when a run fails (`(n of N run(s) finished.)` is appended) | `file_not_found` (no such action: `valid` lists the ids), `model_missing` (the models are not on this machine: the message names them, the hint says `fugue model get <action>`), `pack_missing` (the pack its nodes need is not installed), `action_invalid`, `act_refused` (select an area, type a prompt, pick a side, name a layer; a select action with `--count` above 1), `mask_empty`, `selection_nothing` (a select action found nothing: use fewer or other words), `canvas_not_found`, `canvas_head_moved`, `usage`, `cancelled`; nothing is changed by a refusal, and Expand grows the canvas only after the models are checked; an Expand that is cancelled or fails after the growth takes it back (the head returns to the revision before it; the error message ends "The canvas is back to its size: ..."; `canvas redo` brings it back), unless the head moved meanwhile |
| `fugue app list` | The apps: templates whose workflow has an `app` block (a workflow shown as one simple screen), by template id, with title and description |
| `fugue app info <id\|file>` | What an app takes and makes: `inputs` (`key`, `label`, `type`, `required`, `default`, `min`, `max`, `choices`), `outputs`, and `ready` (else `needs`, what `template prepare` would ask); `no_app` when the workflow has no `app` block |
| `fugue app run <id\|file> --input <key>=<value>\|<key>=@<file> ... [--out <dir>]` | Run an app and print the files its output nodes made, one per line (`--json`: `outputs`, `files`). A picture input is a file path (under the home folder), `@file` reads a prompt from a file, `--out` is the folder to save into. Refused before running: `missing_input`, `unknown_input` (`valid` lists the keys), `app_not_ready` (packs, trust or models are missing: a person runs `fugue template prepare <id>` or `fugue workflow prepare <file>`) |
| `fugue app export <id\|file> <file.fugueapp>` | Write an app as one bundle to share: its packs and the sample files its inputs name are in it, models stay references. Refused (`app_not_shareable`, one error per item) when a pack has no folder here and no source, or a model has no download source; never over a file |
| `fugue canvas log <id>[@<revision>]` | Revisions newest first along their parents (`--limit`, default 20): revision, time, producer |
| `fugue canvas show <id>[@<revision>]` | One revision: tree hash (pixels and layer properties only, same pixels same hash), parent, producer, time, layers. A revision is `head`, a full hash or 8+ hex digits of one |
| `fugue canvas list` | The canvases of the store, newest first: id, created, name, head |
| `fugue canvas candidates <id>` | Revisions nobody points at that are not accepted or dropped (`--all` adds dropped), newest first; made by scripts (`addRevision`), never by Canvas Write since 1.4.0 |
| `fugue canvas accept <id>[@<revision>]` | Accept a candidate into the head (its added layers are placed on the head when it was made from an older revision); with no `@revision`, the only open candidate |
| `fugue canvas drop <id>[@<revision>]` | Hide a candidate (nothing is deleted) |
| `fugue canvas diff <id>[@<revision>] [@<revision>]` | Layers added, removed or changed, tiles that differ and the rectangle of the pixels that differ; one revision is compared with its parent |
| `fugue canvas layer list <id>[@<revision>]` | The layers, top first, each with its position (0 is the bottom), kind, visibility, opacity, blend, layer mask and where it came from |
| `fugue canvas layer set <id> <layer>... [--visible true\|false] [--opacity 0-1] [--blend <mode>] [--mask on\|off\|delete] [--lock true\|false]` | Edit the head's layers: each property is one new revision (pixels untouched). A locked layer refuses delete, merge, flatten, move, transform and mask painting until unlocked. A layer is its position or its name. Blend modes: normal, multiply, screen, overlay, soft-light, darken, lighten, add |
| `fugue canvas layer rename <id> <layer> <name>`, `fugue canvas layer rm <id> <layer>...`, `fugue canvas layer dup <id> <layer>...`, `fugue canvas layer move <id> <layer>... --to <position>` | Rename, delete, duplicate (the copy goes above), or move layers as a block so the lowest ends at `--to` (0 the bottom); one revision each |
| `fugue canvas layer new <id> [<layer>] [--name <text>]`, `fugue canvas layer merge <id> <layer>`, `fugue canvas layer flatten <id>` | An empty paint layer (above `<layer>`, or on top); the layer drawn into the one under it (both shown, paint or group); every shown layer made one `Background` (hidden ones are dropped); one revision each |
| `fugue canvas layer group <id> <layer>... [--name <text>]`, `fugue canvas layer ungroup <id> <layer>...` | Put layers in a new group (a layer that composites its children, with its own opacity, blend and mask; `layer list` shows kind `group` and its `children`), or take a group's children out (refused for a group with its own opacity, blend, mask or hidden); one revision each. `canvas resize`, a Canvas Write and an accept's rebase keep groups (they work on the layer records); groups nest at most 8 deep and hold paint layers and groups only; `layer merge` refuses a layer whose mask is off |
| `fugue canvas resize <id> --to <x>,<y>,<w>,<h> [--fill edge-blur\|edge\|gray\|transparent] [--blur <px>]` | Grow, shift or cut the head's canvas as one revision: the new canvas is that rectangle of the old one (negative x or y grows left or up). When it grows, a new bottom layer `Expanded area` holds the pre-fill of the new area (the nearest picture stretched in, blurred 24 px by default; `transparent` makes none), so a redraw of the new strip has context. `input_invalid` for a rectangle past the size limit or holding none of the canvas |
| `fugue canvas undo <id>`, `fugue canvas redo <id>` | Move the head back to its parent, or forward again to what was undone (undone revisions are not candidates) |
| `fugue settings list` | Every setting in effect, with where each value comes from (`own`, `inherited from Default`, `built-in`) |
| `fugue skill install` | Install or update this skill (`--target`, `--dry-run`, `--force`) |
| `fugue skill uninstall` | Remove it (`--target`, `--dry-run`, `--force`) |

Plurals work for `node`, `pack`, `provider`, `model` and `template` (`fugue nodes list`).

## Errors

Every failure has a stable `code`. Fix by code, not by message text:

- Files: `file_not_found`, `invalid_json`, `invalid_document`, `unsupported_format_version`,
  `permission_denied`, `media_unreadable`, `download_failed`, `download_mismatch`
- Graph: `unknown_node_type`, `node_version_mismatch`, `node_newer_major`, `unknown_input`,
  `missing_input`, `unknown_link_source`, `unknown_output`, `type_mismatch`, `value_out_of_range`,
  `value_not_in_choices`, `cycle`, `group_recursion`, `unknown_provider`
- Lists (a list into an input that takes one value runs the node once per item): `list_length_mismatch` (two
  lists of different lengths feed one node), `list_not_mapped` (a list reaches a node that cannot run per item, or a provider node whose items would need different models)
- Waiting for a person: `waiting_for_you` (a node's skip reason, never an error: a Pause or Choose Images ended the run and what follows was skipped; the run's status is ok), `needs_person` (a Pause or Choose Images has no stored answer and a command line cannot ask; run it in the window, or add `--continue-pauses`)
- Warnings (the command still succeeds, in a top-level `warnings` array): `not_part_of_output`,
  `model_missing`, `model_mismatch`, `model_unsupported`, `frozen_result_missing`,
  `pack_update_available`, `workflow_not_embedded`, `node_bad_preview`, `list_items_dropped` (items
  that came back empty were left out of a list), `alignment_unsure`, `alignment_beyond_limits` and
  `alignment_scale_unmeasured` (Align to Original passed the edit through, or could not measure one
  axis), `framing_mismatch` (Change Mask: the edit's shape differs from the original's, so it may not
  line up), `color_match_unsure` (Change Mask: most of the picture changed, so the colour drift was
  only roughly taken out), `reference_not_linked` (Text Encode's prompt names a Picture N but fewer
  references are linked; link one per picture named into References, in order). A model warning becomes an
  error when a run reaches that node.
- Host files read by name (run warnings on the node; the run goes on): `model_unverified_on_host` (the host
  has the workflow's file by its name and exact size but has not hashed it: the run uses it now and the host
  hashes it in the background), `model_other_size_on_host` (the host's file of that name and another size,
  used because you said yes or passed `--use-host-files`), `model_hash_differs` (the host hashed a file a run
  read by name and it is not the workflow's: the results made with it were dropped; put the workflow's file
  there, or let the next run download it)
- Trust: `pack_untrusted`, `needs_confirmation`
- Packs: `pack_invalid`, `pack_exists`, `unknown_pack`, `fetch_failed`, `setup_failed`, `pack_busy`
- Groups: `group_invalid`
- Inputs: `input_invalid` (a value the node cannot use, for example a canvas revision not named in full)
- Sizes: `size_mismatch` (two pictures a node compares are not the same size)
- Providers: `capability_unavailable`, `model_not_running`, `provider_unreachable`, `consent_needed` (a node would send
  pictures or prompts to a service off this machine that was not allowed: allow it in the window, or `--allow-remote <instance>`)
- Running: `node_failed`, `node_bad_output`, `node_timeout`, `out_of_memory`, `cancelled`,
  `node_test_failed`
- Masks: `mask_empty` (paint the part to change), `mask_unsupported` (the provider or model cannot take a mask: Generate Image's `mask` needs a model whose provider lists `mask` in its `inputs`; the error names the ones that can), `stitch_mismatch` (Stitch got a picture of another shape than its crop); warnings `mask_full` (everything is masked: plain generation), `mask_resized` (the mask was stretched to the picture); Canvas Region's warning `padding_raised` (Padding was below Feather + 16, so Canvas Write's blend would end in a hard edge at the region's box; the padding was raised to that)
- Cache: `cache_busy` (a warning: a run is going, so `cache clear` left its results and previews alone)
- Freeze: `freeze_no_result` (run the node first), `freeze_not_shown`, `freeze_inside_group`, `freeze_group`, `freeze_no_outputs`, `freeze_canvas_node`, `freeze_on_host`, `freeze_held` (the message says why); a node the file lacks is `usage`
- Canvas nodes: Canvas Region reads a rectangle or mask of a canvas at one revision (`head` is named once at compile and recorded in `compiled.json`), of the composite or of one layer by name (`layer`), or the selection painted in the Canvas view (`selection`, a `sha256:` hash of the canvas folder's `selections/`; with it `mask` and the rectangle are not used; `canvas_not_found`, `mask_empty`); Canvas Write adds a layer (the whole redrawn picture with the blend as its layer mask, or baked with `bake`; named from the prompt upstream, else Fill n) as a new revision and moves the head to it (a run lands directly as a layer; `fugue canvas undo` removes it); if the head moved meanwhile the layer is added onto the head as it is now, and only when that is impossible (the canvas changed size) the run fails with `canvas_head_moved` and writes nothing (1.4.0 has no `candidate` input: a saved one in an older workflow is ignored); a Canvas Region with no canvas chosen reads the Active canvas (the one in the Canvas view used last, else the newest; named at compile and recorded in `compiled.json`), and only with no canvas in the root at all is it `input_invalid` on `canvas` ("Choose a canvas") when it runs; Canvas Select stores a mask as a selection of the canvas (inputs `canvas`, `mask`, optional `stitch`; outputs `canvas`, `selection` (the hash), `width`, `height`), stays inside what Region's selection was, changes no layer and makes no revision, runs every time, and is `selection_nothing` when no pixel of the mask is half white or more (in the window, Select > Select subject… and Select by words… run the templates `select-subject` and `select-words` and land the result in the Canvas view's selection; `fugue canvas act <canvas> select-words --prompt "the red mug" --wait` is the same run; add `--rect x,y,w,h` or `--selection` and it looks only in that area, and says "Nothing matched “the red mug” in the area. Try fewer words, or look in the whole picture." when nothing is there: a select-words workflow keeps the boxes of Find by Text that lie in the area with the built-in node Keep Boxes in Mask `fugue/keep-boxes`, inputs `boxes`, `mask` (Region's mask), `overlap` 0.5, `most`, outputs `boxes` and `count`)
- Canvas: `canvas_not_found` (no such canvas or revision), `canvas_ambiguous` (a revision prefix that starts more than one: write more of it), `canvas_corrupt` (a stored object is not what it is named for), `canvas_not_candidate` (accept or drop of a revision that is already history or accepted), `canvas_conflict` (a candidate from an older revision changed more than it added layers: drop it and run again), `canvas_head_moved` (the head moved while `accept`, a layer edit, `undo` or `redo` ran: nothing changed, run it again), `canvas_no_step` (`undo` on the first revision, or `redo` with nothing undone)
- Canvas actions: `action_invalid` (a workflow's action block does not fit its graph: the message names the node or input to fix). A canvas action is an ordinary workflow (Canvas Region, the model nodes, Canvas Write) with a top-level `"action": {"format": 1, "name", "selection": "required", "region": "<Region id>", "inputs": [{"role": "prompt", "targets": ["encode.prompt"]}, {"role": "seed", "targets": ["sample.seed"]}, {"name": "steps", "targets": ["sample.steps"]}]}`; roles are prompt, negative prompt (written with an underscore), strength, seed, model and layer, and a prompt may carry a `"fallback"`. No input of the block (and no `--set`) may go to a Region's `canvas`, `revision` or `selection`, the selection Region's rectangle or a Write's or Select's `canvas`; the Regions and sinks are not frozen, and Canvas Write, Canvas New and Canvas Select are at the top level, not in a group. The window's task bar fills in the canvas, the head it shows, the selection, the prompt and a seed, and queues it as an ordinary run (`fugue canvas act` does the same, and `fugue run` with `--set region.canvas=...` by hand); `fugue validate` checks the graph but not the block yet. A select action ends in one Canvas Select at the top level instead of Canvas Write (never both, groups included, and not with `"selection": "bounds"`): its result is a stored selection
- Apps: `app_invalid` (a workflow's `app` block, a list of inputs and outputs kept beside the graph, is not well formed or does not fit it: the message names the node or input to fix); `no_app` (`fugue app info|run` on a workflow or template with no `app` block); `app_not_shareable` (`fugue app export`: a pack that can be neither carried nor fetched, or a model with no download source; each is named), `app_not_ready` (`fugue app run`: a pack, its trust or a model is missing; the hint names the `prepare` command); `app_stale` (a warning: a target or output was dropped because its node was deleted).
- Projects: `project_invalid`, `project_exists`, `unknown_project`, `project_inherits_ignored` (a warning)
- Skill: `skill_modified`
- Other: `unknown_run`, `usage`, `internal`

A run that ends `failed` or `cancelled` under `--wait` exits 1; `runs status` names the node and
the error. `out_of_memory` means a smaller size or a lighter model, not a retry.

## Writing a node

A node is any program that reads JSON on stdin and writes JSON on stdout, declared by a
`node.json` manifest in a pack folder.

1. `fugue node new <name>` makes a pack with a working node and a test to copy (`--id` names the
   pack, `io.example.<name>` by default; run it inside a pack folder to add a node to that pack).
2. Edit the node's `node.json` (inputs, outputs, types: copy the shape of `fugue node describe`
   for a built-in) and its program.
3. `fugue node test <path>` runs its tests; `fugue validate` on a workflow that uses it checks the
   wiring. The pack must be installed, which a person confirms (`fugue pack add`).

The manifest and protocol references are in the Fugue docs: `docs/nodes/` in the repository, from
the quickstart to publishing.
