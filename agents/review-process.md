# Review process

The process below is written for coding agents working in this repository; what a human
contributor needs is in [CONTRIBUTING.md](../CONTRIBUTING.md).

The gate checks code, links and a few stale spellings, but nothing in it reads prose. Text gets a
review of its own, and how much review depends on how much text a change writes. Text means
anything a person reads: the docs and READMEs, rustdoc, code comments, help text, diagnostics,
error strings, build output, and commit and pull-request messages. Every change that touches it
gets the checks under [Every change to text](#every-change-to-text). A new page or a rewrite adds
a fact sheet, a separate fact-check and, for pages users read, a blind read. A sweep through the
comments or messages of an area has steps of its own.

For a new page, a rewrite or a sweep, you write the fact sheet, run the checklists and fix what
the checks find. For a new page or a sweep you also write the text; a rewrite goes to a writer
agent that hasn't read the old page. Hand the fact-check, the blind read and the review to agents
that didn't write the text.

## Every change to text

Follow the [writing guide](writing-guide.md), [comments-and-messages.md](comments-and-messages.md)
and the [glossary](glossary.md). For each page you wrote, go through the writing guide's
[Before you finish](writing-guide.md#4-before-you-finish) list; comments and messages have
[their own list](comments-and-messages.md#before-you-finish).

A change to anything the documentation site publishes also needs the site check under
[CI](../CONTRIBUTING.md#ci). The site is the README, `docs/`, the
[`examples/consumer`](../examples/consumer/) and [`examples/osm-pbf`](../examples/osm-pbf/)
directories and the license files, as [`tests/site_stage.sh`](../tests/site_stage.sh) copies them.
A link whose text wraps onto a second line passes the `docs` stage of [`check.sh`](../check.sh) but
breaks on the site, because the site build doesn't rewrite its `.md` target. A new or renamed page
needs the registrations under [Making a change](../CONTRIBUTING.md#making-a-change) in
CONTRIBUTING.md.

A message changes together with everything that reads or quotes it: tests that match its text,
scripts that grep it or read its last line, docs that quote it. A change C++ users will notice
gets an entry in [CHANGELOG.md](../CHANGELOG.md), as Making a change describes; the Rust crates
have no changelog.

Text that a generator writes into generated code, as a comment or a doc line, shows up in the
goldens, so regenerate them ([Goldens](../CONTRIBUTING.md#goldens)). Separately, any edit to a
file that [`rust/rapidproto-build/cpp/`](../rust/rapidproto-build/cpp/) copies, a comment
included, needs the copies rebuilt, because Rust CI fails if they differ by a byte from a fresh
copy. They include the schema reader and the runtime headers as well as the Rust generator. The
[Rust](../CONTRIBUTING.md#rust) section has the commands.

The pull-request review reads the prose as closely as the code. It checks every claim against the
code, then reads for tone, evenness and length. Each fact should have one home and each term
should be the glossary's. The review also holds the text against its sibling pages, for
consistency and for copied phrasing: grep each new sentence, and the predicate of each list item,
against them.

If the maintainer edits text in review in a way that shows a rule, the rule goes into the writing
guide or the glossary.

## A new page or a rewrite

A new page, or the rewrite of one, is written from a fact sheet rather than from the old text.
That holds for `docs/`, `README.md`, the crate READMEs and crate-root docs, articles and
contributor pages. Writing a whole section from scratch, or replacing one, counts as a rewrite of
that section. An edit that leaves most of a section's sentences standing gets only the checks
above.

1. Fact sheet. It lists every fact of the current page as terse bullets, or for a new page every
   fact of the code it describes. Each bullet is checked against the code, and none copies a
   sentence from the page. A fact that another page owns, by the glossary's "Introduced on", is
   marked "link". The sheet also lists every other place that repeats the page's topic, pages and
   source comments alike. The same pull request cuts those to a link, except where that would
   cost the reader ([one home per fact](writing-guide.md#1-the-reader)).
2. Write. The writer gets the writing guide, the glossary and the brief, which is the fact sheet
   plus the page's reader, its goal and a target length. The writer doesn't get the old page. The
   length is a target, and the writing guide says what to do about a page that runs over. A brief
   asks for judgment (which case matters, what a failure means, who can skip a section) rather
   than for varied sentences. A writer that over-applies the newest rule it was given is better
   used as a reader.
3. Fact-check. Someone who didn't write the page compares it with the fact sheet and the code:
   every claim true, no fact lost by accident and every dropped one listed in the pull request,
   the code examples compiling, the links working. Build the C++ and Rust snippets where you can.
   The fact-check also runs the Before you finish list and greps the sibling pages for copied
   phrasing.
4. Blind read, for pages users read: the README, `docs/`, crate docs and articles. Two readers
   who haven't seen the guide get the new page and an unlabeled control, the old page or a
   well-regarded page from another project. They rate each for readability and for how
   machine-written it reads, and flag sentences. Readers mix up the labels, so have them
   name each document they score. To choose between two lengths, put both drafts in one packet
   rather than guessing. Fix what they flag.
5. Edits after the fact-check. Check each edited claim against the code and against the numbers
   on sibling pages. Write a fix from the code, not from the wording a reviewer suggested.
6. The pull-request review, aimed above all at the edits made after the fact-check.

## A sweep of comments or messages

A sweep goes through the comments or the messages of one area, such as a subsystem's sources or
the CLI's diagnostics.

1. Fact sheet, with an entry per comment block by file and line range. The entry gives the
   block's kind and each of its facts, checked against the code and marked true, false (with the
   correct fact and the evidence) or a cut candidate: an essay, history, a defense, a restatement
   or a duplicate. It notes what a reader changing that code needs and doesn't get, and flags
   what breaks comments-and-messages.md. A message's entry holds its text, when it prints, and
   everything that reads or quotes it. Every contract, number and example the old text states
   goes on the sheet ([the facts are the budget](comments-and-messages.md#comments)).
2. Write. Fix every false statement, and keep every invariant and reason a reader needs. A change
   log per file lists the false statements fixed, the facts dropped and where each lives now, and
   the incident stories and measurements cut. The pull-request description draws on it. A sweep
   that edits a file the Rust generator's copies include rebuilds them, as under
   [Every change to text](#every-change-to-text).
3. Prove that the edit touches only comments. Strip comments and whitespace from the old and the
   new file and compare the two. For C++ and `.proto` files, g++ strips them:

   ```sh
   uncomment() { g++ -w -fpreprocessed -dD -E -P -x c++ - | tr -d '[:space:]'; }
   f=include/rapidproto/runtime.hpp
   old=$(git show main:"$f" | uncomment); new=$(uncomment < "$f")
   [ -n "$new" ] && [ "$old" = "$new" ] && echo "comments only"
   ```

   It prints nothing when the files differ or a step fails, and the failing step's error shows
   above. The `g++` must be GCC itself, because Clang rejects `-fpreprocessed` and macOS installs
   Clang as `g++`. Whitespace inside a string literal isn't compared, so check any changed string
   in the diff yourself.

   No stripper for Rust ships in the repo, and g++ takes a lifetime such as `'a` for the start of
   a character literal, so a Rust file needs a tool that knows lifetimes and raw strings. In
   CMake, compare everything outside comments, minding quoted and bracket arguments. For
   `Cargo.toml`, compare the parsed TOML.

   Then measure each changed line's width in characters, look for a changed line with an odd
   number of backticks (a code span that rewrapping split), and read the partial edits for lost
   words.
4. Fact-check, then the pull-request review, then a pass that verifies the review's fixes.

A comment or a name may claim that a test pins something the test doesn't check. Then either the
test gets fixed, and shown to fail on a broken implementation, or the claim does. Which one is
the maintainer's call.
