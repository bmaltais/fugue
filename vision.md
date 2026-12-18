# vision.md: bmaltais/fugue

Approved by AstroPepe on 2026-12-17. Written 2026-12-17 from the repo's README, AGENTS.md, CONTRIBUTING.md,
docs list, open issues, the last 40 merged PRs, CI, labels, and the related bmaltais/fugue-workflows repo. Lines marked
**[guess]** are inferred, not stated in the repo.

## Purpose

Fugue is a node-based app for local AI workflows on Linux, written in C++ and Qt Quick (primary target: Arch Linux /
Omarchy). You wire steps (a prompt, a picture, an edit, a clip, a song) into a graph and run it. It runs on your own
computer by default; pictures and prompts stay there unless you say yes, once per service. When a model needs more
GPU, nodes can run on another machine over ssh, a paired helper, or a rented RunPod GPU. It is a v0.1 test release.
"Made by AI for humans": over 99% of the code is written by AI agents (Claude); the owner designs, decides, reviews
and tests.

## Principles (from the repo)

1. **Local first, private by default.** Nothing downloads or leaves the machine without the person's yes
   (Get ready sheet, consent per cloud service).
2. **Templates are the way in**, bundled from fugue-workflows (a submodule) and refreshed online without a release.
3. **Nodes and packs are programs** in any language speaking JSON over stdin/stdout, described by `node.json`;
   contributors need not touch C++.
4. **The spec is the truth.** `docs/spec.md` describes the behaviour Fugue has; change it in the same change as the
   behaviour. A new user-visible string goes in `src/i18n/en.json`.
5. **UI follows `docs/ui-ergonomics.md`** (updated in the same change); `docs/canvas-look.md` and the spec keep the
   look and behaviour. UI changes need screenshots, light and dark if colours changed.
6. **Tests are fast and honest** (`docs/testing.md`): about 5 s per file, about a minute for the suite; wait on
   conditions, never fixed sleeps; never raise a timeout to pass; a flaky test is fixed or deleted, never re-run until
   green; tests never open a window on the desktop or write real data. `bin/test` runs before a PR, and the whole
   `bin/test` before a merge.
7. **PRs:** one topic each; for something big (a new node type, a new view, a file format or spec change) open an
   issue first; say what was verified and what was not; say why if a test is deleted.
8. **RunPod:** only the v2 REST API (owner, 2026-11-28).
9. **Measured before offered:** performance options are measured first (for example #1141).
10. Small fixes, doc changes, templates and nodes need no asking first (CONTRIBUTING).

## In scope

- The canvas and window UI, nodes (built-in and packs), groups, apps made from workflows, masking, canvases, 3D/splat
  nodes, video, audio.
- The engine and generation helper (stable-diffusion.cpp with Fugue's patch; CUDA, Vulkan, CPU).
- Run elsewhere: ssh hosts, paired helpers, RunPod; the mesh and remote-runner epics (#203, #651) are open plans.
- Packaging and install: Arch packages, AppImage, `install.sh`, release signatures.
- PhotoCraft companion panel (#847).
- Sandboxing pack programs (#731) is an open epic.

## Out of scope / boundaries

- Sending data to cloud services without per-service consent.
- Bundling models in the repo, or redistributing models or pictures without the right to.
- Changing the file format or spec without an agreed issue.
- RunPod APIs other than v2 REST.
- **[guess]** Platforms beyond Linux as a first-class target until the remote-runner epic (#651) decides it.

## What triage found (facts that shape the rules)

- **No outside contributors yet:** all PRs and issues are by bmaltais.
- 9 open issues, all owner-written epics or features; 0 open PRs. Last push Dec 10, 7:20 PM ET.
- CI: the `CI` workflow's `ci-ok` is the check to watch (CONTRIBUTING). On the owner's own PRs the fast lane is
  skipped and `ci-ok` succeeds; fork PRs run the fast lane only after a maintainer approves. Heavy builds run on
  release, weekly, or when their build files change.
- A PR that changes `.github/` is reviewed by hand before its runs are approved.
- `main` is **not protected**.
- Labels include `type: feature`, `type: docs`, `type: research`, `type: spike`, `later`, `owner: bernard`, model
  labels, and workflow labels.
- Templates live in fugue-workflows and are pinned as the `templates` submodule; bumping that pin changes what ships.

## Safe to auto-merge

Only when **every** condition holds:

1. Not a draft; no WIP / DO NOT MERGE / hold in title or body.
2. Not labelled `in-progress` or `later`; does not touch in-flight owner or agent work. **[guess]**
3. Up to date with `main`, mergeable, no conflicts.
4. `ci-ok` is `success` on the head commit, and no check run on the head is `failure`, `cancelled` or
   `action_required`. Skipped fork lanes are fine only if `ci-ok` is success.
5. The PR says what it verified (CONTRIBUTING asks for this).
6. Small: at most about 150 changed lines and 10 files, excluding the submodule pointer and generated files. **[guess]**
7. One topic, and one of:
   - **Docs or typo fixes** in `docs/`, README, comments, with no behaviour or spec change.
   - **Tests only:** new or fixed tests, test reliability fixes (for example #1115, #1069, #1071), as long as no test is
     deleted without a reason, no timeout is raised, and nothing is skipped.
   - **A small bug fix** that restores behaviour the spec or docs already describe, with a regression test and no
     user-visible default change.
   - **Compiler, qmllint or test warning fixes** in files already touched.
   - **Dependency or action patch bumps** with the same licence and no packaging change. **[guess]**
8. Nothing in "Always escalate".

After merging, post a short, polite thank-you signed `— AstroPepe's first mate`.

## Always escalate to the maintainer

- **New features:** new nodes, node versions that change behaviour, new views, panels, apps, model families
  (for example Ideogram 4.6, #1125), engine syncs with upstream (#1127).
- **UI or UX changes** (canvas, menus, dialogs, look), which need screenshots and the ergonomics doc.
- **Architecture, file format, spec or node protocol changes.**
- **Security, privacy, consent, sandbox, network, credentials, read/write roots** (for example #1097 changed a
  default read root), pack install/trust.
- **CI, workflows, packaging, install, release, helper builds, submodule pins** (`templates`, `photocraft`), and
  `.github/` changes.
- **License** changes and third-party licence or credit files.
- **Large diffs**, refactors, deletions of code or tests.
- **Failing, cancelled, missing or unapproved CI.**
- Drafts, WIP, and the owner's own working PRs. **[guess: the owner merges their own PRs]**
- Anything unclear.

## Issues

- Triage may comment and label (`bug`, `enhancement`, `documentation`, `question`, `duplicate`, `type: *`).
- Triage **never closes an issue**; closing or deciding what to build is a queued decision for the owner.

## Relationship to bmaltais/fugue-workflows

fugue-workflows holds the templates bundled here as `templates/`. A merge there reaches every Fugue user within
hours through the template feed, and its CONTRIBUTING says a maintainer looks at each template and a person reads
each submission PR before merge. See fugue-workflows.md.
