"""Stage the opt-in Arabic text preview from the player's verified US-English resources."""
from contextlib import contextmanager
import hashlib
import json
from functools import lru_cache
from pathlib import Path
import re
import secrets
import stat
import unicodedata

from .build import sha
from .arabic_campaign import Campaign, ELIGIBLE_LABELS, FORMAT_ONLY, SOURCE_LABELS
from .arabic_font import ARABIC_SCRIPT
from .localization import write_override_tables
from .mod_files import delete
from .storage import build_lock, check_separation, move, write_json

_LISTED = ("fagrishot/arabic_data/", "fagrishot/arabic_art/", "fonts/DejaVuSans.ttf")


def incomplete(name):
    return ValueError(f"The file {Path(name).name} is missing or damaged. Extract the complete FagriShot ZIP again.")


def listed(root):
    """{path: SHA-256} of the Arabic files in this player package. None in a source checkout, which has no such list."""
    package = root / "player-package.json"
    try:
        files = json.loads(package.read_bytes())["files"]
        return {name: digest for name, digest in files.items() if name.startswith(_LISTED)}
    except FileNotFoundError:
        return None
    except (OSError, ValueError, KeyError, TypeError, AttributeError) as exc:
        raise incomplete(package) from exc


def check_files(root):
    """Compare the Arabic files of a player package with its list, so that all kinds of damage give the same message."""
    for name, digest in (listed(root) or {}).items():
        try:
            intact = sha(root / name) == digest
        except OSError:
            intact = False
        if not intact:
            raise incomplete(name)


def assets(root):
    package = root / "fagrishot"
    catalogs = sorted((package / "arabic_data").glob("*.json"))
    names = listed(root)
    if names is not None:
        # The others are left from an older version: the player extracted this one over it.
        catalogs = [p for p in catalogs if "fagrishot/arabic_data/" + p.name in names]
    faces = [root / path for path in ("fonts/DejaVuSans.ttf", "runtime/assets/fonts/DejaVuSans.ttf",
                                      "runtime-bin/fonts/DejaVuSans.ttf")]
    face = next((p for p in faces if p.is_file()), faces[0])
    return catalogs, face


def campaign_tables(root):
    names, folder = listed(root), "fagrishot/arabic_data/campaign/"
    return Campaign(root / folder, None if names is None else {n.removeprefix(folder) for n in names if n.startswith(folder)})


def catalog_data(paths):
    result = {}
    for path in paths:
        document = json.loads(path.read_bytes())
        for name, entries in document.items():
            grouped = result.setdefault(name, {})
            if grouped.keys() & entries.keys():
                raise ValueError(f"The Arabic preview contains duplicate labels in {name}.")
            grouped.update(entries)
    return result


def _preference(settings):
    try:
        data = json.loads((settings / "arabic.json").read_bytes())
    except FileNotFoundError:
        return False, ""
    except ValueError:
        data = None
    if not isinstance(data, dict) or data.get("schema") != 1 or type(data.get("enabled")) is not bool:
        return False, "Could not read your Arabic preview preference. The preview is off."
    return data["enabled"], ""


def enabled(settings):
    return _preference(settings)[0]


def status(settings, root):
    from .localization_art import TUTORIAL_RECIPE, tutorial_art_outputs
    from .localization_logo import logo_outputs

    active, warning = _preference(settings)
    try:
        check_files(root)
    except ValueError as exc:
        # The switch still shows what is set, and the player can turn it off.
        return {"enabled": active, "available": False, "coverage": "", "message": str(exc)}
    catalogs, face = assets(root)
    reviewed = catalog_data(catalogs)
    format_only = sum(len(entries.keys() & FORMAT_ONLY.get(name, set())) for name, entries in reviewed.items())
    count = sum(map(len, reviewed.values())) - format_only
    campaign = campaign_tables(root)
    drafted = sum(e["entries"] for e in campaign.files.values())
    for name in reviewed.keys() & campaign.files.keys():
        merged = campaign.merged(name, reviewed[name])
        drafted -= len(reviewed[name]) + campaign.files[name]["entries"] - len(merged)
    total = count + drafted
    if total > ELIGIBLE_LABELS:
        raise ValueError("Arabic text coverage exceeds the verified game inventory.")
    builders = ("arabic_font.py", "localization.py", "localization_flow.py", "localization_art.py", "localization_layout.py",
                "localization_logo.py")
    available = bool(total and face.is_file() and all((root / "fagrishot" / p).is_file() for p in builders))
    illustrations = len(tutorial_art_outputs(root)) if (root / TUTORIAL_RECIPE).is_file() else 1
    return {"enabled": active, "available": available, "source_labels": SOURCE_LABELS, "eligible": ELIGIBLE_LABELS,
            "covered": total, "reviewed": count, "machine_draft": drafted, "remaining": ELIGIBLE_LABELS - total,
            "reviewed_dynamic_formats": format_only,
            "tutorial_images": illustrations, "title_logo": bool(logo_outputs(root)),
            "coverage": "Play with Arabic text throughout the game (Experimental feature)",
            "message": warning if available else "This installation is missing the Arabic preview catalog, font or font builder."}


