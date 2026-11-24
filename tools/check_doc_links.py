#!/usr/bin/python3
"""check-doc-links: every relative link in the platform's Markdown documents must point at a file (or folder) that exists, and a `#anchor`
into a Markdown file must match one of its headings.

What it reads: the Markdown files of the repository's root, `docs/` and `.agents/` (not submodules, not generated folders).
Only links of the form `[text](target)` are checked; absolute URLs (`https://`, `mailto:`) are not.
Files in LEGACY_PREFIXES belong to work that is still in progress and are not checked (they are listed so that nobody forgets them).
"""
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SKIP_DIRS = {"deps", "build", "out", ".git", "__pycache__", "node_modules"}
# documents of a feature (the Metalio device) that is still being built on its own branches: development plans, bench records, the firmware notes.
# Remove an entry when that work is merged and the document has been moved or rewritten.
LEGACY_PREFIXES = ("docs/superpowers/", "SPEC-METALIO.md", "docs/metalio-", "firmware/", "runtime/")
LINK = re.compile(r"(?<!\!)\[[^\]\n]*\]\(([^)\s]+)(?:\s+\"[^\"]*\")?\)")
FENCE = re.compile(r"^\s*(```|~~~)")


def slug(heading):
    """GitHub's anchor of a heading: lower case, punctuation dropped, spaces to hyphens."""
    text = re.sub(r"[`*_]", "", heading.strip().lower())
    text = re.sub(r"[^\w\s-]", "", text, flags=re.UNICODE)
    return re.sub(r"\s", "-", text.strip())


def anchors(path):
    out = set()
    fence = False
    for line in path.read_text(encoding="utf-8").splitlines():
        if FENCE.match(line):
            fence = not fence
        m = None if fence else re.match(r"^#{1,6}\s+(.*?)\s*#*\s*$", line)
        if m:
            out.add(slug(m.group(1)))
    return out


def markdown_files(root):
    for p in sorted(root.rglob("*.md")):
        rel = p.relative_to(root)
        if any(part in SKIP_DIRS for part in rel.parts):
            continue
        if str(rel).startswith(LEGACY_PREFIXES):
            continue
        yield p


def check(root=ROOT):
    problems = []
    for p in markdown_files(root):
        rel = p.relative_to(root)
        fence = False
        for n, line in enumerate(p.read_text(encoding="utf-8").splitlines(), 1):
            if FENCE.match(line):
                fence = not fence
                continue
            if fence:
                continue
            for m in LINK.finditer(re.sub(r"`[^`\n]*`", "", line)):
                target = m.group(1)
                if re.match(r"^[a-z][a-z0-9+.-]*:", target, re.I) or target.startswith("#") and False:
                    continue
                path_part, _, frag = target.partition("#")
                dest = p if not path_part else (p.parent / path_part)
                if not dest.exists():
                    problems.append("%s:%d: link to a file that does not exist: %s" % (rel, n, target))
                    continue
                if frag and dest.is_file() and dest.suffix == ".md" and slug(frag) not in anchors(dest):
                    problems.append("%s:%d: link to a heading that does not exist: %s" % (rel, n, target))
    return problems


def main():
    problems = check()
    for x in problems:
        print(x)
    if problems:
        print("\ncheck-doc-links: %d problem(s)" % len(problems), file=sys.stderr)
        return 1
    print("check-doc-links: ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
