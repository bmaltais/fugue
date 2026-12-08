#!/usr/bin/env python3
"""Writes share/photocraft/craft-theme.json: the colours and sizes of PhotoCraft's own look, for Fugue's PhotoCraft panel only.

PhotoCraft draws with craft-libs' themes (storytold/craft-libs, MIT OR Apache-2.0). Their resolved values are in craft-libs'
test dumps, crates/theme/tests/dumps/tokens/<theme>-<mode>-standard-compact.txt: flat `key = value` lines, every token final.
This reads the dumps of the three themes PhotoCraft offers (artcraft, pro, studio; dark and light) at the craft-libs commit
PhotoCraft pins, applies PhotoCraft's own size overrides (its crates/ui-egui/src/app/sizes.json, the "all" and "compact" parts,
at a pinned PhotoCraft commit), and keeps the tokens the panel draws with (docs/photocraft-panel.md, "Look"). Both commits are
read with git show, never from a working copy, and both are recorded in the JSON, so a rerun gives the same file byte for byte.
Check that it still does (needs clones of both repos that have the pinned commits; no network):

    scripts/photocraft-theme.py --craft-libs ~/src/craft-libs --photocraft ~/github/photocraft
    git diff --exit-code share/photocraft/craft-theme.json

Rerun it with --rev and --photocraft-rev (and update the pins below) when PhotoCraft moves its craft-libs pin.

The dumps are craft-libs' test fixtures, not a promised format: a token this needs that a dump lacks stops the script.
Standard library only.
"""
import argparse
import json
import pathlib
import re
import subprocess
import sys

# PhotoCraft 0.24.3 (origin/main 17aa40df7e, Cargo.toml:15) pins craft-libs at this commit.
PINNED_REV = "f8b06067d2eaad5253971e5210f02a0081750147"
# The PhotoCraft commit whose sizes.json is read: the one above, 0.24.3.
PINNED_PHOTOCRAFT_REV = "17aa40df7e3ab18d390bfeebf89e92b11b7bc4d6"
SIZES_JSON = "crates/ui-egui/src/app/sizes.json"
THEMES = {"craft.artcraft": "artcraft", "craft.pro": "pro", "craft.studio": "studio"}
DUMP = "crates/theme/tests/dumps/tokens/{theme}-{mode}-standard-compact.txt"

# The colours the panel draws with, by craft's token name; the JSON names them in camel case (surface.panel: surfacePanel).
COLOURS = [
    "surface.background", "surface.canvas", "surface.panel", "surface.raised", "surface.sunken", "surface.control",
    "surface.knob", "surface.scrim",
    "text.normal", "text.muted", "text.faint", "text.disabled", "text.on_strong", "text.on_selected",
    "line.divider", "line.border", "line.control_edge", "line.outline", "line.frame", "line.focus", "line.knob_edge",
    "accent.solid", "accent.strong", "accent.strong_hover", "accent.strong_pressed", "accent.text",
    "state.hover", "state.pressed", "state.selected", "state.selected_hover", "state.disabled_fill", "state.text_selection",
] + [f"status.{tone}.{part}" for tone in ("good", "warn", "bad", "info") for part in ("fg", "bg", "border", "solid")]

# The sizes, in px at craft's 1x text (Fugue's text size 12), by the JSON's name. The same in every theme (checked).
SIZES = {
    "radiusControl": "shape.radius.control", "radiusSurface": "shape.radius.surface", "radiusWindow": "shape.radius.window",
    "gapInline": "space.gap.inline", "gapStack": "space.gap.stack", "gapItem": "space.gap.item", "gapSection": "space.gap.section",
    "padControl": "space.pad.control", "padRegular": "space.pad.regular",
    "control": "size.control.md", "button": "size.button", "panelHeader": "size.panel_header", "dockColumn": "size.dock.column",
    "groove": "size.groove", "strokeFocus": "stroke.focus", "dialogButton": "size.dialog.button",
    "iconSm": "size.icon.sm", "iconMd": "size.icon.md",
    "captionSize": "typography.caption.size", "captionLine": "typography.caption.line_height",
    "labelSize": "typography.label.size", "labelLine": "typography.label.line_height",
    "bodySize": "typography.body.size", "bodyLine": "typography.body.line_height",
    "titleSize": "typography.title.size", "titleLine": "typography.title.line_height",
    "monoSize": "typography.mono.size",
}


