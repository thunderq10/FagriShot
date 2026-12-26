"""Find mods on GameBanana, where players of this game share them.

Nothing here runs until the player opens Find mods. Requests go to this one site and carry only what is asked for. A file
is downloaded only when GameBanana's own scan calls it clean, and it is used only when its checksum is right. It then goes
the same way as an archive the player picks: unpacked to a private place, checked, shown, and added on their word.
"""
from concurrent.futures import ThreadPoolExecutor
import hashlib
from html.parser import HTMLParser
from http.client import HTTPException
import json
from pathlib import Path
import re
import secrets
import shutil
import ssl
import sys
import time
from urllib.parse import quote, urlencode
import urllib.request

from .mod_files import whole
from .mods import other_game

SITE = "https://gamebanana.com"
GAME = 26274
PER_PAGE = 15
SORTS = {"popular": "Generic_MostLiked", "updated": "Generic_LatestModified", "newest": "Generic_Newest"}
PICTURES = "https://images.gamebanana.com/"
MAX_ANSWER, MAX_DOWNLOAD = 8 * 1024**2, 4 * 1024**3
SHOWN_FILES = 12


class Text(HTMLParser):
    """The words of a description, without its markup."""

    def __init__(self):
        super().__init__(convert_charrefs=True)
        self.parts, self.hidden = [], 0

    def handle_starttag(self, tag, attrs):
        self.hidden += tag in ("script", "style")
        if tag in ("br", "p", "div", "ul", "ol", "tr", "h1", "h2", "h3", "h4"):
            self.parts.append("\n")
        elif tag == "li":
            self.parts.append("\n• ")

    def handle_endtag(self, tag):
        self.hidden = max(self.hidden - (tag in ("script", "style")), 0)
        if tag in ("p", "h1", "h2", "h3", "h4", "ul", "ol"):
            self.parts.append("\n")

    def handle_data(self, data):
        if not self.hidden:
            self.parts.append(data)


def plain(html, limit):
    reader = Text()
    reader.feed(str(html or ""))
    reader.close()              # Without it, text that ends like "Q&A" is still waiting for the rest of a character code.
    lines = (" ".join(line.split()) for line in "".join(reader.parts).splitlines())
    text = whole(re.sub(r"\n{3,}", "\n\n", "\n".join(lines)).strip())
    return text if len(text) <= limit else text[:limit].rsplit(" ", 1)[0] + " …"


class SecureRedirects(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, request, answer, code, message, headers, target):
        if not target.lower().startswith("https://"):
            raise ValueError("GameBanana sent the download to an insecure address. Nothing was downloaded.")
        return super().redirect_request(request, answer, code, message, headers, target)


def connect(address):
    context = ssl.create_default_context()
    context.verify_flags &= ~ssl.VERIFY_X509_STRICT         # as in updates.py: chain and host name are still checked
    opener = urllib.request.build_opener(urllib.request.HTTPSHandler(context=context), SecureRedirects)
    return opener.open(urllib.request.Request(address, headers={"User-Agent": "FagriShot"}), timeout=30)


def fetch(path):
    try:
        with connect(f"{SITE}/apiv11/{path}") as answer:
            data = answer.read(MAX_ANSWER + 1)
    except (OSError, HTTPException) as exc:
        raise ValueError("Could not reach GameBanana. Check your connection and try again.") from exc
    if len(data) > MAX_ANSWER:
        raise ValueError("GameBanana sent an answer that is too large.")
    return data.decode("utf-8", "replace")


def ask(path):
    text = fetch(path)
    try:
        answer = json.loads(text)
    except (ValueError, RecursionError) as exc:
        raise ValueError("GameBanana sent an answer that FagriShot cannot read. Try again later.") from exc
    if not isinstance(answer, dict):
        raise ValueError("GameBanana sent an answer that FagriShot cannot read. Try again later.")
    return answer