def set_enabled(settings, root, value):
    with build_lock(settings / "save.lock"):
        if value and not (state := status(settings, root))["available"]:
            raise ValueError(state["message"])
        write_json(settings / "arabic.json", {"schema": 1, "enabled": value})
        return status(settings, root)


def translate(catalog, visual_text):
    changes, hashes, glyphs = {}, {}, set()
    contextual = set()
    def shape(segment):
        visual = visual_text(segment)
        glyphs.update(c for c in visual if ord(c) > 127 and unicodedata.name(c, "").startswith("ARABIC"))
        return visual
    for name, entries in catalog.items():
        changes[name], hashes[name] = {}, {}
        for label, entry in entries.items():
            hashes[name][label] = entry["source_sha256"]
            written = entry["parts"] + [s for choices in entry.get("choices", {}).values() for s in choices]
            # A notice, grade, sign or number kept in Latin is not an Arabic sentence. Setting it
            # as a right-to-left paragraph would move its symbols to the other end of the line.
            keep = "argument_order" not in entry and not any(map(ARABIC_SCRIPT.search, written))
            place = (lambda segment: segment) if keep else shape
            change = {"parts": [place(s) for s in entry["parts"]]}
            if "choices" in entry:
                change["choices"] = {k: [place(s) for s in choices] for k, choices in entry["choices"].items()}
            if "argument_order" in entry:
                change["argument_order"] = entry["argument_order"]
            if entry.get("flow") == "auto":
                # Collect glyphs above. The source-aware formatter shapes the whole template after placing its controls.
                change["flow"] = "auto"
                change["parts"] = entry["parts"]
                if "choices" in entry:
                    change["choices"] = entry["choices"]
                for segment in entry["parts"]:
                    contextual.update(c for c in segment if "\u0621" <= c <= "\u06ff" and unicodedata.category(c) == "Lo")
            changes[name][label] = change
    if contextual:
        # Inline color changes can split letters that still join visually when the guest renders the line.
        for c in contextual:
            shape(f"{c} ب{c} {c}ب ب{c}ب")
        if "ل" in contextual:
            for alef in contextual.intersection("آأإا"):
                shape(f"ل{alef} بل{alef}")
    return changes, hashes, glyphs


def wrap_draft(text, source, advances, visual):
    """Wrap generated prose to its original multiline width before applying bidirectional layout."""
    if "\n" not in source or not text.strip():
        return text
    default = advances.get("?", 1)
    def width(string):
        return sum(advances.get(c, default) for c in string)
    def paragraph(original, translated):
        budget = max((width(line) for line in original.splitlines()), default=0)
        words = list(re.finditer(r"\S+", translated))
        if not budget or len(words) < 2:
            return translated
        # Keep whitespace at control boundaries and never split a name or join Arabic across a line break.
        result = [translated[:words[0].start()], words[0].group()]
        used = width(visual(words[0].group()))
        for last, word in zip(words, words[1:]):
            between = translated[last.end():word.start()]
            amount = width(visual(word.group()))
            if "\n" in between or used + width(between) + amount > budget:
                result.extend(("\n", word.group()))
                used = amount
            else:
                result.extend((between, word.group()))
                used += width(between) + amount
        result.append(translated[words[-1].end():])
        return "".join(result)

    # The generator preserves paragraph separators. Each paragraph has its own source budget.
    split = r"(\n[ \t]*\n(?:[ \t]*\n)*)"
    originals, translations = re.split(split, source), re.split(split, text)
    if len(originals) != len(translations):
        raise ValueError("An Arabic campaign entry changed its original paragraph breaks.")
    return "".join(t if i % 2 else paragraph(originals[i], t) for i, t in enumerate(translations))


