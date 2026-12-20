# RapidProto writing guide

This guide is written for coding agents working in this repository; human contributors find what
they need in [CONTRIBUTING.md](../CONTRIBUTING.md).

You're writing for a developer who opened this page for the first time. Write the way a good
engineer explains something to a colleague at the next desk: in order, in plain words, with the
code in front of you.

Nothing in this guide is to be applied evenly, and that rule comes before all the others. Text
that uses its devices at a steady rate reads as generated, whatever the devices are: every term
glossed the same way, every sentence the same length, a reason after every fact, a contraction in
every paragraph, an aside placed once per section. Use a device where you'd naturally use it, let
it cluster, and leave most of the page plain. If a reader can see the rule, you've over-applied it.

## 1. The reader

Decide who the reader is before you write, and then don't announce it. A getting-started page
assumes someone who knows Protobuf and Rust and nothing about RapidProto; a profiles page assumes
someone who has used the arena decoder; an internals article assumes someone who knows what a
branch predictor is. The page doesn't say "this page assumes" or "this page lists"; it starts.

Define only the terms this page introduces. The [glossary](glossary.md) says which page owns each
term. On any other page, use the word and link to its home the first time. A reader who needs the
definition will click; a reader who doesn't will notice being talked down to. Protobuf's own words
need no definition except in an article about them.

Say what it is before you say about it. The first paragraph says what the thing is and what the
reader will be able to do. It doesn't summarize the page. Then an example, then the rules, then
limits and comparisons with protobuf.

Code before explanation. On a tutorial or manual page the code block comes first and the prose
under it points at what the reader just saw. Every identifier the prose names appears in a code
block.

A reason only where the reader would ask why. "Set the capacity limit before decoding; the arena
checks it as it grows" answers a question. "The sweep is out of the default gate deliberately,
because it is a compatibility check" defends a decision nobody questioned.

Leave out what every tool does. A reader already assumes that an unknown flag is an error and that
a missing file fails the run. Spend the words on what RapidProto does that they couldn't guess.

Give the main case room. A page that covers every edge case reads as generated, and the case most
readers came for gets lost among the others. Cover what this reader needs, and leave the rest to
the reference page, with a link.

