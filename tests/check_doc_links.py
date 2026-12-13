#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 Christian Vetter
"""Check the relative links in the markdown docs: every target is a tracked file, and every
#fragment matches a GitHub-style anchor of a heading in the target, since a renamed heading or a
moved page breaks links without notice. Absolute links into this repo's main branch on github.com
are checked like relative ones; other external links (http, https, mailto) are skipped. Both
manual indexes must link every docs/ page."""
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
    """Also drop inline code spans (which may wrap across lines): lambda syntax like
    `[](Tag, T v){}` is not a markdown link. For link extraction only; a heading's anchor keeps
    its code span's text, so anchors_of must not use this."""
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
    """Both manual indexes, README.md's Documentation list and docs/README.md's list, link every
    docs/*.md page. Their descriptions may differ, since each serves its own reader, but a page
    missing from either index can't be reached from it."""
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
                print(f"{rel}: error: no link to {page}")
                print("note: every docs/ page needs an entry in README.md and docs/README.md")
                errors += 1
    return errors


def main():
    tracked = tracked_paths()
    errors = check_index_coverage(tracked)
    checked = 0
    files = doc_files()
    # A run over no files is a broken invocation, not a pass (check_fixture_coverage.sh guards
    # the same case).
    if not files:
        print("error: git ls-files found no markdown files")
        return 1
    for path in files:
        rel = os.path.relpath(path, ROOT)
        base = os.path.dirname(path)
        with open(path, encoding="utf-8") as f:
            text = strip_code(f.read())
        for m in re.finditer(r"\]\(([^)\s]+)\)", text):
            target = m.group(1)
            # Absolute links into this repo's main branch are how the manual reaches the
            # contributor docs the Pages site doesn't publish, so that they work from github.com
            # and from the site. They point at local files, so they are checked like relative
            # links.
            own = re.match(r"https://github\.com/VeaaC/rapidproto/blob/main/([^#]+)(#.*)?$", target)
            if own:
                tfile = os.path.normpath(os.path.join(ROOT, own.group(1)))
                frag = own.group(2)[1:] if own.group(2) else None
                checked += 1
                if not exists_tracked(tfile, tracked):
                    print(f"{rel}: error: broken link '{target}': no such tracked file")
                    errors += 1
                elif frag is not None and tfile.endswith(".md") and frag not in anchors_of(tfile):
                    print(f"{rel}: error: broken link '{target}': no such anchor")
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
                print(f"{rel}: error: broken link '{target}': no such tracked file")
                errors += 1
            elif frag is not None and tfile.endswith(".md") and frag not in anchors_of(tfile):
                print(f"{rel}: error: broken link '{target}': no such anchor")
                errors += 1
    if errors:
        return 1
    # A link floor as well as the file floor: a move to reference-style links, which the inline
    # `](...)` pattern doesn't match, would leave this green having checked nothing. It is 100
    # because architecture.md alone has more than 50 links. The floor is a total, since some files
    # (THIRD_PARTY_NOTICES.md, the crates' READMEs) have no links this check sees.
    if checked < 100:
        print(f"error: only {checked} links match the inline ](...) pattern, expected at least 100")
        return 1
    print(f"doc links ok ({len(files)} files, {checked} links)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
