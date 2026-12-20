#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 Christian Vetter
#
# Assemble the GitHub Pages site source in <dest-dir>, wiping it first. The site is the user
# manual: the README as landing page, docs/, the consumer and osm-pbf examples the manual links
# into, and the license files the README references. Contributor docs (architecture.md,
# CONTRIBUTING.md, SECURITY.md, CHANGELOG.md, AGENTS.md, agents/) aren't staged; the manual links
# them as absolute github.com URLs. The explicit list keeps source trees and test fixtures off the
# site. docs/ and the two example directories are copied whole; a new page anywhere else is
# published only once it is added here. Every new page also needs an entry in
# .github/pages/_data/nav.yml.
#
# Used by .github/workflows/pages.yml; to run it locally in the same container, see the
# workflow's header comment.
set -euo pipefail

dest=${1:?usage: tests/site_stage.sh <dest-dir>}
root=$(cd "$(dirname "$0")/.." && pwd -P)

# The wipe below is unconditional, so refuse a destination that is a repository, contains this
# one, or lies under a top-level directory of it that holds tracked files. Both paths are
# physical (symlinks resolved); python because the destination need not exist yet.
abs=$(python3 -c 'import os, sys; print(os.path.realpath(sys.argv[1]))' "$dest")
if [[ -e "$dest/.git" ]]; then
  echo "site_stage: error: refusing to wipe $dest, which looks like a repository" >&2
  exit 1
fi
if [[ "$abs" == / || "$root/" == "$abs/"* ]]; then
  echo "site_stage: error: refusing to wipe $dest, which contains this repository" >&2
  exit 1
fi
if [[ "$abs" == "$root"/* ]]; then
  top=${abs#"$root"/}
  top=${top%%/*}
  if ! tracked=$(git -C "$root" ls-files -- "$top"); then
    echo "site_stage: error: refusing to wipe $dest: git can't list the files under $top" >&2
    exit 1
  fi
  if [[ -n "$tracked" ]]; then
    echo "site_stage: error: refusing to wipe $dest: git tracks files under $top" >&2
    exit 1
  fi
fi
rm -rf "$dest"
mkdir -p "$dest/examples"

cp "$root"/README.md "$root"/LICENSE "$root"/NOTICE "$root"/THIRD_PARTY_NOTICES.md "$dest/"
cp -R "$root/docs" "$dest/docs"
cp -R "$root/examples/consumer" "$dest/examples/consumer"
cp -R "$root/examples/osm-pbf" "$dest/examples/osm-pbf"

# The site chrome: config, the sidebar layout and nav data, the stylesheet, the favicon the
# layout links from every page, and the social card that is every page's og:image (the
# `defaults` block in _config.yml).
cp "$root/.github/pages/_config.yml" "$dest/_config.yml"
cp -R "$root/.github/pages/_layouts" "$dest/_layouts"
cp -R "$root/.github/pages/_data" "$dest/_data"
cp -R "$root/.github/pages/assets" "$dest/assets"
cp "$root/.github/pages/favicon.ico" "$dest/favicon.ico"
cp "$root/.github/pages/social-preview.png" "$dest/assets/social-preview.png"