Each fact has one home. State it in full on one page and link from the others. The glossary and
the [fact sheet](review-process.md#a-new-page-or-a-rewrite) give you meaning, not sentences: two
pages carrying the same sentence tell the reader one template wrote both. Say it in this page's
words, or link. The rule stops where following it would cost the reader. An index keeps a one-line
description for each entry, and a page shows a four-line snippet rather than sending the reader to
another page for it.

The length in the [brief](review-process.md#a-new-page-or-a-rewrite) is a target, not a cap. When
the facts don't fit, never compress sentences to make room. Pick what serves the reader. You can
let the page run longer. You can move detail only some readers need to the page that owns it and
link there, when following the link costs the reader nothing. If that page doesn't hold the fact
yet, list it in your notes for its rewrite. Or you can cut facts the page's goal doesn't need. Say
in your notes which you chose. Terse is not the goal; clear is. Never drop a noun or an article to
save words ("without any the package root is searched"): a sentence the reader has to reread is
worse than a longer one. The brief's own phrasing counts as fact-sheet text: rephrase it, or
readers will meet the same sentence on three pages.

## 2. The prose

One point per sentence, which is not one fact per sentence. A sentence carrying a condition is
longer than one stating a rule, and a paragraph should show that. If three sentences in a row
have the same length and shape, join two or split one.

A paragraph is as long as its point. Some are one sentence; some follow a thought for seven.
But a one-sentence paragraph is for a one-sentence point, never for emphasis: "RapidProto only
decodes." standing alone reads as a device.

Connectives where the link is real. Because, so, if, when, but are how prose hangs together, and
a page with none is a list. A reason hung on every sentence reads like a reasoning trace. Most
sentences take no connective. "Which means", "therefore" and "this means that" are out.

Before:

> `rapidproto` is the runtime, the code the generated decoder depends on. The arena is the
> memory the message is allocated in, handed out by moving a pointer forward and freed all at
> once, so `decode` returns `&Person` rather than an owned value. Strings and bytes are not
> copied into the message either but borrow from the input, so the message needs both the input
> and the arena to outlive it.

After:

> `decode` returns a `&Person` that lives in the arena. Strings aren't copied; `name()` points
> into `input`. Keep both `input` and `arena` alive as long as you use the message.

Contractions, asides, first person. Use them as you'd use them talking. Don't ration them to one
per paragraph and don't strip them out. An aside in parentheses or after a dash is fine when the
thought would break the sentence as a clause; a second thought bolted on because you didn't want
a new sentence is not, and neither are two parentheticals in one sentence.

Plain verbs and plain words. Decode, skip, fail, return, read, keep. Not materialize, leverage,
suit. Don't give the mechanism intentions ("the length says a lot"). Don't grade your own work:
realistic, careful, honest, simply, exactly, deliberately, by design. If a claim needs weight,
give the number. Use American spelling: behavior, summarize, analyze.

Don't turn a fact into a tagline. "Copies nothing it can borrow", "Decoding is all it does, and
it does it quickly" and "The numbers compare designs as much as code" are facts made into slogans,
and readers mark lines like these as manufactured before anything else. If a sentence sounds
quotable, say the plain fact instead.

Back up an absolute. "Never crashes on malformed input" invites "how do you know". Put the
evidence or the limit in the sentence: "fails with an error on malformed input; the decoders are
fuzzed under ASan".

No emphasis in body text. No bold run-in labels, no bold on the halves of a contrast, no italics
to stress a word. If something must stand out, give it its own sentence or heading. The one
exception is a glossary, whose entries open on their term in bold so a reader can find them. Code
font is for identifiers, flags, file names and literal values only.

Before:

> Reading a dropped field is a **compile error**, not a silent default.

After:

> A dropped field has no accessor, so reading it is a compile error.

Keep the subject when you restate a fact. "`Person` is an arena decoder" drifted from "`Person`
has an arena decoder". When in doubt, say it the way the code says it.

Numbers. Baseline in the same sentence or the table header. A gain is "1.5 times" or "50%
faster", a loss is "10% slower", never "0.9 times". Name what each benchmark is the first time
it appears. In benchmark text the numbers come first and the conclusion after them. Nothing
committed names machine specifications, such as a CPU model or a core count.

Headings are plain noun phrases: "Error handling", "Dropping a field". Not questions, puns,
dash-titles, or "Result". No heading for a one-line topic; fold it into a neighbor. Don't give
every heading the same grammatical shape (six gerunds in a row).

Lists are for items of one kind the reader scans, each a line or two. Tables are for lookups
with short cells. Anything that needs a paragraph is a paragraph under a heading.

Every page, file, type or external document you mention is a link the first time. In rustdoc,
intra-doc links. The docs the [Rust generator](../src/rustgen/generator.cpp) writes are the
exception: they link only within the user's crate, because a user's `cargo doc --no-deps` can't
reach the runtime's pages and rustdoc then prints the link as its raw path. They name runtime
items such as `ErrorKind::InputTooLarge` in code font.

Code examples compile in context, fit in one look, and handle failure the way you want readers to
(check the pointer, propagate the error). Comments say what the code doesn't show ("points into
input"), not what the line does. Show enough control flow that the reader sees where each jump
lands.

### Molds readers recognize

Each of these is fine once if it's the natural way to say the thing. Twice on a page, or once in
a prominent place, and readers name it.

- Announcing a count, then enumerating ("Two things make that comparison softer ...").
- The same appositive gloss on term after term ("an arena, memory that ...").
- Describe-then-name ("This switch is the hub." "This chain is the threading.").
- "X, not Y" where nobody believed Y, especially as a paragraph closer.
- "X is what makes Y work"; "X versus Y" as an abstract topic sentence; "Of the five, ...".
- A colon that delivers a punchline; "X or not" tails.
- Any default joiner. Banning one makes the writer reach for another, and a page written without
  semicolons fills up with ", and" joins instead. Most sentences should just end. When two clauses
  belong together, the link decides how to join them: a "because" or "when" clause, a semicolon
  now and then, a dash, a parenthesis. Never "and" between unrelated facts.
- Several paragraphs in a row that open on the same subject ("RapidProto generates ...",
  "RapidProto reads ...", "RapidProto has ...").
- Explaining what the reader's language already defines: what a `std::string_view` is, or a
  function signature restated in words next to the code.
- Opening with three parallel use cases ("Reach for it when you A, when you B, or when you C").
  Name the main case and mention one more in passing.
- Pre-empting an objection with a matched pair ("can't come out ahead ..., and the compiler
  can't drop any of it").
- Restating a clause plainer ("prost is the baseline in every row").
- A trailing appositive that passes judgment on a number ("..., the fairer figure if ...").
- Closing paragraphs on a "[file] covers X" pointer.
- A disclaimer answering a question nobody asked ("Threading is always on; there is no flag").
- A two-word sentence dropped in for rhythm ("You include them.").
- An aphorism to close a section ("Guessing wrong only costs time."). End on the last fact.
- A method list flattened into prose: four sentences in a row shaped "[`Config::x`] verbs Y".
  Use a list, or explain one method and name the others.
- A methodology paragraph before the content. Context goes in a clause of the first sentence
  that needs it ("Against the previous step, measured with clang 20, ...").

## 3. Page types

Landing README. First paragraph: what it generates, from what, for which languages, and the one
thing that sets it apart, with one headline number per language and a link to the benchmark
page. Then the two decoders, two or three sentences each. Then what it doesn't do. Then the quick
start, which must work when pasted. A small table comparing the decoders is fine. Links to
manual, contributing and security at the end, one line each. No feature list.

No origin story, such as a first-person "I wrote it because ..." paragraph. After what it
generates, state the claim the numbers below it back up, and keep why it's fast to a clause and a
link to the article that owns it. Readers trust a page that argues against itself, so say plainly
when not to use it. ripgrep's
[Why shouldn't I use ripgrep?](https://github.com/BurntSushi/ripgrep#why-shouldnt-i-use-ripgrep)
is the model. Show each decoder in a few lines of code rather than describing its API in prose.

Keep only what a newcomer needs on the way to the first decode. Platform workarounds, build-time
tuning, the post-1.0 stability policy and CLI alternatives belong on the pages that own them. Here
they get one sentence and a link.

Manual page. Opening paragraph: what this part does and when you want it. A complete example
with its result. The normal behavior organized by what the reader does, under plain headings.
Then limits and differences from protobuf. Links in the text where needed; no italic strip at
the top, no "See also".

Reference. A table with short cells in lookup order. Anything longer than a phrase gets a
paragraph under the table headed by its name. A real example of the output (a directory listing,
an error message) is worth more than a paragraph describing it.

Tutorial. The goal in the first sentence, in the reader's terms. Steps in the order the reader
performs them, each a code block with its explanation under it. Show the output. A tool the
reader needs only for one step (protoc to make a test file) is introduced in that step. One short
paragraph on where to go next.

Example. An example program, its README and any page that walks through it teach how to use
RapidProto on real data. They don't teach how to build the best parser for that data's format,
so cut the format's own craft and the tooling around it, and keep what the reader needs to follow
the decoding.

Benchmark page. The table first, then one paragraph on what was measured against what, the
payload in a sentence, and compiler and library versions in a line. Caveats that change the
reading (UTF-8 validation, ownership differences) go right after the table, with numbers. Method,
noise and reproduction after that, written for someone who wants to run it. Say that the numbers
are ratios from one machine and that absolute throughput depends on the CPU.

Article. Open with the result or the idea in plain terms, then two sentences of context: what
series, what baseline, what compiler. Each change in the same shape: what was slow and why, what
changed, what it gained, what it cost. Give the real mechanism behind a cost (a mispredicted
branch, not "a failed compare"). A code sketch per change showing the whole control flow. Don't
restate the mechanism before the results. First person and "we tried X first" are welcome.

Rustdoc. Crate root: what the crate is, how it's used with its companion crate, one example,
then a section per thing a user must know. Item summaries follow
[std](https://doc.rust-lang.org/std/)'s habits (a sentence for a type, "Returns ..." or a noun
phrase for a method as fits), not one shape for all. The body gives the contract: arguments,
return, failures, cost if it matters. A type's docs say what it's for and how its pieces fit, not
what each method does. For users only: nothing about plans, the C++ version, internal rationale
or measurements. Generated-code-only items are `#[doc(hidden)]`.

Personal post. First person. What you built, why (the problem or workload that started it, in
the first two paragraphs), what you found, what you want from the reader. Limits as plainly as
results, with numbers. If you say the code was written with LLM help, the prose has to sound
like you or readers will assume it wasn't. One or two code examples. No headings under 600 words.

Code comments, help text, diagnostics, error strings and build output have their own short
guide, [comments-and-messages.md](comments-and-messages.md). The rules above on plain words,
emphasis and evenness apply there too.

## 4. Before you finish

Read the page once as its reader. Then:

1. Does the first paragraph say what this is and what the reader will do with it, without
   summarizing the page or announcing the reader?
2. Is any term glossed that this reader knows? Any term this page introduces left unexplained?
3. Count appositive glosses ("X, a Y that Z"), ", so", "which means", semicolon pairs, "X or
   not". If any appears more than twice, it's a pattern. Count the reasons hung on instructions
   ("because", "since", "so that", "without them"): keep one only where the reader would
   otherwise do the step wrong. A because-clause on nearly every instruction is one of the
   plainest signs of machine-written text.
4. Read the whole page aloud. Do paragraphs differ in length? Do the contractions and asides
   fall where you'd say them, or one per paragraph? Is anything a slogan?
5. Is any sentence copied from the glossary or fact sheet? Say it your way or link.
6. Code before explanation, output shown, failure handled in the example?
7. Any bold or italic in body text? Any sentence with two qualifications?
8. Any grading adjective? Cut it or give the number.
9. Each number next to its baseline, losses as "N% slower", each benchmark named? Any machine
   specification?
10. Every page, file and type a link? Any fact owned by another page? Link instead.
11. Anything every tool does, or an edge case this reader didn't come for? Cut it or link the
    reference.
12. Did a restatement change a fact's subject? Check against the code or brief.
13. Over the length target? Fine if every sentence earns its place. Otherwise move detail to the
    page that owns it, or cut facts. Never shorten sentences to fit.
14. Rustdoc: nothing about plans, C++ or internal reasons.
15. Is any fact, or any link, given twice on the page? Say it once, where the reader first needs
    it.
