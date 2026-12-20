# Comments and messages

This page is written for coding agents working in this repository, and the rules a human
contributor needs are in [CONTRIBUTING.md](../CONTRIBUTING.md).

A companion to the [writing guide](writing-guide.md) for the text that lives in code: API
comments, the comments the generators write, internal comments, help text, diagnostics, error
strings and build output. The guide's rules on plain words, evenness and emphasis apply here too.
This file adds what is specific to code.

## Comments

A comment says what the code cannot say for itself: what is guaranteed, what must stay true,
what the reader would otherwise get wrong. It does not argue for the decision, tell how the
code got this way, or restate the line below it.

There are three readers, and a comment is written for one of them.

Users read the public headers in [`include/rapidproto`](../include/rapidproto/) and the `///`
docs in the [Rust crates](../rust/README.md). They want the contract: what the function takes,
returns, fails on, and costs if the cost matters. One line for a simple accessor; a short
paragraph for a type. No implementation notes, no compiler history, no measurements. In C++ the
same `//` serves both audiences, so the contract comes first in its own paragraph, and anything a
contributor needs follows after a blank line, or moves to the `.cpp`. In Rust the split is
already the syntax: `///` for users, `//` for contributors.

Users also read generated code when something goes wrong. The banner says what generated it
and that it should not be edited. A comment inside generated code appears only where the reader
would otherwise ask (a `NOLINTNEXTLINE` reason, why prelude items are spelled in full). It is
one line and says the same thing in every file.

Contributors read everything else. For them a comment carries three kinds of content, and
nothing else:

- The invariant: what must stay true for the code around it to be correct. "`ptr` and
  `old_bytes` are the start and size of the last allocation; nothing after them is live."
- The reason, when a reader would otherwise change the code: "The file list comes from
  `git ls-files`, so untracked worktrees under the tree don't affect the result." One sentence. If
  the reason needs a paragraph, it needs a design note or a commit message, and the comment links to
  the test that pins it.
- The map: what this block is for, when the code doesn't show it. "Threaded fields, sorted by
  field number; the plan lookup beside it recovers the arena-specific member."

A `// SAFETY:` comment is the invariant kind: one sentence per condition the unsafe block
relies on.

What goes:

- The defense. "That is the exact silent-pass class this helper exists to close, so a failed
  mktemp is a red stage, not a quiet green" becomes "grep exits 2 on an error; treat that as a
  failed scan, not as no match". If the reader would not doubt the rule, don't defend it.
- The incident. "An agent's scratch worktree turned it red" and "a PR that broke it went green"
  go in the commit message. The comment keeps the rule the incident taught.
- The rejected alternatives. "Testing the character before the match cannot work here because
  ..." is three sentences about code that isn't there. One clause at most: "anchored on the
  whole `file:line:` head, since the preceding character is grep's own colon".
- Capitals for stress. ONLY, NOT, EVERY, IS, FIRST, WHOLE, THE. If a word must carry the
  sentence, put it at the end of the sentence. Exception: the conventional markers `TODO`,
  `FIXME`, `SAFETY`, `NOLINT`, and a banner's `DO NOT EDIT`.
- Grading words: deliberately, exactly, load-bearing, on purpose, by construction, "is the
  point", "not a style preference".
- Restating the code. `// Known little-endian: the raw 8-byte load IS the logical value` above
  a `memcpy` says what the line says. Comment the `#else` branch, which isn't obvious. The same
  goes for a doc line on a trivial private helper that repeats its name or its format string;
  a private function needs a comment only when it has a contract the signature doesn't show.
- Box-drawing banners with an argument inside. A section heading is a few words:
  `// SWAR packed-varint decode`.
- Comments addressed to the next agent ("lift it temporarily, regen, restore"). A procedure is
  a script or a step in [CONTRIBUTING.md](../CONTRIBUTING.md).

