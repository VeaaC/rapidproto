#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 Christian Vetter
"""Check the rendered GitHub Pages site: every internal URL in the built HTML (links,
stylesheets, scripts and images) resolves to a file in the site tree, every #fragment matches an
id in the target page, and every site-absolute URL carries the project-site base path.

tests/check_doc_links.py checks the same links in the markdown source against GitHub's anchor
algorithm. The site goes through Jekyll instead (kramdown heading ids, jekyll-relative-links,
jekyll-readme-index, the layout's own asset URLs, the baseurl), and any of those steps can
disagree with github.com, so this runs on the built site (see .github/workflows/pages.yml).

It catches:
  - an internal href still ending in .md (jekyll-relative-links didn't rewrite it, so it 404s)
  - a kramdown heading id that differs from the GitHub slug the source links were written for
  - a site-absolute URL without the baseurl, which resolves on <user>.github.io/ instead of
    <user>.github.io/<repo>/
  - a layout asset the site doesn't ship (a favicon or stylesheet 404 on every page)
  - a rendered page the sidebar doesn't list (_data/nav.yml drifted from the staged set)

Usage: python3 tests/site_check.py <site-dir> --baseurl /rapidproto
"""
import argparse
import os
import re
import sys
import urllib.parse
from html.parser import HTMLParser

# Anything with a URI scheme (https:, mailto:, tel:, data:, ...) or protocol-relative (//host/...)
# is external and skipped, as in check_doc_links.py: this checks the site's own tree, not
# reachability.
EXTERNAL = re.compile(r"^([A-Za-z][A-Za-z0-9+.\-]*:|//)")


class PageScan(HTMLParser):
    """Collects the ids a page defines, the URLs it references (links and page assets), and the
    links inside the sidebar's <ul class="nav-list">. The scope is the nav-list rather than the
    whole <nav>, so the site-title logo link can't stand in for a missing nav.yml entry."""

    def __init__(self):
        super().__init__(convert_charrefs=True)
        self.ids = set()
        self.refs = []
        self.nav_refs = []
        self._in_navlist = 0

    def handle_starttag(self, tag, attrs):
        a = dict(attrs)
        if tag == "ul" and (self._in_navlist or "nav-list" in a.get("class", "").split()):
            self._in_navlist += 1  # count nested uls too, so their close does not end the scope
        if "id" in a:
            self.ids.add(a["id"])
        if tag == "a" and "name" in a:  # legacy anchors count as targets too
            self.ids.add(a["name"])
        for attr in ("href",) if tag in ("a", "link") else ("src",) if tag in ("script", "img") else ():
            if attr in a:
                self.refs.append(a[attr])
                if tag == "a" and self._in_navlist:
                    self.nav_refs.append(a[attr])

    def handle_endtag(self, tag):
        if tag == "ul" and self._in_navlist:
            self._in_navlist -= 1


def scan(path):
    p = PageScan()
    with open(path, encoding="utf-8") as f:
        p.feed(f.read())
    return p.ids, p.refs, p.nav_refs


# Rendered pages (site-relative) that may stay off the sidebar: the license notices, and the
# manual's own index (docs/README.md, github.com's view of the manual, which the README's docs/
# link reaches; on the site the sidebar is that index). Every other page must be in the sidebar.
NAV_EXEMPT = {"THIRD_PARTY_NOTICES.html", "docs/index.html"}


