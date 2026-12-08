<p align="center"><img src="docs/images/header.webp" alt="Fugue: a text-to-image graph builds up node by node and runs" width="1280"></p>

# Fugue

Fugue is a node-based app for AI workflows on Linux, in C++ and Qt Quick. You wire steps together (a prompt, a
picture, an edit, a clip, a song) into a graph and run it. It runs on your own computer by default, and your
pictures and prompts stay on it unless you say yes, once per service (what Fugue fetches by itself is listed under
[Run elsewhere](docs/guide/run-elsewhere.md#consent-and-privacy)). When a model needs more than your GPU, the same workflow can run
some or all of its nodes on another machine of yours or on a GPU you rent from RunPod. The models download there,
the data between nodes stays there, and the pictures come back.

*Made by AI for humans.* Over 99% of the code is written by AI agents (Claude). I design it, decide, review and test it.

<p align="center"><picture>
  <source media="(prefers-color-scheme: light)" srcset="docs/images/hero-light.png">
  <img src="docs/images/hero.png" alt="Fugue: a text-to-image workflow on the canvas">
</picture></p>

Fugue is a v0.1 test release, so expect rough edges. Join the [Discord](https://discord.gg/BFv8Qz6Nyv) to ask questions and share workflows.

## What you can do

- **Start from a template.** File > Templates… lists ready-to-run workflows: pictures from a prompt, edits,
  inpainting and outpainting, upscaling, 3D, video and songs (more than 70 come with Fugue, plus the canvas actions). New templates arrive
  online without a new release, and community templates submitted by users are marked as such.
- **Get ready in one step.** A template's models and packs are listed on one sheet, with sizes and where they go,
  and nothing downloads before you say yes. Models you already have (a ComfyUI models folder, for example) are used
  where they are.
- **Edit the graph.** Add nodes by search, wire them, undo, work in tabs. Drop a node on a wire to insert it. Make
  reusable groups, run up to a node or from it, stack LoRAs in one node, and edit long prompts in a larger window.
  A Frame's switch bypasses all the nodes inside it, and can also sit in a control panel on the canvas. Rotate has a
  **Straighten** angle that you can set by drawing a line along the horizon.
- **Understand a node.** Press F1 with one node selected for its help page: what it does, its inputs and outputs. A
  **Prompt Skill** node has a language model write a prompt by following a skill, a folder with a `SKILL.md`: some
  come with Fugue, and your own go in `~/.local/share/fugue/prompt-skills/<name>/` (inside a project, that project's own folder).
- **See an object from another angle.** The **Object to 3D** node turns one cut-out photo of an object into a 3D
  Gaussian splat (TripoSplat) that you turn with the mouse, and the template **New angle of an object (3D)** redraws
  your photo from that camera. It needs an NVIDIA GPU with ONNX Runtime's CUDA build (`onnxruntime-cuda` on Arch, or the RunPod image;
  the AppImage's and the tarballs' helper carry only the CPU build). The node downloads about 5.4 GB. The template
  adds the Remove Background pack, a text model that reads pictures and about 23 GB of models in all, and is for
  non-commercial use only. The **3D View** node has Yaw and Pitch fields for its camera.
- **Paint and fill.** Mask a region and redraw it, or extend a picture past its edges ([masking](docs/masking.md));
  the Canvas view is a layered picture with Generate on a selection ([canvases](docs/canvas.md)).
- **Make apps.** Turn a workflow into one simple screen with a few inputs and a Run button ([apps](docs/apps.md)).
- **Run where the GPU is.** This computer, another machine you can reach with ssh, a paired helper, or a rented
  RunPod GPU, per workflow or per node ([run elsewhere](docs/guide/run-elsewhere.md)).
- **Use cloud services if you want.** fal.ai, Google Gemini, OpenAI, Replicate, Together AI, OpenRouter and
  Cloudflare Workers AI can be added in Settings. Fugue asks before it sends them anything. Fugue itself reaches out for the models you chose to download, for new templates from GitHub (on by default,
  about every six hours; **Settings > General > Get new templates** turns it off), and for a host's helper when you
  run `fugue pair` or turn on **Update my hosts**. None of these send your pictures or prompts.
- **Share.** File > Export for sharing writes one `.fuguepack` (or `.fugueapp` for an app) with the workflow and
  its pictures; models travel as references the receiver downloads.
- **Script it.** Everything works from the command line and with `--json`, so a script or an AI agent can build,
  check and run workflows. `fugue skill install` teaches an agent how.
- **Write your own nodes** in any language: a program that reads and writes JSON, and a `node.json`
  ([nodes guide](docs/nodes/README.md)). Pack programs run in a sandbox.

## Install

On Arch Linux or Omarchy (x86_64 or aarch64), one command installs the latest release, or upgrades to it:

```sh
curl -fsSL https://raw.githubusercontent.com/bmaltais/fugue/main/install.sh | bash
```

It checks your system, picks the packages (adding the CUDA helper on an x86_64 NVIDIA machine), verifies them against the
release's `SHA256SUMS` and installs them with `sudo pacman -U`, so it asks for your password. Read it first at
[install.sh](install.sh). It starts the downloaded program before that: if it does not run against your system's
libraries, nothing is installed and `--appimage` (below) is the way in.

On another Linux (Ubuntu, Fedora, Debian and others, x86_64, glibc 2.35 or newer), the same command installs the
AppImage to `~/.local/bin/fugue`, with a launcher entry and the file types, plus the generation helper for your GPU
(CUDA with an NVIDIA driver, else Vulkan).

Useful options (after `| bash -s --`): `--dry-run` shows what it would do and changes nothing, `--version TAG` pins
a release, `--no-cuda` skips the CUDA helper package, `--appimage` takes the AppImage on Arch too, and
`--helper cuda|vulkan|cpu`, `--no-helper` or `--helper-only` choose the helper for the AppImage.

### Install by hand

- **Arch packages:** download `fugue-*-<arch>.pkg.tar.zst` from the
  [latest release](https://github.com/bmaltais/fugue/releases) and run `sudo pacman -U fugue-*.pkg.tar.zst`. For
  an NVIDIA GPU also install `fugue-helper-cuda-*.pkg.tar.zst`.
- **AppImage:** download `Fugue-*-x86_64.AppImage`, check it against `SHA256SUMS`, `chmod +x` it and run it. With
  no argument it opens the window; with a command (`Fugue-*.AppImage run flow.fugue`) it is the command line. The
  AppImage holds no generation helper: unpack the helper tarball for your GPU as
  [docs/helper.md](docs/helper.md) says. What the host needs is in [docs/appimage.md](docs/appimage.md). Releases after
  v0.1.0-test13 update with AppImageUpdate (`appimageupdatetool -O Fugue-*.AppImage`), which downloads only what changed.

`install.sh` checks the signature of the release's `SHA256SUMS` and then every file against it (it needs openssl 3.0 or newer). By hand, `SHA256SUMS`
alone catches a damaged download, not a replaced one: [docs/release.md](docs/release.md) has the signature's format.

## Your first workflow

1. Start Fugue from the launcher, or run `fugue`.
2. On the first start Fugue offers to look for model folders you already have. It lists the places it would look,
   reads only folder names and file sizes, and searches only when you press **Search**. **Skip** is fine.
3. Open **File > Templates…**, and click **FLUX.2 Klein 4B** (a quick text-to-image model).
4. The **Get ready** sheet opens because the models are missing (about 8.7 GB). It shows each file, its size and
   the folder it goes to. Press **Install**.
5. When the downloads are done, press **Run** on the run bar (Ctrl+Enter).
6. The picture shows on the Preview node, and Save Image writes it to `~/Pictures/Fugue`. Change the prompt and
   run again.

<p align="center"><picture><img alt="File > Templates…, FLUX.2 Klein 4B opens, Run: the picture shows on the nodes" src="docs/images/tour-run-template.avif" width="720"></picture></p>

The [getting started guide](docs/guide/getting-started.md) goes further: the queue, results, editing, groups,
projects, packs and the command line.

## When your GPU isn't enough

Pick where a workflow runs from the run bar, or where one node runs from the mark on its header. A model can run on
another computer of yours (an **SSH host** or a paired helper) or on a GPU rented by the second from RunPod, which
you start and stop yourself. [Run elsewhere](docs/guide/run-elsewhere.md) covers setting each one up, the costs,
what leaves your machine, and what to do when something fails.

## Docs

- [Getting started](docs/guide/getting-started.md) and [Run elsewhere](docs/guide/run-elsewhere.md): the user guide.
- [Apps](docs/apps.md), [masking and inpainting](docs/masking.md), [canvases](docs/canvas.md).
- [Writing nodes and packs](docs/nodes/README.md), starting with the [five-minute quickstart](docs/nodes/quickstart.md).
- [The spec](docs/spec.md): the full design and behavior. [The glossary](docs/GLOSSARY.md): the words.
- [docs/helper.md](docs/helper.md) and [docs/appimage.md](docs/appimage.md): the helper downloads and the AppImage.

In the app, **Help > Documentation** opens this page and **Help > Keyboard shortcuts** (`?`, or F1 when no single
node is selected) lists the keys.

## Build from source

The bundled templates ([fugue-workflows](https://github.com/bmaltais/fugue-workflows)) and the PhotoCraft companion
([fugue-photocraft](https://github.com/bmaltais/fugue-photocraft)) are submodules: clone with
`--recurse-submodules`, or run `git submodule update --init` once.

```sh
bin/build                 # the app and the tests; the app is build/fugue
bin/test --changed        # the tests your change can affect (docs/testing.md)
bin/build-helper cuda     # the generation helper (or vulkan, cpu), into build-helper-<backend>/
```

[CONTRIBUTING.md](CONTRIBUTING.md) lists the build dependencies and how to send a pull request.

## Help and contributing

- Questions and workflows: the [Fugue Discord](https://discord.gg/BFv8Qz6Nyv).
- Bugs and ideas: [issues](https://github.com/bmaltais/fugue/issues), or **Help > Report an issue** in the app.
- Templates, nodes and code are all welcome: see [CONTRIBUTING.md](CONTRIBUTING.md).

## License

MIT ([LICENSE](LICENSE)).

The icon and wordmarks use letterforms outlined from Fraunces (SIL OFL 1.1); see `share/brand/CREDITS.md`.

The PhotoCraft panel draws in Inter (SIL OFL 1.1; `share/fonts/LICENSE.inter`, `share/fonts/README.Inter.md`) with PhotoCraft's own
colours and sizes, generated from storytold/craft-libs (MIT; the notice is in `share/photocraft/craft-theme.json`).
