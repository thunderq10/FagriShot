"""Isolated launcher protocol fixture. This script uses only synthetic folders and files."""
import json
import os
from pathlib import Path
import sys
import time


state = Path(os.environ["LOCALAPPDATA"]) / "FagriShot"
state.mkdir(parents=True, exist_ok=True)
receipt = state / "fixture-receipt.json"
action, *args = sys.argv[1:]
paths = json.loads(receipt.read_text(encoding="utf-8")) if receipt.exists() else {"exefs": "", "romfs": ""}

if action == "status":
    print(json.dumps({**paths, "play_ready": receipt.is_file(), "locations_saved": receipt.is_file(), "build_available": True,
                      "exefs_present": bool(paths["exefs"]), "romfs_present": bool(paths["romfs"]),
                      "backup_ids": [], "settings": str(state), "saves": str(state / "saves"),
                      "logs": str(state / "logs"), "settings_warning": None}))
elif action == "build-and-prepare":
    assert len(args) == 4 and args[0] == "--exefs" and args[2] == "--romfs"
    assert Path(args[1]).is_dir() and Path(args[3]).is_dir()
    for i, phase in enumerate(("Checking game files", "Building game code", "Preparing shaders"), 1):
        print(f"[setup {i}/3] {phase}", flush=True)
        if i == 2 and (state / "pause").is_file():
            time.sleep(45)
        time.sleep(.1)
    receipt.write_text(json.dumps(dict(exefs=args[1], romfs=args[3])), encoding="utf-8")
elif action == "play":
    assert receipt.is_file()
    if args:
        assert args == ["--exefs", paths["exefs"], "--romfs", paths["romfs"]]
    print("Starting FagriShot.", flush=True)
    with (state / "plays.txt").open("a") as stream:
        print("fixture Play", file=stream)
elif action == "mods":
    # The site players share mods on, without the internet. File 8 takes long enough to be cancelled.
    request = json.loads(args[0]) if args else {}
    mod = {"id": 1, "name": "Shared mod", "author": "Someone", "version": "1", "likes": 2, "category": "QoL", "date": 1794620518, "picture": ""}
    listed = {"folder": str(state / "mods"), "enabled": True, "mods": []}
    if request.get("action") == "find":
        found = [mod] if request["page"] == 1 else [{**mod, "id": 2, "name": "Second page"}]
        listed = {"page": request["page"], "mods": [] if request["text"] else found, "more": request["page"] == 1 and not request["text"]}
    elif request.get("action") == "about":
        file = {"name": "a.zip", "size": 2048, "date": 1794620518, "note": "", "clean": True}
        listed = {**mod, "description": "Line one\nLine two", "files": [{**file, "id": 7, "kind": "files"}, {**file, "id": 8, "kind": "mixed"},
                                                                       {**file, "id": 9, "kind": "code"}, {**file, "id": 10, "kind": "files", "clean": False}]}
    elif request.get("action") == "download":
        for done in range(1, 5):
            print(f"[download] {done * 512} 2048", file=sys.stderr, flush=True)
            time.sleep(45 if request["file"] == 8 and done == 2 else .2)
        offer = {"id": ".", "name": "Shared mod", "version": "", "author": "", "description": "", "files": 1, "size": 2048, "code": False,
                 "in_game": 1, "loose": False, "installed": False}
        listed["offer"] = {"session": "0" * 16, "source": "a.zip", "offers": [offer]}
    print(json.dumps(listed))
elif action == "arabic-status":
    print(json.dumps({"enabled": False, "available": False, "message": "", "coverage": ""}))
else:
    raise SystemExit(f"Unexpected fixture action {action}")
