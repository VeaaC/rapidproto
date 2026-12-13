#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 Christian Vetter
"""Validate the markdown docs' relative links: every target file must exist, and every #fragment must
match a GitHub-style anchor of a heading in the target. The docs are split across README / docs/ /
architecture.md with heavy cross-linking, so a renamed heading or a moved page rots silently without
a mechanical check. External (http/https/mailto) links are not checked -- this is a structure check,
not a reachability probe."""
import os
import re
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def doc_files():
    # The file list comes from git, as in check.sh's stale-spellings scan. A filesystem walk also
    # reads untracked trees, such as a scratch worktree or Cargo's target/, so the verdict would
    # depend on files outside the commit. The rust/ READMEs link into the root README and docs/.
    listed = subprocess.run(
        ["git", "-C", ROOT, "ls-files", "-z", "--", ":(glob)*.md", ":(glob)docs/*.md",
         ":(glob)examples/**/*.md", ":(glob)rust/**/*.md"],
        check=True, capture_output=True).stdout.decode("utf-8")
    return sorted(os.path.join(ROOT, p) for p in listed.split("\0") if p)


def tracked_paths():
    """Every tracked file and every directory holding one, relative to ROOT. Link targets and the
    docs/ page list come from here, not the filesystem, for the reason doc_files() gives."""
    listed = subprocess.run(["git", "-C", ROOT, "ls-files", "-z"],
                            check=True, capture_output=True).stdout.decode("utf-8")
    paths = set()
    for path in listed.split("\0"):
        while path and path not in paths:
            paths.add(path)
            path = os.path.dirname(path)
    return paths


def exists_tracked(path, tracked):
    """Tracked, and still in the working tree (a deleted file stays listed until it is staged)."""
    rel = os.path.relpath(path, ROOT)
    return (rel == "." or rel in tracked) and os.path.exists(path)


def strip_fenced(text):
    """Drop fenced code blocks: a '# comment' line inside one is not a heading. An unterminated
    trailing fence is stripped to end-of-file rather than left behind."""
    text = re.sub(r"```.*?```", "", text, flags=re.S)
    return re.sub(r"```.*", "", text, flags=re.S)


def strip_code(text):
    """Additionally drop inline code spans (which may wrap across lines): lambda syntax like
    `[](Tag, T v){}` is not a markdown link. Only for link extraction -- headings keep their span
    TEXT in the anchor, so anchors_of must not use this."""
    return re.sub(r"`[^`]*`", "", strip_fenced(text))


def github_anchor(heading):
    """GitHub's anchor algorithm: strip formatting, lowercase, drop punctuation (word chars, spaces,
    and hyphens survive), spaces -> hyphens."""
    h = re.sub(r"[`*]", "", heading).strip().lower()
    h = re.sub(r"[^\w\- ]", "", h)
    return h.replace(" ", "-")


def anchors_of(path, cache={}):
    if path not in cache:
        with open(path, encoding="utf-8") as f:
            text = strip_fenced(f.read())
        seen, out = {}, set()
        for m in re.finditer(r"^#{1,6}\s+(.*)$", text, flags=re.M):
            a = github_anchor(m.group(1))
            n = seen.get(a, 0)
            seen[a] = n + 1
            out.add(a if n == 0 else f"{a}-{n}")  # GitHub dedups repeated headings with -1, -2, ...
        cache[path] = out
    return cache[path]


def check_index_coverage(tracked):
    """Both manual indexes -- README.md's Documentation list and docs/README.md's list -- must
    link every docs/*.md page. The two carry independently-phrased descriptions on purpose (each
    serves its own reader), so wording is free; what must not drift is COVERAGE: a new page
    forgotten in either index is unreachable from that entry point, silently."""
    errors = 0
    pages = {os.path.basename(p) for p in tracked
             if os.path.dirname(p) == "docs" and p.endswith(".md")} - {"README.md"}
    for index, link_shape in ((os.path.join(ROOT, "README.md"), "docs/{page}"),
                              (os.path.join(ROOT, "docs", "README.md"), "{page}")):
        with open(index, encoding="utf-8") as f:
            text = strip_code(f.read())
        rel = os.path.relpath(index, ROOT)
        for page in sorted(pages):
            if "](" + link_shape.format(page=page) not in text:
                print(f">> {rel}: does not link {page} -- every docs/ page must appear in both "
                      "manual indexes (descriptions may differ; coverage may not)")
                errors += 1
    return errors


def main():
    tracked = tracked_paths()
    errors = check_index_coverage(tracked)
    checked = 0
    files = doc_files()
    # A zero-file run is a broken invocation, not a pass: the gate stage would report success
    # having checked nothing (the same case tests/check_fixture_coverage.sh guards).
    if not files:
        print(">> no documentation files found -- check_doc_links.py is looking in the wrong place")
        return 1
    for path in files:
        rel = os.path.relpath(path, ROOT)
        base = os.path.dirname(path)
        with open(path, encoding="utf-8") as f:
            text = strip_code(f.read())
        for m in re.finditer(r"\]\(([^)\s]+)\)", text):
            target = m.group(1)
            # Absolute links into THIS repo's main branch are how the manual reaches the
            # contributor docs the Pages site does not publish (they must work from both
            # github.com and the rendered site). They point at local files, so check them like
            # relative links -- otherwise the rewrite would have silently dropped the anchor
            # gate on exactly the links that used to have it.
            own = re.match(r"https://github\.com/VeaaC/rapidproto/blob/main/([^#]+)(#.*)?$", target)
            if own:
                tfile = os.path.normpath(os.path.join(ROOT, own.group(1)))
                frag = own.group(2)[1:] if own.group(2) else None
                checked += 1
                if not exists_tracked(tfile, tracked):
                    print(f">> {rel}: broken link ({target}): no such file on main")
                    errors += 1
                elif frag is not None and tfile.endswith(".md") and frag not in anchors_of(tfile):
                    print(f">> {rel}: broken link ({target}): no such anchor")
                    errors += 1
                continue
            if target.startswith(("http://", "https://", "mailto:")):
                continue
            if target.startswith("#"):
                tfile, frag = path, target[1:]
            elif "#" in target:
                tpath, frag = target.split("#", 1)
                tfile = os.path.normpath(os.path.join(base, tpath))
            else:
                tfile, frag = os.path.normpath(os.path.join(base, target)), None
            checked += 1
            if not exists_tracked(tfile, tracked):
                print(f">> {rel}: broken link ({target}): no such tracked file")
                errors += 1
            elif frag is not None and tfile.endswith(".md") and frag not in anchors_of(tfile):
                print(f">> {rel}: broken link ({target}): no such anchor")
                errors += 1
    if errors:
        return 1
    # A LINK floor, not only the file floor above: the docs cross-link heavily (hundreds of
    # links), and a migration to reference-style links -- which the inline `](...)` pattern does
    # not match -- would leave this green having validated nothing. 100, not a comfortable 50:
    # architecture.md alone carries more than 50, so a lower floor tolerated losing every OTHER
    # page's links. (A per-file floor would be stronger still, but some files --
    # THIRD_PARTY_NOTICES.md, the published crates' READMEs -- legitimately carry no links this
    # check sees.)
    if checked < 100:
        print(f">> only {checked} relative links matched the inline pattern -- the docs' link "
              "style changed, and this check no longer sees them")
        return 1
    print(f"doc links ok ({len(files)} files, {checked} links)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
