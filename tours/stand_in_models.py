#!/usr/bin/env python3
"""tours/stand_in_models.py TEMPLATES_DIR [ID...]: tiny stand-ins for the models the templates name, in the sandbox's model folder.

For a tour on a machine with no GPU and no models (tours/lib.sh, tour_stand_in). A file holds a few bytes; Fugue's hash memo
(state/fugue/hashes.json) is told it has the hash the template wants, so the template counts as ready, as it does when
bin/verify-templates (fugue-workflows) runs one. Only ever run with the sandbox's XDG_* set: it writes under them.
"""
import json
import os
import pathlib
import sys

FOLDERS = {"upscale-model": "upscale_models", "seedvr2-model": "seedvr2", "seedvr2-vae": "seedvr2_vae", "vggt-model": "vggt",
           "vggt-weights": "vggt"}


def main():
    root = pathlib.Path(sys.argv[1])
    wanted = sys.argv[2:] or sorted(p.name for p in root.iterdir() if (p / "workflow.fugue").is_file())
    data = pathlib.Path(os.environ["XDG_DATA_HOME"]) / "fugue" / "models"
    state = pathlib.Path(os.environ["XDG_STATE_HOME"]) / "fugue" / "hashes.json"
    files = {}
    for ident in wanted:
        flow = json.loads((root / ident / "workflow.fugue").read_text(encoding="utf-8"))
        for model in flow.get("requires", {}).get("models", []):
            kind = model["resource"].split("/")[-1]
            path = (data / FOLDERS.get(kind, kind) / model["name"]).resolve()
            if data.resolve() not in path.parents:
                raise SystemExit(f"a model name leaves the models folder: {model['name']}")
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(f"stand-in for {model['hash']}".encode())
            info = path.stat()
            files[str(path)] = {"size": info.st_size, "mtime_ns": info.st_mtime_ns, "hash": model["hash"]}
    state.parent.mkdir(parents=True, exist_ok=True)
    state.write_text(json.dumps({"fugue-hashes": 1, "files": files}))


main()