_OBJECT = "\ufffc"
_BREAK = re.compile(r"\n[ \t]*\n(?:[ \t]*\n)*")
# A function word left at the end of a line is separated from the word it governs.
_LEADING_WORDS = frozenset(
    "و ف ثم أو أم بل لكن في من عن إلى على مع عند بين حتى منذ قبل بعد دون غير أن إن لأن كأن لا ما لم لن قد هل يا كل أي "
    "هذا هذه ذلك تلك الذي التي الذين إذا لو كي إلا حين حيث كما كيف ليس أليس بعض مثل نحو فوق تحت حول ضمن ضد أمام خلف خلال "
    "أثناء طوال عبر سوى لدى بلا بما مما فيما عما بأن بكل بهذا بهذه أيها أيتها أما إما لعل ليت لما".split())
# The first letter of a stutter, as in «ح... حسنا», stays with the word it repeats.
_STUTTER = re.compile("[«\"(]?[\u0621-\u064a]\\.\\.\\.")
_SENTENCE_END, _PAUSE = re.compile("[.!?؟…][»\")]*$"), re.compile("[.!?؟…،؛:][»\")]*$")


def leads(word, before=""):
    """Whether a word belongs to what follows it.

    It does as a function word, also with «و» or «ف» before it, as in «ولا», and as the first word of a
    sentence or clause that goes on.
    """
    return (word in _LEADING_WORDS or word[:1] in ("و", "ف") and word[1:] in _LEADING_WORDS
            or any(end.search(before) and not end.search(word) for end in (_SENTENCE_END, _PAUSE)))


def _flatten(source_parts, texts, advances, visual):
    """Join a message into one logical string and record the width of each inline object.

    A palette change draws nothing and does not interrupt joining. A controller
    icon, a substituted value and a singular/plural choice each occupy the line.
    Returns the string, the (part, offset) owner of each character, the object
    widths in logical order, the measuring function and the highlight each
    character belongs to (None outside a highlight).
    """
    from .localization import _choice_texts
    from .localization_flow import _kind

    default = advances.get("?", 1)

    def width(string):
        return sum(advances.get(c, default) for c in string)

    nominal = 4 * advances.get("0", default)
    flat, owners, objects, spans = [], [], [], []
    replacements = iter(texts)
    index = -1
    span, opened = None, 0
    for part in source_parts:
        if isinstance(part, str):
            index += 1
            text = next(replacements)
            if _OBJECT in text:
                raise ValueError("Unexpected inline object character in translated text.")
            flat.extend(text)
            owners.extend((index, offset) for offset in range(len(text)))
            spans.extend([span] * len(text))
            continue
        control = part.startswith((b"\x0e", b"\x0f"))
        kind = _kind(part)
        if kind in ("color", "reset"):
            opened += kind == "color"
            span = opened if kind == "color" else None
            continue
        if kind == "directive" or (kind == "unknown" and control):
            continue
        options = _choice_texts(part) if control else None
        if options is not None:
            amount = max(width(visual(option)) for option in options)
        elif control:
            amount = nominal
        else:
            amount = width(part.decode("utf-8", "replace"))
        flat.append(_OBJECT)
        owners.append(None)
        objects.append(amount)
        spans.append(span)
    return "".join(flat), owners, objects, width, spans


def _measure(text, objects, width, visual):
    """Displayed width of a fragment. Its inline objects are consumed in logical order."""
    total = 0
    for i, run in enumerate(text.split(_OBJECT)):
        if i:
            total += objects.pop(0)
        if run:
            total += width(visual(run))
    return total


def line_widths(source_parts, texts, advances, visual):
    """Width of every displayed line, measured across styled runs, icons and substituted values."""
    flat, _, objects, width, _ = _flatten(source_parts, texts, advances, visual)
    return [_measure(line, objects, width, visual) for line in flat.split("\n")]


