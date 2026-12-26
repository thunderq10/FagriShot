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
plays = (state / "plays.txt").read_text().splitlines() if (state / "plays.txt").is_file() else []

if action == "status":
    print(json.dumps({**paths, "play_ready": receipt.is_file(), "locations_saved": receipt.is_file(), "build_available": True,
                      "exefs_present": bool(paths["exefs"]), "romfs_present": bool(paths["romfs"]),
                      # Every start of the game makes one.
                      "backup_ids": [f"202611{day:02}T102006838211Z-78a53bb3" for day in range(1, len(plays) + 1)], "settings": str(state), "saves": str(state / "saves"),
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
    # The checks before the game report to the launcher. A graphics driver may add something that is not UTF-8.
    sys.stdout.buffer.write(b"Checking the selected ExeFS and RomFS.\n\xff from a driver\n")
    sys.stdout.flush()
    while (state / "slow").is_file():
        time.sleep(.05)
    if (state / "broken").is_file():
        raise SystemExit("FagriShot: A complete game build is required. Choose Build game code in the launcher.")
    print("Starting FagriShot.", flush=True)
    with (state / "plays.txt").open("a") as stream:
        print("fixture Play", file=stream)
elif action == "mods":
    # The site players share mods on, without the internet. File 8 takes long enough to be cancelled.
    request = json.loads(args[0]) if args else {}
    mod = {"id": 1, "name": "Shared mod", "author": "Someone", "version": "1", "likes": 2, "category": "QoL", "date": 1794620518, "picture": ""}
    installed = {"id": "Installed", "name": "Installed", "version": "", "author": "", "description": "x" * 300, "on": True, "files": 1, "size": 1, "code": False,
                 "in_game": 1, "picture": None, "page": None, "arabic_files": 0, "combined": 0, "replaced": []}
    if request.get("action") == "remove":
        assert request["id"] == "Installed"
        (state / "removed").touch()
    listed = {"folder": str(state / "mods"), "enabled": True, "mods": [] if (state / "removed").is_file() else [installed]}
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
                 "in_game": 1, "installed": False}
        listed["offer"] = {"session": "0" * 16, "source": "a.zip", "offers": [offer]}
    print(json.dumps(listed))
elif action == "updates":
    newer = (state / "newer").is_file()
    print(json.dumps({"current": "1.0.0", "latest": "9.9.9" if newer else "1.0.0", "newer": newer, "published": "2026-12-26", "size": 4_000_000, "installable": True}))
elif action == "update-prepare":
    # The window is closed during the first download, the second one is cancelled, the third is refused and the fourth is ready.
    turn = len(list(state.glob("update-*")))
    (state / f"update-{turn}").touch()
    for step, done in (("download", 1), ("download", 2), ("check", 0), ("unpack", 3), ("test", 0)):
        print(f"[update] {step} {done * 1_000_000} {4_000_000 if done else 0}", file=sys.stderr, flush=True)
        time.sleep(45 if turn < 2 and done == 2 else .4)
        if turn == 2 and step == "check":
            raise SystemExit("FagriShot: The download is damaged. Try again.")
    print(json.dumps({"version": "9.9.9"}))
elif action == "update-finish":
    area = Path(__file__).resolve().parents[1] / ".update"
    exchanged = (area / "plan.json").is_file() and not (area / "new/FagriShotLauncher.exe").exists()
    failed = area / "failed.txt"
    print(json.dumps({"updated": "9.9.9", "previous": "1.0.0", "kept": ""} if exchanged else {"failed": failed.read_text("utf-8")} if failed.is_file() else {}))
elif action == "arabic-status":
    print(json.dumps({"enabled": False, "available": False, "message": "", "coverage": ""}))
else:
    raise SystemExit(f"Unexpected fixture action {action}")
