#!/usr/bin/python3
"""Outsider-route check of the SDK: documents resolve, and no document links
to a repository that is not public.

1. Every relative link in the documents resolves (check_doc_links).
2. Every `https://github.com/edgeweave-labs/...` link answers 200: the main
   line keeps no link to a repository that is not public, and no link to a
   file that does not exist. Needs the network; `--offline` skips this part
   (the unit test runs offline).
3. Every documented `weave ...` command names a verb the platform's `weave`
   command actually has (WEAVE_VERBS below mirrors cli/main.py of the
   platform; a stale copy fails loudly here, which is the point), and where
   the verb takes subverbs the second word is one of them.

Exit 1 with the list when anything is wrong; quiet when all is well.
"""
import argparse
import re
import sys
import urllib.request
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))
import check_doc_links as L  # noqa: E402

SKIP_DIRS = {"deps", "build", "out", ".git", "__pycache__", "node_modules"}
ABS = re.compile(r"https://github\.com/edgeweave-labs/[A-Za-z0-9_.-]+(?:\.git|/[^)\s\"']*)?")
SPAN = re.compile(r"`([^`\n]*?weave\s+[^`\n]*?)`")
FENCE = re.compile(r"^\s*(```|~~~)")
# Mirrors the verbs of the platform's cli/main.py (plus its plugins' stable
# ones); the SDK's own documents only ever name these. There is no `sim`
# verb, so it stays out: allowing it would hide a document that teaches a
# command the open-source release does not have.
WEAVE_VERBS = {
    "app", "ble-bridge", "board", "config", "deploy", "device", "doctor",
    "fetch", "hub", "icon", "image", "launch", "plugins", "pool", "service",
    "set", "shot", "show", "ui", "vibe",
}
FIXED_SUBS = {
    "app": {"run", "new", "pack", "install", "remove", "rollback", "on", "test"},
    "device": {"build", "wake", "ota", "log", "debug", "usb", "timeline", "health",
               "fw", "rescue", "reboot", "ops", "diagnose", "doctor", "ports",
               "backup", "flash", "restore", "list", "show", "rename", "ble",
               "remove", "undo-remove", "add"},
    "board": {"list", "validate", "import", "verify", "generate"},
    "launch": {"list", "install", "switch", "remove"},
    "vibe": {"check", "designs", "choice", "needs", "status", "title"},
    "config": {"set", "unset"},
}


def doc_files():
    for base in ("docs",):
        d = ROOT / base
        if d.is_dir():
            yield from sorted(d.rglob("*.md"))
    for name in ("README.md", "README.zh-TW.md", "AGENTS.md", "CONTRIBUTING.md"):
        p = ROOT / name
        if p.is_file():
            yield p


def command_problems():
    out = []
    for p in doc_files():
        rel = p.relative_to(ROOT)
        if any(part in SKIP_DIRS for part in rel.parts):
            continue
        fence = False
        for n, line in enumerate(p.read_text(encoding="utf-8").splitlines(), 1):
            if FENCE.match(line):
                fence = not fence
                continue
            spans = [m.group(1) for m in SPAN.finditer(line)]
            if fence and line.strip().split():
                first = line.strip().split()[0].lstrip("$")
                if first in ("weave", "bin/weave"):
                    spans.append(line.strip().lstrip("$"))
            for s in spans:
                body = s.split("weave", 1)[1]
                toks = []
                for t in body.strip().split():
                    if t.startswith(("<", "(", "[", "{", "$", "#")) or t in ("|", "...", "…", "or"):
                        break
                    toks.append(t.rstrip(",;:.!"))
                toks = [t for t in toks if t not in ("bin/weave",)]
                while toks and toks[0].startswith("-"):
                    toks.pop(0)
                if not toks:
                    continue
                v1 = toks[0]
                if v1 not in WEAVE_VERBS:
                    out.append("%s:%d: no such command: `weave %s` (in %r)" % (rel, n, v1, s.strip()))
                    continue
                if len(toks) > 1 and v1 in FIXED_SUBS:
                    v2 = toks[1].split("=")[0]
                    if (
                        not v2.startswith(("-", "<", "["))
                        and re.fullmatch(r"[a-z][a-z0-9-]*", v2)
                        and "/" not in v2
                        and "." not in v2
                        and v2 not in FIXED_SUBS[v1]
                    ):
                        out.append("%s:%d: no such command: `weave %s %s` (in %r)"
                                   % (rel, n, v1, v2, s.strip()))
    return out


def absolute_link_problems(timeout=20):
    urls = {}
    for p in doc_files():
        rel = p.relative_to(ROOT)
        if any(part in SKIP_DIRS for part in rel.parts):
            continue
        fence = False
        for n, line in enumerate(p.read_text(encoding="utf-8").splitlines(), 1):
            if FENCE.match(line):
                fence = not fence
                continue
            if fence:
                continue
            for m in ABS.finditer(re.sub(r"`[^`\n]*`", "", line)):
                urls.setdefault(m.group(0), []).append("%s:%d" % (rel, n))
    out = []
    for url, places in sorted(urls.items()):
        try:
            req = urllib.request.Request(url, headers={"User-Agent": "edgeweave-outsider-check"})
            with urllib.request.urlopen(req, timeout=timeout) as r:
                if r.status != 200:
                    out.append("%s: HTTP %s (%s)" % (url, r.status, ", ".join(places[:3])))
        except Exception as e:  # noqa: BLE001 - a dead link is the finding
            out.append("%s: %s (%s)" % (url, e, ", ".join(places[:3])))
    return out


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--offline", action="store_true", help="skip the network part (absolute links)")
    a = p.parse_args()
    problems = L.check(ROOT) + command_problems()
    if not a.offline:
        problems += absolute_link_problems()
    for x in problems:
        print(x)
    if problems:
        print("check-outsider-route: %d problem(s)" % len(problems))
        return 1
    print("check-outsider-route: ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