Shape. One idea per comment, two to four lines at most for a block comment, one line where one line
does. The first sentence is the one the reader needs. A comment above a function says what it does
and returns; a comment inside a function says why the next few lines are the way they are. Code font
for identifiers; plain words otherwise. Two of the writing guide's
[molds](writing-guide.md#molds-readers-recognize), describe-then-name and "X, not Y" where nobody
believed Y, have no place in a comment, and neither do dash asides. Vary the shape: a fragment is
fine (`// stderr kept apart: a grep warning is not a hit`), a long sentence is fine, and a list of
enumerators doesn't need the same two-sentence mold on every line.

The [100-column limit](../CONTRIBUTING.md#making-a-change) counts characters, not bytes; a
box-drawing character such as `─` takes three bytes and one column. When you edit part of a
paragraph, rewrap the whole paragraph.

When rewriting an existing comment, the facts are the budget, not the words. A rewrite can read
better than the original and still lose its facts: a dropped parameter contract, a dropped "every
entry consumes the tag first", a dropped concrete example of what a regex catches. Before you
cut, list every rule, contract, number and example the old comment states; each one survives,
moves to a better place, or is dropped on purpose and listed in the PR. A rule about a pattern
keeps one concrete example (`a package ending in rp, such as corp`). Don't rebut an objection the
comment never raised.

Before (an older comment in [`check.sh`](../check.sh)):

> The markdown docs are split across README / docs/ / architecture.md with heavy cross-linking,
> so a renamed heading or a moved page rots silently; validate every relative link (file +
> anchor).

After:

> Check every relative link and anchor in the markdown docs; a renamed heading breaks them
> silently.

Before (an older comment in [`arena_runtime.hpp`](../include/rapidproto/arena_runtime.hpp), 13
lines, abridged):

> The SWAR-kernel packed-varint decode for a LARGE span, pulled OUT of line -- shared across
> every `repeated <varint-type>` field of this element type ... RP_NOINLINE is the point: the
> generated decode() is flattened, so an inline copy of this ~2k-instruction kernel would be
> duplicated at every packed field ... One out-of-line copy, one call per large-span field,
> keeps decode() small. Only the kernel is out-of-lined ...

After:

> Decodes a packed varint span of at least `kPackedKernelMinSpan` bytes into `dst` and returns
> the element count, or `SIZE_MAX` with `err` set on a malformed varint.
>
> Out of line because the generated decoder (each message's `rp_decode_into`) is flattened, and
> inlining this kernel at every packed field would grow the decoder with the field count. The
> small-span loop stays inline; see `decode_packed_varints_small`.

## Messages

Help text. One line per flag, two columns, flags in the order a user meets them (inputs and
output first, then what to generate, then the arena options, then dry runs and diagnostics).
Every flag that takes a value is spelled the same way: `--flag <value>`. The description is a
verb phrase in the manual's words: "write the arena decoder", "add `has_unknown_fields()` to
every message", not "reserve the unknown-fields-present bit". A rule about the value ("cannot
be empty") belongs in the error for violating it, not in the help line. No parentheticals
longer than one word; "(repeatable)" and "(default: .)" are fine. A flag that writes a file
names the file (`<stem>.rp.stream.hpp`); a flag that reads a file of a given format says where
the format is documented, in three words at most. Group the flags under short headings when
there are more than ten.

Diagnostics follow the compiler convention: `file:line:col: error: message` when there is a
location, `error: message` when there is not. The message is lowercase, has no trailing period,
names the offending thing in single quotes, and says what is wrong in the user's terms: "unknown
type 'Foo' in message 'A'". It fits one line. If the user needs to know what to do instead, a second
line starting with `note:` says what to do, not why the rule exists:
`note: drop the whole oneof, or leave the member decoded`. A diagnostic doesn't explain the
mechanism behind the rule. A usage error prints the one-line usage, not the whole flag table.

Error strings in Rust `Display` impls are lowercase, without a trailing period, and short
enough to sit after a colon in someone else's message: "truncated input", "depth limit
exceeded". They name the thing, not the kind name ("missing required field", not
"MissingRequired"). An error carrying a position says where in the same string. An error
string is one line with no `note:`; it will be printed inside someone else's message, so the
"what to do" belongs in the item's docs, not in the string. Panics and `expect` messages say
what was expected, lowercase ("the embedded generator is a valid module"). C++ error enums get
a function that returns the same kind of string, so a user can print one.

Across a set of messages, the shape may repeat (cause, then hint) but the words should not.
Four hints that all begin "to X, use Y", or two warnings that share a clause word for word, are
the regularity a reader picks out as generated. Write each hint as you'd say it for that case.

Build output. A `cargo:warning` is one sentence, says what happened and what to do, and puts
the variable part at the end: `rapidproto-build fell back to the slower wasm generator because
the native one did not build: {reason}`. A second warning line, if needed, gives the fix. CMake
`STATUS` messages start with the project name and say what was skipped and why in one clause:
`rapidproto: zlib not found, skipping the osm-pbf example`. `FATAL_ERROR` messages name the
function and the argument: `rapidproto_generate(app): PROTOS is required`. No `--` dashes, no
capitals for stress, no "NOT".

Wording. Messages use the [glossary](glossary.md)'s terms: arena decoder, streaming decoder,
decode profile, `has_unknown_fields()`, raw field. A user who reads the help, then the manual,
meets one vocabulary.

## Before you finish

1. Who reads this comment? Is the contract first and alone for a user?
2. Does the comment state the invariant or reason without defending it? Could the reader
   reconstruct the rule from it without the history?
3. Any capitals for stress, any grading word, any rejected alternative, any incident?
4. Does any comment restate the line below it?
5. Help: every value flag spelled `--flag <value>`? Descriptions in the manual's words?
6. Diagnostics: `file:line:col: error: message`, lowercase, no period, quoted name, one line?
7. Error strings: lowercase, no period, name the thing?
8. Build output: one sentence, variable part last, no dashes or capitals for stress?