def word(value, limit=80):
    return whole(" ".join(value.split())[:limit]) if isinstance(value, str) else ""


def count(value):
    return value if isinstance(value, int) and value > 0 else 0


def summary(record):
    """One mod of a list, or None for one that is not shown: replaced by its author, or with a content warning."""
    try:
        return _summary(record)
    except (AttributeError, IndexError, KeyError, TypeError):
        return None             # One odd record does not take the others with it.


def _summary(record):
    if not isinstance(record, dict) or not count(record.get("_idRow")) or not word(record.get("_sName")):
        return None
    if record.get("_bIsObsolete") or record.get("_bHasContentRatings") or record.get("_aContentRatings"):
        return None
    if record.get("_sInitialVisibility", "show") != "show":
        return None
    images = (record.get("_aPreviewMedia") or {}).get("_aImages") or [{}]
    picture = f"{images[0].get('_sBaseUrl')}/{images[0].get('_sFile220') or images[0].get('_sFile')}"
    return {"id": record["_idRow"], "name": word(record["_sName"]), "author": word((record.get("_aSubmitter") or {}).get("_sName"), 60),
            "version": word(record.get("_sVersion"), 30), "likes": count(record.get("_nLikeCount")),
            "category": word((record.get("_aRootCategory") or record.get("_aCategory") or {}).get("_sName"), 40),
            "date": max(count(record.get(k)) for k in ("_tsDateUpdated", "_tsDateModified", "_tsDateAdded")),
            "picture": picture if picture.startswith(PICTURES) and re.fullmatch(r"[A-Za-z0-9:/._-]+", picture) else ""}


def find(page=1, sort="popular", text=""):
    text = word(text, 60)
    page = min(max(count(page), 1), 500)
    if text:
        answer = ask("Util/Search/Results?" + urlencode({"_nPerpage": PER_PAGE, "_nPage": page, "_idGameRow": GAME, "_sModelName": "Mod",
                     "_sOrder": "date" if sort in ("updated", "newest") else "best_match", "_sSearchString": text}, quote_via=quote))
    else:
        answer = ask("Mod/Index?" + urlencode({"_nPerpage": PER_PAGE, "_nPage": page, "_aFilters[Generic_Game]": GAME,
                                               "_sSort": SORTS.get(sort, SORTS["popular"])}))
    records = answer.get("_aRecords") if isinstance(answer.get("_aRecords"), list) else []
    state = answer.get("_aMetadata") if isinstance(answer.get("_aMetadata"), dict) else {}
    return {"page": page, "mods": [m for m in map(summary, records) if m], "more": bool(records) and state.get("_bIsComplete") is False}


def kind(listing, name, game=()):
    """What FagriShot can do with an archive, told from the names in it: files, mixed, code or unknown."""
    if Path(name).suffix.lower() not in (".zip", ".7z", ".rar"):
        return "unknown"
    names = [line.strip().replace("\\", "/").lower() for line in listing.splitlines() if line.strip()]
    inside = [parts for parts in (n.split("/") for n in names) if not any(map(other_game, parts))]
    files = any("romfs" in parts[:-1] for parts in inside)
    if not files and game:
        # Packed without its romfs folder, as mods.loose_content accepts.
        files = any(parts[i] in game for parts in inside for i in range(min(len(parts) - 1, 4))) and not any("exefs" in p for p in inside)
    code = any("exefs" in parts[:-1] or parts[-1].endswith((".ips", ".pchtxt", ".dll", ".nso", ".nsp")) for parts in inside)
    return "mixed" if files and code else "files" if files else "code" if code else "unknown"


def clean(file):
    return file.get("_sAvResult") == "clean" and file.get("_sAnalysisResult") == "ok"


def files_of(profile):
    listed = profile.get("_aFiles") if isinstance(profile.get("_aFiles"), list) else []
    return [f for f in listed if isinstance(f, dict) and count(f.get("_idRow")) and word(f.get("_sFile")) and not f.get("_bIsArchived")]


