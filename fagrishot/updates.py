"""Look for a newer player on GitHub. This runs only when the player asks for it and sends nothing about them."""
from http.client import HTTPException
import json
import re
import ssl
import urllib.request

LATEST = "https://api.github.com/repos/thunderq10/FagriShot/releases/latest"


def number(text):
    found = re.search(r"v?(\d+)\.(\d+)\.(\d+)", str(text))
    return tuple(map(int, found.groups())) if found else None


def check(version, address=LATEST):
    context = ssl.create_default_context()
    # Security software that inspects web traffic often signs with older certificates, which the strictest rules refuse.
    # The certificate chain and the host name are still checked.
    context.verify_flags &= ~ssl.VERIFY_X509_STRICT
    ask = urllib.request.Request(address, headers={"Accept": "application/vnd.github+json", "User-Agent": "FagriShot"})
    try:
        with urllib.request.urlopen(ask, timeout=15, context=context) as answer:
            release = json.loads(answer.read(2_000_000))
        newest = number(release["tag_name"])
        published = str(release.get("published_at") or "")[:10]
    except (OSError, HTTPException, ValueError, KeyError, TypeError) as exc:
        raise ValueError("Could not reach GitHub. Check your connection and try again.") from exc
    if newest is None:
        raise ValueError("The newest release on GitHub has no version number. Open the download page to see it.")
    return {"current": version, "latest": ".".join(map(str, newest)), "newer": newest > number(version), "published": published}
