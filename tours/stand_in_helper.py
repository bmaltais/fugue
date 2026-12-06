#!/usr/bin/env python3
"""A stand-in for fugue-helper in a tour (FUGUE_HELPER names it): the tests' fake helper (tests/helper_support/fake_fugue_helper.cpp, built
as fake_fugue_helper) with the picture it writes swapped for FAKE_PREVIEW_PNG, so a finished run shows the template's own preview
and not a gray square. The two speak the helper's line protocol over stdio, so this only relays it, and touches a job's image.png when
the job is done. FAKE_HELPER_BIN names the fake helper.
"""
import json
import os
import shutil
import subprocess
import sys
import threading

child = subprocess.Popen([os.environ["FAKE_HELPER_BIN"], *sys.argv[1:]], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True, bufsize=1)
dirs = {}  # submit id -> its output_dir, then job -> output_dir
preview = os.environ.get("FAKE_PREVIEW_PNG", "")


def relay_in():
    for line in sys.stdin:
        try:
            message = json.loads(line)
            if message.get("op") == "submit" or "output_dir" in message:
                dirs[message.get("id")] = message.get("output_dir")
        except ValueError:
            pass
        child.stdin.write(line)
        child.stdin.flush()
    child.stdin.close()


threading.Thread(target=relay_in, daemon=True).start()
for line in child.stdout:
    try:
        message = json.loads(line)
        if message.get("job") and message.get("id") in dirs:
            dirs[message["job"]] = dirs[message["id"]]
        if message.get("state") == "done" and dirs.get(message.get("job")) and preview:
            picture = os.path.join(dirs[message["job"]], "image.png")
            if os.path.isfile(picture):
                shutil.copyfile(preview, picture)
    except (ValueError, OSError):
        pass
    sys.stdout.write(line)
    sys.stdout.flush()
sys.exit(child.wait())
