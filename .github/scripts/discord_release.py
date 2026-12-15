"""Announce a GitHub release in Discord (the release workflow runs it after the package is attached,
so the web flasher already lists the build when the message arrives).

    python .github/scripts/discord_release.py <tag> [--dry-run]

Reads the release with `gh release view` (GH_TOKEN, GITHUB_REPOSITORY) and posts one embed to the
webhook in DISCORD_WEBHOOK (a repository secret: Discord channel > Edit channel > Integrations >
Webhooks > New webhook > Copy URL). Without DISCORD_WEBHOOK it does nothing; --dry-run prints the
message instead of posting it."""
from __future__ import annotations

import json
import os
import re
import subprocess
import sys
import urllib.request

FLASHER = "https://ravenanalog.org/flasher"
DESC_MAX = 3500          # Discord allows 4096 characters in an embed description
RED, AMBER = 0xED0101, 0xF0A020


def release(tag: str) -> dict:
    out = subprocess.run(["gh", "release", "view", tag, "--json", "name,tagName,body,url,isPrerelease,isDraft",
                          "-R", os.environ.get("GITHUB_REPOSITORY", "raven-analog/raven")],
                         capture_output=True, text=True, encoding="utf-8", check=True).stdout
    return json.loads(out)


def message(r: dict) -> dict:
    body = (r.get("body") or "").replace("\r\n", "\n").strip()
    if len(body) > DESC_MAX:
        body = body[:DESC_MAX].rsplit("\n", 1)[0] + f"\n\n… [full notes]({r['url']})"
    pre = r.get("isPrerelease")
    title = r.get("name") or r["tagName"]
    # the notes usually end with their own install part: no second one then
    has_install = re.search(r"^#+\s*install", body, re.I | re.M) or FLASHER.split("//")[1] in body
    fields = [] if has_install and not pre else [{
        "name": "Install", "inline": False,
        "value": f"[Web flasher]({FLASHER})" + (": switch to the test channel to see it" if pre else "")}]
    return {
        "username": "RAVEN releases",
        "allowed_mentions": {"parse": []},
        "embeds": [{
            "title": f"{title}{' (test build)' if pre else ''}",
            "url": r["url"],
            "description": body or "New release.",
            "color": AMBER if pre else RED,
            "fields": fields,
        }],
    }


def main() -> int:
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    dry = "--dry-run" in sys.argv
    if not args:
        print(__doc__)
        return 2
    r = release(args[0])
    if r.get("isDraft"):
        print("draft release: not announced")
        return 0
    msg = message(r)
    if dry:
        print(json.dumps(msg, indent=2))
        return 0
    hook = os.environ.get("DISCORD_WEBHOOK", "").strip()
    if not hook:
        print("DISCORD_WEBHOOK is not set: not announced")
        return 0
    req = urllib.request.Request(hook, data=json.dumps(msg).encode(), method="POST",
                                 headers={"Content-Type": "application/json",
                                          "User-Agent": "raven-release (GitHub Actions)"})
    with urllib.request.urlopen(req, timeout=20) as resp:
        print("announced in Discord:", resp.status)
    return 0


if __name__ == "__main__":
    sys.exit(main())