def wrap_message(source_parts, texts, advances, visual, floor=0):
    """Set a translated message again within the line width of its own source.

    The whole displayed line shares one budget: each text part between two
    controls, every controller icon and every substituted value. Paragraph
    breaks are kept, and so is a line break of the Arabic text itself: it starts
    a row of its own, as under a heading or between the fields of a notice. The
    line breaks of the English wording have no say in it. floor is a wider line
    which the same widget is known to display.
    """
    texts = list(texts)
    original = [p for p in source_parts if isinstance(p, str)]
    if len(original) != len(texts):
        raise ValueError("An Arabic campaign entry changed its number of text parts.")
    plain = lambda value: value
    source, _, source_objects, width, _ = _flatten(source_parts, original, advances, plain)
    if "\n" not in source or not "".join(texts).strip():
        return texts
    flat, owners, objects, _, spans = _flatten(source_parts, texts, advances, visual)
    pieces, translated = _BREAK.split(source), _BREAK.split(flat)
    if len(pieces) != len(translated):
        raise ValueError("An Arabic campaign entry changed its original paragraph breaks.")
    budgets = [max(floor, *(_measure(line, source_objects, width, plain) for line in piece.split("\n")))
               for piece in pieces]
    rows, start = [], 0
    for piece, budget in zip(translated, budgets):
        for row in piece.split("\n"):
            rows.append((start, row, budget))
            start += len(row) + 1
        start -= 1
        separator = _BREAK.match(flat, start)
        if separator:
            start = separator.end()
    edits = {}
    for start, piece, budget in rows:
        words = list(re.finditer(r"\S+", piece))
        sizes = [_measure(word.group(), objects, width, visual) for word in words]
        spaces = [width(piece[a.end():b.start()]) for a, b in zip(words, words[1:])]
        # A highlighted term of two or three words is a name: it stays on one line when one line can hold it.
        # A word belongs to the highlight it starts in. The comma that follows a name is attached to its last word.
        inside = [spans[start + w.start()] for w in words]
        held = set()
        for span in set(inside) - {None}:
            members = [i for i, s in enumerate(inside) if s == span]
            joined = sum(sizes[i] for i in members) + sum(spaces[i - 1] for i in members[1:])
            if 2 <= len(members) <= 3 and members == list(range(members[0], members[-1] + 1)) and joined <= budget:
                held.update(members[1:])
        # An icon or a substituted value stays on the line of the word it follows, as in «اضغط» and its button.
        firsts = [0] + [i for i in range(1, len(words)) if i not in held and not (
            words[i].group().startswith(_OBJECT) and words[i - 1].group()[-1] not in ".!?:؟،؛")
            and not _STUTTER.fullmatch(words[i - 1].group())]
        groups = list(zip(firsts, firsts[1:] + [len(words)]))
        sizes = [sum(sizes[a:b]) + sum(spaces[a:b - 1]) for a, b in groups]
        spaces = [spaces[a - 1] for a, _ in groups[1:]]
        single = [words[a].group() if b - a == 1 else "" for a, b in groups]

        def breaks_within(limit):
            found, used = [], 0
            for i, size in enumerate(sizes):
                if i and used + spaces[i - 1] + size > limit:
                    found.append(i)
                    used = size
                else:
                    used += (spaces[i - 1] if i else 0) + size
            return found

        breaks = breaks_within(budget)
        if breaks:
            # Fill the same number of lines evenly instead of leaving one word under a full line.
            low, high = max(sizes), budget
            while low < high:
                middle = (low + high) // 2
                if len(breaks_within(middle)) <= len(breaks):
                    high = middle
                else:
                    low = middle + 1
            breaks = breaks_within(high)
            for n, at in enumerate(breaks):
                previous = breaks[n - 1] if n else 0
                following = breaks[n + 1] if n + 1 < len(breaks) else len(sizes)
                # Carry stranded words down, as both words of «ما من», when the next line can hold them.
                while at - 1 > previous and single[at - 1] and leads(
                        single[at - 1], words[firsts[at - 1] - 1].group()) and (
                        sum(sizes[at - 1:following]) + sum(spaces[at - 1:following - 1]) <= budget):
                    at -= 1
                breaks[n] = at
        chosen = {firsts[group] for group in breaks}
        for i, (a, b) in enumerate(zip(words, words[1:]), 1):
            if i in chosen:
                gap = range(start + a.end(), start + b.start())
                edits[gap[0]] = "\n"
                edits.update((position, "") for position in gap[1:])
    result = [[] for _ in texts]
    for position, (char, owner) in enumerate(zip(flat, owners)):
        if owner is not None:
            result[owner[0]].append(edits.get(position, char))
    return ["".join(chars) for chars in result]