def camel(name):
    head, *rest = re.split(r"[._]", name)
    return head + "".join(part[:1].upper() + part[1:] for part in rest)


def commit(repo, rev):
    return subprocess.run(["git", "-C", str(repo), "rev-parse", f"{rev}^{{commit}}"], check=True, capture_output=True,
                          text=True).stdout.strip()


def show(repo, rev, path):
    return subprocess.run(["git", "-C", str(repo), "show", f"{rev}:{path}"], check=True, capture_output=True, text=True).stdout


def parse(text, where):
    tokens = {}
    for line in text.splitlines():
        if line.startswith("#") or " = " not in line:
            continue
        key, value = line.split(" = ", 1)
        tokens[key.strip()] = value.strip()
    if not tokens:
        sys.exit(f"{where}: no tokens")
    return tokens


def colour(value, where):
    # craft writes #rrggbbaa; Qt reads #rrggbb, or #aarrggbb with alpha.
    if not re.fullmatch(r"#[0-9a-f]{8}", value):
        sys.exit(f"{where}: {value} is not #rrggbbaa")
    return value[:7] if value[7:] == "ff" else "#" + value[7:] + value[1:7]


def number(value, where):
    try:
        n = float(value)
    except ValueError:
        sys.exit(f"{where}: {value} is not a number")
    return int(n) if n == int(n) else n


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--craft-libs", required=True, type=pathlib.Path, help="a craft-libs clone that has the pinned commit")
    parser.add_argument("--rev", default=PINNED_REV, help="the craft-libs commit PhotoCraft pins (default: %(default)s)")
    parser.add_argument("--photocraft", required=True, type=pathlib.Path,
                        help=f"a PhotoCraft clone that has the pinned commit (its {SIZES_JSON} is read)")
    parser.add_argument("--photocraft-rev", default=PINNED_PHOTOCRAFT_REV,
                        help="the PhotoCraft commit whose sizes.json is read (default: %(default)s)")
    parser.add_argument("--out", type=pathlib.Path,
                        default=pathlib.Path(__file__).resolve().parent.parent / "share/photocraft/craft-theme.json")
    args = parser.parse_args()

    rev = commit(args.craft_libs, args.rev)
    photocraft_rev = commit(args.photocraft, args.photocraft_rev)
    overrides = json.loads(show(args.photocraft, photocraft_rev, SIZES_JSON))
    override = {**overrides.get("all", {}), **overrides.get("compact", {})}

    themes, sizes = {}, None
    for theme_id, theme in THEMES.items():
        themes[theme_id] = {}
        for mode in ("dark", "light"):
            path = DUMP.format(theme=theme, mode=mode)
            tokens = parse(show(args.craft_libs, rev, path), path)
            tokens.update({key: str(value) for key, value in override.items()})
            missing = [key for key in COLOURS + list(SIZES.values()) if key not in tokens]
            if missing:
                sys.exit(f"{path}: no {', '.join(missing)}")
            themes[theme_id][mode] = {camel(key): colour(tokens[key], path) for key in COLOURS}
            these = {name: number(tokens[key], path) for name, key in SIZES.items()}
            if sizes is not None and these != sizes:
                sys.exit(f"{path}: its sizes differ from the other themes'")
            sizes = these

    notice = show(args.craft_libs, rev, "LICENSE-MIT").strip().splitlines()
    document = {
        "about": [
            "Generated by scripts/photocraft-theme.py; do not edit. PhotoCraft's look for Fugue's PhotoCraft panel only.",
            f"Colours and sizes from storytold/craft-libs at {rev} (crates/theme/tests/dumps/tokens/*-standard-compact.txt), "
            f"with the overrides of storytold/photocraft's {SIZES_JSON} at {photocraft_rev}. "
            "Colours are Qt's #rrggbb or #aarrggbb; sizes are px at text size 12.",
            "craft-libs is licensed under the MIT License or the Apache License 2.0; its MIT notice follows.",
        ] + notice,
        "rev": rev,
        "photocraftRev": photocraft_rev,
        "sizes": sizes,
        "themes": themes,
    }
    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_text(json.dumps(document, indent=1) + "\n")
    print(f"{args.out}: {len(COLOURS)} colours x {len(themes) * 2} themes, {len(sizes)} sizes, craft-libs {rev[:8]}")


if __name__ == "__main__":
    main()
