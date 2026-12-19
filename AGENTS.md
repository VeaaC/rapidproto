# Instructions for coding agents

[CONTRIBUTING.md](CONTRIBUTING.md) applies to you as to any contributor: building, the gate and
its tiers, what a new test file, header or page has to be registered in, goldens, the Rust
crates, fuzzing and releasing. Before you change code, read Part I of
[architecture.md](architecture.md#part-i-overview) for the terms, rules and invariants, and
[SECURITY.md](SECURITY.md#threat-model) for the threat model. Text you write, comments and commit
messages included, follows the [writing guide](contributing/writing-guide.md),
[comments-and-messages.md](contributing/comments-and-messages.md) and the
[glossary](contributing/glossary.md). [review-process.md](contributing/review-process.md) says
which checks it needs.

## One job at a time

Run one gate, build or benchmark at a time, and time a benchmark with nothing else running. Two
builds at once have produced false failures, such as a clang-tidy run that read a file another
build was rewriting, and they skew each other's timings.

## Undefined behavior

No input may crash a decoder or lead to undefined behavior
([Making a change](CONTRIBUTING.md#making-a-change)). A debug assertion doesn't enforce that,
since release builds leave it out. Where a real check is cheap, write one.

In Rust, no safe function, `#[doc(hidden)]` macro or safe trait the runtime relies on may let safe
code cause undefined behavior. Keep each `unsafe` block small, with a `// SAFETY:` comment that says
what it relies on, and prefer a contract the compiler checks to an `unsafe` promise.

## Code

Leave no dead code. When a change makes a function, a parameter or a branch unreachable, remove
it whole. Prefer the simplest design, and add a guard or a cutoff for a cost you fear only once a
measurement shows the cost.

Don't `#ifdef` on the compiler to win on one compiler at the other's expense. Compiler-specific
attributes go through portable macros such as `RP_FLATTEN` in
[`runtime.hpp`](include/rapidproto/runtime.hpp), which expand to nothing on a compiler they don't
know.

## Checking your work

Mutation-check every test you add or fix: break the property it pins, make sure the build picked
up the broken code, watch the test fail, then restore the code. Prove that an edit meant to touch
only comments did, with the comparison in step 3 of a
[sweep](contributing/review-process.md#a-sweep-of-comments-or-messages).

## Performance claims

Measure a performance claim rather than reason your way to it. Throughput is what counts.
Instructions per byte don't move with code placement, so they reveal changes that the timing noise
hides, but a change can raise them and still run faster. Read the profile and the assembly before
you name the cause of a gain or a loss.
[docs/benchmark-method.md](docs/benchmark-method.md) explains how a number is made and how much
it varies between runs and builds.

## Commits and pull requests

Stage files by name. Never `git add` a directory or run `git add -A`, because untracked build
output, such as Cargo's `target/` directories, sits in the tree. Commit messages and pull-request
descriptions follow the rule under Making a change and carry no tool attribution: no
`Co-Authored-By:` trailer, no "Generated with" footer.

Committed files, commits and pull requests don't refer to private notes, plans or session files,
and they leave out machine specifications, as the writing guide's
[numbers rule](contributing/writing-guide.md#2-the-prose) says.

## When something is off

If something behaves unexpectedly, or a fix would change behavior or scope, stop. Report it to the
maintainer with what you saw, the evidence and the options, rather than working around it.