def widget_width(table, advances):
    """A line width that the multi-line messages of one table are known to display.

    Tables for one kind of window have a narrow spread of line widths. Mixed
    tables return zero so that each message keeps its own budget.
    """
    plain = lambda value: value
    widths = []
    for label in table.labels:
        entry = table.entry(label)
        original = [p for p in entry.parts if isinstance(p, str)]
        if any("\n" in part for part in original):
            widths.extend(line_widths(entry.parts, original, advances, plain))
    if len(widths) < 40:
        return 0
    widths.sort()
    median, common = widths[len(widths) // 2], widths[len(widths) * 19 // 20]
    return common if 3 * common <= 4 * median else 0


def file_hashes(folder):
    files = {}
    for path in folder.rglob("*"):
        attributes = path.lstat()
        if getattr(attributes, "st_file_attributes", 0) & stat.FILE_ATTRIBUTE_REPARSE_POINT or path.is_symlink():
            raise ValueError("The private Arabic overlay contains a redirected path.")
        if path.is_file():
            files[path.relative_to(folder).as_posix()] = sha(path)
    return files


def overlay_files(root, names=None):
    """The RomFS paths that the Arabic text replaces. The Mods page asks without names, and opens with damaged files too."""
    from .arabic_font import FONT_NAMES
    from .localization_art import tutorial_art_outputs
    from .localization_layout import PARAGRAPHS
    from .localization_logo import logo_outputs
    if names is None:
        try:
            return overlay_files(root, catalog_data(assets(root)[0]).keys() | campaign_tables(root).files.keys())
        except (OSError, ValueError, TypeError, KeyError):
            return set()
    return {*("Msg/USen/" + name for name in names), *("Font/" + name for name in FONT_NAMES),
            *PARAGRAPHS, *tutorial_art_outputs(root), *logo_outputs(root)}


def remove_older(cache, key, generation):
    """Keep only the text in use. Each version takes 130 MB, and Play holds the build lock here."""
    for receipt in cache.glob("*.json"):
        if receipt.stem != key:
            receipt.unlink(missing_ok=True)
    for folder in [*cache.glob("overlay-*"), *cache.glob(".building-*")]:
        if folder.name != generation and folder.is_dir() and not (folder.is_symlink() or folder.is_junction()):
            delete(folder)


@contextmanager
def building(cache):
    """A new folder that is gone at the end. One of tempfile has rights of its own, and its contents keep them: what a start as
    administrator made there, a normal start may neither read nor delete."""
    folder = cache / (".building-" + secrets.token_hex(4))
    folder.mkdir()
    try:
        yield folder
    finally:
        delete(folder)


def prepare(romfs, private, input_key, root):
    from .arabic_font import font_advances, patch_fonts, visual_text
    from .localization_art import TUTORIAL_RECIPE, patch_tutorials
    from .localization_layout import patch_layouts
    from .localization_logo import LOGO_RECIPE, patch_logos
    check_files(root)
    catalogs, face = assets(root)
    campaign = campaign_tables(root)
    if not (catalogs or campaign.files) or not face.is_file():
        raise ValueError("Re-extract the complete player to restore the Arabic preview files.")
    catalog = catalog_data(catalogs)
    names = sorted(catalog.keys() | campaign.files.keys())
    if not names:
        raise ValueError("The Arabic preview catalog is empty.")
    # input_key is the validated shader cache's complete ExeFS/RomFS identity at Play.
    artwork = [root / path for path in (TUTORIAL_RECIPE, LOGO_RECIPE)]
    identity = [input_key, sha(face), campaign.digest, *(sha(p) if p.is_file() else "" for p in artwork),
                *(sha(p) for p in catalogs),
                *(sha(root / "fagrishot" / p) for p in ("arabic.py", "arabic_campaign.py", "arabic_font.py",
                  "localization.py", "localization_flow.py", "localization_art.py", "localization_layout.py", "localization_logo.py"))]
    key = hashlib.sha256(json.dumps(identity).encode()).hexdigest()
    expected = {"Arabic/romfs/" + path for path in overlay_files(root, names)}
    cache = private / "arabic"
    check_separation([romfs], [cache])
    cache.mkdir(parents=True, exist_ok=True)
    receipt = cache / (key + ".json")
    try:
        record = json.loads(receipt.read_bytes())
        generation = record["generation"]
        if re.fullmatch(r"overlay-[a-z0-9_]+", generation):
            previous = cache / generation / "mods"
            if (previous.is_dir() and previous.resolve() == previous.absolute()
                    and set(record["files"]) == expected and record["files"] == file_hashes(previous)):
                remove_older(cache, key, generation)
                return previous
    except (OSError, ValueError, TypeError, KeyError):
        pass
    print("Preparing the private Arabic text and font overlay.", flush=True)
    # First, because a nearly full drive needs the room: nothing that is there fits, and an interrupted attempt leaves its files.
    remove_older(cache, key, "")
    cached_visual = lru_cache(maxsize=8192)(visual_text)
    glyphs = set()
    def rows():
        for name in names:
            yield name, campaign.merged(name, catalog.get(name, {}))
    with building(cache) as folder:
        mods = folder / "mods"
        overlay = mods / "Arabic" / "romfs"
        overlay.mkdir(parents=True)
        for name, records in rows():
            _, _, table_glyphs = translate({name: records}, cached_visual)
            glyphs.update(table_glyphs)
        patch_fonts(romfs, overlay, glyphs, face)
        advances = {}
        if campaign.files:
            advances = font_advances(overlay / "Font/__System.bffnt.zst")
            # Controller icons live in the companion faces of the same complex font.
            for name in ("__nintendo_ext_003.bffnt.zst", "__System_Ext.bffnt.zst"):
                for char, advance in font_advances(Path(romfs) / "Font" / name).items():
                    advances.setdefault(char, advance)

        def tables():
            for i, (name, records) in enumerate(rows(), 1):
                if len(names) > 50 and (i == 1 or i % 100 == 0 or i == len(names)):
                    print(f"Preparing Arabic message table {i:,} of {len(names):,}.", flush=True)
                yield name, records, {label: entry["source_sha256"] for label, entry in records.items()}

        def shape_table(name, table, records):
            widest = []
            for label, record in records.items():
                if name not in campaign.files or label in catalog.get(name, {}):
                    continue
                source = table.entry(label)
                original = [p for p in source.parts if isinstance(p, str)]
                if len(original) != len(record["parts"]):
                    raise ValueError(f"The Arabic translation changed the number of text parts: {name} / {label}.")
                wrapped = wrap_message(source.parts, record["parts"], advances, cached_visual)
                if "".join(wrapped).count("\n") > "".join(original).count("\n"):
                    # The Arabic needs another line at the width of this one message. Use the
                    # line its widget is known to display before adding to the height.
                    if not widest:
                        widest.append(widget_width(table, advances))
                    wrapped = wrap_message(source.parts, record["parts"], advances, cached_visual, widest[0])
                record["parts"] = wrapped
                if "choices" in record:
                    for index, options in record["choices"].items():
                        sources = source.choices.get(int(index), ())
                        if len(sources) != len(options):
                            raise ValueError(f"The Arabic translation changed the number of choices: {name} / {label}.")
                        record["choices"][index] = [wrap_draft(t, s, advances, cached_visual) for t, s in zip(options, sources)]
            changes, _, _ = translate({name: records}, cached_visual)
            return changes[name]

        if write_override_tables(romfs, overlay, tables(), prepare_entries=shape_table, include_unchanged=True) != len(names):
            raise ValueError("One or more Arabic resources did not produce an override.")
        patch_tutorials(romfs, overlay, root)
        patch_logos(romfs, overlay, root)
        patch_layouts(romfs, overlay)
        outputs = file_hashes(mods)
        if set(outputs) != expected:
            raise ValueError("The Arabic overlay is missing translated messages or font files.")
        final = cache / ("overlay-" + folder.name.removeprefix(".building-"))
        final.mkdir()
        move(mods, final / "mods")
        write_json(receipt, {"generation": final.name, "files": outputs})
    return final / "mods"