def about(mod, game=()):
    profile = ask(f"Mod/{int(mod)}/ProfilePage")
    shown = summary(profile)
    if shown is None:
        raise ValueError("This mod is no longer offered. Open its page on GameBanana to see why.")
    files = files_of(profile)[:SHOWN_FILES]

    def listing(file):
        try:
            return fetch(f"File/{file['_idRow']}/RawFileList") if file.get("_bHasContents", True) else ""
        except ValueError:
            return ""

    with ThreadPoolExecutor(4) as pool:
        lists = list(pool.map(listing, files))
    return {**shown, "description": plain(profile.get("_sText"), 3000), "files": [
        {"id": f["_idRow"], "name": word(f["_sFile"], 120), "size": count(f.get("_nFilesize")), "date": count(f.get("_tsDateAdded")),
         "note": plain(f.get("_sDescription"), 200), "kind": kind(names, f["_sFile"], game), "clean": clean(f)}
        for f, names in zip(files, lists)]}


def facts(profile):
    """What the page says about a mod, in the form of a mod.json."""
    shown = summary(profile) or {}
    return {"name": shown.get("name", ""), "version": shown.get("version", ""), "author": shown.get("author", ""),
            "description": plain(profile.get("_sDescription"), 600)}


def download(folder, mod, file_id, progress=lambda done, size: None):
    """Download one file of a mod below folder. Returns its path, which the caller removes, and what the page says."""
    profile = ask(f"Mod/{int(mod)}/ProfilePage")
    file = next((f for f in files_of(profile) if f["_idRow"] == int(file_id)), None)
    if file is None:
        raise ValueError("This file is no longer offered. Open the mod again to see what is there now.")
    if not clean(file):
        raise ValueError("GameBanana has not confirmed that this file is clean. Nothing was downloaded.")
    size, wanted = count(file.get("_nFilesize")), str(file.get("_sMd5Checksum") or "").lower()
    if not re.fullmatch(r"[0-9a-f]{32}", wanted):
        raise ValueError("GameBanana gives no checksum for this file. Nothing was downloaded.")
    if size > MAX_DOWNLOAD:
        raise ValueError(f"The file is larger than {MAX_DOWNLOAD // 1024**3} GB. Nothing was downloaded.")
    folder.mkdir(parents=True, exist_ok=True)
    if shutil.disk_usage(folder).free < 3 * size:
        raise ValueError("There is not enough space on the drive for this mod. Nothing was downloaded.")
    name = re.sub(r"[^A-Za-z0-9._-]+", "_", Path(file["_sFile"]).name)[-100:].lstrip(".-") or "mod.zip"
    target = folder / secrets.token_hex(8) / name
    target.parent.mkdir()
    digest, done, shown = hashlib.md5(usedforsecurity=False), 0, 0.0
    try:
        with connect(f"{SITE}/dl/{int(file_id)}") as answer, target.open("xb") as out:
            while block := answer.read(256 * 1024):
                done += len(block)
                if done > max(size, 1):
                    raise ValueError("The download is larger than GameBanana says. Nothing was added.")
                digest.update(block)
                out.write(block)
                if time.monotonic() - shown > 0.2:
                    shown = time.monotonic()
                    progress(done, size)
        if digest.hexdigest() != wanted:
            raise ValueError("The download is damaged. Try again.")
        progress(done, size)
        return target, facts(profile)
    except (OSError, HTTPException) as exc:
        shutil.rmtree(target.parent, ignore_errors=True)
        raise ValueError("The download stopped. Check your connection and the free space on your drive, then try again.") from exc
    except BaseException:
        shutil.rmtree(target.parent, ignore_errors=True)
        raise


def report(done, size):
    """The launcher reads these lines while the download runs."""
    print(f"[download] {done} {size}", file=sys.stderr, flush=True)
