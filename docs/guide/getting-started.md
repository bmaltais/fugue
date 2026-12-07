# Getting started

This page takes you from installing Fugue to running and changing your first workflows. To run nodes on another
computer or a rented GPU, see [Run elsewhere](run-elsewhere.md). The full behavior is in the [spec](../spec.md).

## What you need

- **Linux.** Arch Linux and Omarchy get pacman packages (x86_64 and aarch64). Other distributions get an AppImage
  (x86_64, glibc 2.35 or newer: Ubuntu 22.04, Debian 12, Fedora 36 and later).
- **A GPU for the image and video models.** An NVIDIA card from the RTX 20 series on uses the CUDA helper; any GPU
  with a Vulkan driver (AMD, Intel, NVIDIA) uses the Vulkan helper. Without either, no helper is installed; on the
  AppImage, `install.sh --helper cpu` adds a slow CPU one. If
  your GPU is too small for a model, you can run that model elsewhere ([Run elsewhere](run-elsewhere.md)).
  **No local GPU? Start at [Run elsewhere](run-elsewhere.md):** a machine you can ssh into or a rented RunPod GPU does
  the work, and its settings and folders are on its row in Settings > Providers.
- **Disk space for models.** A small template needs a few GB; large ones need tens of GB.
- **bubblewrap** (`bwrap` 0.8 or newer) if you use packs, the add-on nodes that are not built in: their programs
  run in its sandbox. The Arch package brings it; with the AppImage install `bubblewrap` yourself (Ubuntu 22.04's
  is too old). Fugue tells you when it is missing.

## Install

One command installs the latest release, or upgrades to it:

```sh
curl -fsSL https://raw.githubusercontent.com/bmaltais/fugue/main/install.sh | bash
```