def resolve(site, baseurl, page_rel, ref):
    """Map an internal URL to (site-relative file path, fragment). Returns (None, reason) when
    the URL is malformed for this site."""
    target, _, frag = ref.partition("#")
    target = urllib.parse.unquote(target.partition("?")[0])  # servers resolve the decoded path
    if not target:  # same-page fragment (or a bare ?query)
        return page_rel, frag
    if target.startswith("/"):
        # Site-absolute: must live under the baseurl, else it 404s on github.io/<repo>/.
        if baseurl and not (target == baseurl or target.startswith(baseurl + "/")):
            return None, f"absolute URL escapes baseurl {baseurl!r}"
        target = target[len(baseurl):].lstrip("/") or "."
        base = ""
    else:
        base = os.path.dirname(page_rel)
    path = os.path.normpath(os.path.join(base, target))
    if path == ".." or path.startswith("../"):
        return None, "URL escapes the site root"
    if os.path.isdir(os.path.join(site, path)):
        path = os.path.normpath(os.path.join(path, "index.html"))
    return path, frag


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("site", metavar="<site-dir>", help="the built site directory (_site)")
    ap.add_argument("--baseurl", default="", metavar="<path>",
                    help="the expected base path, such as /rapidproto")
    args = ap.parse_args()
    site = args.site
    baseurl = args.baseurl.rstrip("/")

    pages = {}  # site-relative path -> (ids, refs, nav_refs)
    for dirpath, _, files in os.walk(site):
        for name in files:
            if name.endswith(".html"):
                full = os.path.join(dirpath, name)
                pages[os.path.relpath(full, site)] = scan(full)
    if "index.html" not in pages:
        sys.exit(f"site_check: error: no index.html in {site}; README.md wasn't rendered as the "
                 f"index")

    errors, checked = [], 0
    nav_seen = {}  # page -> frozenset of resolved nav targets, for the consistency check below
    for page_rel, (_, refs, nav_refs) in sorted(pages.items()):
        # Sidebar coverage: every page is reachable from every page's nav-list. The layout stamps
        # one sidebar everywhere, so a page whose nav lost entries means the layout broke, and a
        # page missing from the shared nav means _data/nav.yml drifted from the staged set.
        nav_targets = {resolve(site, baseurl, page_rel, r)[0] for r in nav_refs if not EXTERNAL.match(r)}
        # The raw anchor count as well as the resolved set: an unclosed tag that folds body links
        # into the nav scope can add targets the nav already covers, leaving the set unchanged.
        nav_seen[page_rel] = (len(nav_refs), frozenset(nav_targets))
        for wanted in pages:
            if wanted not in nav_targets and wanted.replace(os.sep, "/") not in NAV_EXEMPT:
                errors.append(f"{page_rel}: the sidebar doesn't link {wanted} (see _data/nav.yml)")
        for ref in refs:
            if EXTERNAL.match(ref):
                continue
            checked += 1
            path, frag = resolve(site, baseurl, page_rel, ref)
            if path is None:
                errors.append(f"{page_rel}: {ref!r}: {frag}")
                continue
            if path.endswith(".md"):
                errors.append(f"{page_rel}: {ref!r}: unrewritten markdown link (renders as 404)")
                continue
            full = os.path.join(site, path)
            if path in pages:
                ids = pages[path][0]
                if frag and frag not in ids:
                    errors.append(f"{page_rel}: {ref!r}: no id {frag!r} in {path}")
            elif not os.path.isfile(full):
                errors.append(f"{page_rel}: {ref!r}: no file {path} in the site")
            # A static target has no ids; a fragment on one is inert, so only existence is
            # checked.

    # The sidebar is the same on every page, since one layout stamps it. A difference means
    # broken markup, such as an unclosed tag folding body links into one page's nav scope, which
    # the coverage check above would accept.
    if len(set(nav_seen.values())) > 1:
        smallest = min(nav_seen, key=lambda p: nav_seen[p][0])
        errors.append(f"the sidebar differs across pages ({smallest} has {nav_seen[smallest][0]} "
                      "nav links); check the layout markup")

    # An empty or misplaced site must not pass. The floors sit well below the real site's size
    # and far above anything a broken staging or build produces (as check_doc_links.py's link
    # floor does).
    if not errors and (len(pages) < 10 or checked < 100):
        errors.append(f"only {len(pages)} pages and {checked} internal URLs; the site build is "
                      "incomplete")

    if errors:
        print(f"site_check: error: {len(errors)} problem(s) in the rendered site:", file=sys.stderr)
        for e in errors:
            print(f"  {e}", file=sys.stderr)
        sys.exit(1)
    print(f"site_check: ok ({len(pages)} pages, {checked} internal URLs checked)")


if __name__ == "__main__":
    main()
