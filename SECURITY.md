# Security policy

You can decode untrusted input with RapidProto's generated decoders. Here's what they promise
when you do, what stays your job, and how to report input that breaks the promise.

## Threat model

Schemas are trusted, since they're part of your build. Generated code is promised correct only
for a schema that protoc would accept. Anything you pass to a generated decoder's `decode` is
untrusted input and may be malformed.

No input, well-formed or not, can make a decoder crash, read or write out of bounds, recurse
without bound or reach undefined behavior; CI fuzzes the decoders under sanitizers to check it. In
Rust a panic counts as a crash. The promise covers both C++ decoders and the C++ runtime headers,
the generated Rust code and the `rapidproto` crate, whose docs have a section on
[untrusted input](https://docs.rs/rapidproto/latest/rapidproto/#untrusted-input). It also covers
the code you run on a decoded message: the accessors, `rapidproto::dump` from the C++
[debug dumper](https://github.com/VeaaC/rapidproto/blob/main/docs/dumper.md), and the generated
Rust `Debug` impls and opt-in serde `Serialize` impls.

When a decoder reads
[malformed input](https://github.com/VeaaC/rapidproto/blob/main/docs/semantics.md#malformed-input),
the decode fails with an error. Not every decode reads every byte, and damage in bytes a decode
skips doesn't fail it. The streaming decoder doesn't look inside a sub-message that no handler
decodes, for example, and a
[decode profile](https://github.com/VeaaC/rapidproto/blob/main/docs/profiles.md) skips the fields
it drops.

The arena decoder's
[depth limit](https://github.com/VeaaC/rapidproto/blob/main/docs/arena.md#depth-limits) makes a
decode fail when sub-messages and groups nest more than 100 levels deep. The guarantee assumes the
thread has enough stack for those 100 levels. That's more than the 1 MB default for a C++ program
[on Windows](https://github.com/VeaaC/rapidproto/blob/main/README.md#compatibility) or a spawned
thread's 2 MiB in an unoptimized Rust build.

The streaming decoder has no depth limit for sub-messages, because your handler decodes them by
calling `decode`. A handler that recurses through untrusted input has to
[count the levels](https://github.com/VeaaC/rapidproto/blob/main/docs/streaming.md#sub-messages)
itself.

A decoded message can take many times its input's size in arena memory, and an arena has no limit
until you give it a
[capacity limit](https://github.com/VeaaC/rapidproto/blob/main/docs/arena.md#limiting-memory) with
`Arena::set_capacity_limit`. A decode that would go past the limit fails. `decode_owned` creates
an arena of its own that you can't limit, so for untrusted input use `decode` with an arena you've
limited. The streaming decoder allocates nothing, but your handlers may.

## In scope

- A crash, panic or hang, an out-of-bounds read or write, unbounded recursion, or undefined
  behavior caused by input to a decoder, the runtime or code that reads a decoded message.
- A decode that goes past a documented limit instead of failing: the depth limit, the limit on
  nested groups, or a capacity limit you've set.

## Out of scope

- Out-of-range values. An `int32` sent a wider varint keeps its low 32 bits and a `bool` sent 2
  reads as true, as in protobuf.
- Enum numbers the schema doesn't list. Every enum is open, in proto2 as well.
- Invalid UTF-8 in a `string` field, which the decoders
  [don't check](https://github.com/VeaaC/rapidproto/blob/main/docs/semantics.md#strings-and-utf-8).
- Arena growth with no capacity limit set, which includes every arena `decode_owned` creates.
- A stack overflow from streaming handlers that recurse without counting levels, or from a stack
  too small for the depth limit.
- A malicious schema. If the schema reader crashes on a malformed one, that's an ordinary bug for
  a public issue.
- Benchmarks, tests and examples.

## Reporting a vulnerability

Report a suspected vulnerability through GitHub's
[private vulnerability reporting](https://docs.github.com/en/code-security/security-advisories/guidance-on-reporting-and-writing-information-about-vulnerabilities/privately-reporting-a-security-vulnerability),
which you'll find on the repository's Security tab under "Report a vulnerability". Please don't
open a public issue for it. RapidProto is pre-1.0 and maintained on a best-effort basis. Fixes go
only into the latest C++ release and the latest release of the Rust crates.

## Testing

The C++ [fuzz targets](https://github.com/VeaaC/rapidproto/blob/main/CONTRIBUTING.md#fuzzing)
for the wire reader, both decoders and the schema reader run under AddressSanitizer and
UndefinedBehaviorSanitizer, and a UBSan report fails the run. On every pull request and push to
main, CI runs each target for 30 seconds from the committed seeds and runs the whole C++ test suite
under the same sanitizers plus LeakSanitizer. The Rust fuzz target runs the same way under
AddressSanitizer, decoding each input with the generated arena decoders and printing every message
through `Debug`. Miri runs the `rapidproto` crate's tests and the generated-code tests. The Rust
streaming decoder, the C++ debug dumper, the `Serialize` impls and code generation have tests but
aren't fuzzed.