On Arch and Omarchy it installs the packages with `sudo pacman -U` (and the CUDA helper on an NVIDIA machine). On
other distributions it installs the AppImage to `~/.local/bin/fugue` with a launcher entry, and the helper for your
GPU into `~/.local/share/fugue/helper`. Add `| bash -s -- --dry-run` to see the plan first. The README's
[Install](../../README.md#install) section has the other options and the manual steps.

If you installed without the CUDA helper and have an NVIDIA card, the window shows a notice, "Faster generation on
your NVIDIA card", with the command to add it.

## The first start

With no local GPU, open **Settings > Providers** first (see [Run elsewhere](run-elsewhere.md)); the model folders below
are the ones on this computer, and a host's folders are on its row there.

When Fugue finds no models yet, it offers to look for the model folders you already have (ComfyUI, Forge, A1111,
InvokeAI, SwarmUI, Stability Matrix), so templates use those files instead of downloading them again.

1. The first screen lists **Places Fugue would look**, each with a switch. Fugue reads only folder names and file
   sizes; it opens no file, changes nothing and sends nothing. A place you switch off is not touched.
2. Press **Search**, or **Add a folder…** to pick one yourself, or **Skip**.
3. The results list each folder found, with a switch. **New downloads** chooses where new models go.
4. Press **Use N folders**. Nothing is moved or copied.

You can run it again from **Settings > Folders > Extra model folders > Find model folders…** (Settings is Ctrl+,). Settings opens as a sheet over the canvas; **Open in its own window** moves it out.

## Open a template

**File > Templates…** shows the workflows that come with Fugue, each with a picture and what it needs.

- The search box and the **Model family** and **Source** lists narrow the list. **Ready to run** shows only the
  templates whose models you already have. **Apps** shows the ones that open as one simple screen
  ([apps](../apps.md)).
- A card marked **Community · by** a name is a template a user submitted. Community templates use built-in nodes
  only. The **Community** chip hides them.
- Your own templates go in `~/Documents/Fugue/templates`, and they are listed first.
- New and fixed templates arrive online, at most once every six hours, from the
  [fugue-workflows](https://github.com/bmaltais/fugue-workflows) repository. **Settings > General > Get new
  templates** turns that off; the bundled templates stay.

Click a template's card (or **Open** in **About this template**). It opens in a new tab as your own unsaved copy; the template itself never changes.

## Get ready

When an opened workflow lacks models or packs, the **Get ready** sheet opens by itself. It lists:

- each model, its size, and the folder it goes to (**Download models to**, which you can change);
- for a model whose same weights you already have in another file, **Use my file** beside the download;
- the packs to install and trust, with what each declares (network, files, GPU).

Press **Install** to do all of it in one go. Nothing is downloaded, installed or trusted before that. **Cancel**
closes the sheet; the banner at the bottom keeps a **Get ready…** button to open it again. **Stop** halts the
downloads; a stopped download shows as **Paused**, and **Resume** continues it.

## Run

- Press **Run** on the run bar, or Ctrl+Enter. The number beside it is the batch count (1 to 99): one press makes
  that many runs.
- Each node shows its state and progress while it runs, and its result when it is done. A node that fails says why
  and how to fix it.
- The **Run** menu (and the arrow beside Run) also has **Run first in the queue**, **Run to here** (Shift+Enter: up
  to the selected node) and **Run from here**. A node's right-click menu has the last two as well.
- **Cancel run** stops the run.
- Fugue keeps results, so running again only redoes the nodes whose inputs changed.

## Results

- Pictures, videos and songs show on the nodes that made them. Double-click a picture for a large view.
- **Save Image**, **Save Video** and **Save Audio** nodes write files to the output folder, `~/Pictures/Fugue` by
  default (**Settings > Folders > Output folder**).
- The workflows panel (W) has a **Results** view of past runs.

## The queue

**Window > Run queue** (Alt+Q), or the queue button on the run bar, opens the queue in an area under the graph.

- **Running and waiting** lists every run, also those started with `fugue run` from a terminal. A waiting run can be
  moved to the front or cancelled.
- **Finished** lists the last eight runs with a thumbnail. Click one to see its results.

## Change a workflow

- **Add a node:** Tab, Shift+A or a double-click on empty canvas opens the node search. The node library (N) lists
  every node to drag in, and the model library (M) every model file: drag one in for its loader, or onto a node's model row. Once a paired helper, an SSH host or RunPod has models, the library lists theirs too: chips under the search (All, This computer, each host with its count) keep one place, and the details say where a model is, by name or by hash. A model that is only on a host has a server mark and cannot be added: it is not a file on this computer.
- **Wire:** drag from an output port to an input port.
- **Insert a node into a wire:** drag a node from the library, or one on the canvas, onto a wire (a Crop onto a picture
  wire). The wire lights when the node fits; let go and it is wired in between. Hold Alt to just drop it.
- **Groups:** select nodes and press Ctrl+Shift+E (**Node > Group > Make group**). The group becomes one reusable node
  with the inputs and outputs you choose. Inside a group, an input the group sets shows its value as
  "Group: <value>". **Frames** (Ctrl+G) are colored boxes that organize the canvas.
- **Freeze:** right-click a node and choose **Freeze** to keep the result it shows: it is never removed from the cache and
  is used again whatever you change before it, even a seed set to randomize, until you choose **Unfreeze**. Run the node
  first; a node inside a group, a bypassed one and one that only shows, saves or asks cannot be frozen, and the notice says why.
  The result is kept until every workflow that uses it is unfrozen and saved.
  Settings > Cache lists what a deleted workflow left frozen, with **Release…**. From a terminal:
  `fugue workflow freeze <file> <node>`, `fugue workflow unfreeze <file> <node>`, `fugue cache frozen`.
- **Help for a node:** select one node and press F1 (or choose **Help** in its menu) for a side panel with what it does,
  its inputs and outputs; F1 again closes it. With no single node selected, F1 lists the keyboard shortcuts, as `?` does.
- **Frame switch:** the switch at the end of a Frame's title bypasses every node in the Frame, and back. A Frame's
  switch can also sit in a control panel on the canvas.
- **Prompt skills:** a **Prompt Skill** node has a language model write a prompt by following a skill, a folder with a
  `SKILL.md`. Some come with Fugue (they update with the templates); yours go in
  `~/.local/share/fugue/prompt-skills/<name>/` (a project has its own folder), and the node's Skill list also offers **View skill…**.
- **Long text:** Alt+T, or the expand button on a text field, edits it in a larger window.
- **LoRAs:** the **Apply LoRAs** node takes one row per LoRA with its strength.
- **Undo** is Ctrl+Z. **Save** is Ctrl+S; a workflow is a `.fugue` file.
- **Share:** **File > Export for sharing…** writes a `.fuguepack` with the workflow and its pictures. Models go as
  references that the receiver downloads.
- **The left bar:** **Apps** (all your apps), **Templates**, **This app** and **This graph** (the two views of the workflow you have open; Ctrl+Alt+A
  flips between them), then the panels (**Nodes**, **Models**, **Workflows**) and **Settings**. The lit one is where you are.
- **Apps:** **File > Make app…** (Ctrl+Alt+M) turns a workflow into one simple screen ([apps](../apps.md)); **This app** on a workflow that is not an app yet
  shows how to make one.

Masks, inpainting and outpainting have their own guide: [masking](../masking.md). The layered Canvas view is in
[canvases](../canvas.md).

## Projects

A project keeps its own settings, packs, keys, results and workflows apart from the rest, for a client or an
experiment. **File > Projects…** lists them: **New…** makes one, **Open folder…** adds one from disk, and switching
opens a new window. A new project shares the Default project's models, packs and preferences, read-only; providers
and keys are always the project's own.

## Packs and the sandbox

Packs add nodes. Get ready installs the packs a template carries, and `fugue pack add <folder|git-url>` installs
others; installing one asks you to trust it, and a workflow with an untrusted pack asks before its nodes run. A pack's programs run in a bubblewrap sandbox that
gives them only what the pack declares. A sandbox is not trust: trust only packs you would run anyway. If the
sandbox cannot start (bubblewrap is missing or too old), the node does not run and Fugue says what to install.
`fugue pack sandbox-off <pack>` runs one pack version without it, on your explicit say-so.

Writing your own nodes: [docs/nodes](../nodes/README.md).

## Cloud services

Fugue can also use services that run models in the cloud: fal.ai, Google Gemini, OpenAI, Replicate, Together AI,
OpenRouter and Cloudflare Workers AI. Add one in **Settings > Providers > Add a computer or service** (under A cloud service), paste its key (**Get a
key** opens the service's page), and its models appear in the model pickers. Before the first run that would send
your pictures or prompts to it, Fugue asks once ([what leaves your machine](run-elsewhere.md#consent-and-privacy)).

## From the command line

The same engine runs without a window. `fugue --help` lists every command; add `--json` for scripts and agents.

```sh
fugue template list                                  # the templates and what each needs
fugue workflow new flow.fugue --template flux2-klein-4b   # copy a template out
fugue template prepare flux2-klein-4b                # Get ready: lists what is missing and asks once
fugue run flow.fugue --wait --set encode.prompt="a lighthouse at dusk"
fugue runs list                                      # the queue
```

`fugue skill install` teaches an AI agent (Claude Code, Pi and others) how to use these commands.
