# Security policy

You can decode untrusted input with RapidProto's generated decoders. The threat model below says
what they promise and the three things you have to do for the promise to hold. Input that breaks
it is a vulnerability, which you can [report privately](#reporting-a-vulnerability).

## Threat model

Schemas are trusted, since they're part of your build. RapidProto promises correct generated code
only for schemas that protoc would accept. Anything you pass to a generated decoder's `decode` is
untrusted input and may be malformed.

No input, well-formed or not, can make a decoder crash, hang, read or write out of bounds, recurse
without bound or reach undefined behavior. CI checks this by fuzzing every decoder except the Rust
streaming one under sanitizers. In Rust a panic counts as a crash. The promise covers the C++
decoders, the C++ runtime headers, the generated Rust code and the `rapidproto` crate. The crate's
docs have a section on
[untrusted input](https://docs.rs/rapidproto/latest/rapidproto/#untrusted-input). The promise also
covers the code you run on a decoded message: the accessors, `rapidproto::dump` from
the C++ [debug dumper](https://github.com/VeaaC/rapidproto/blob/main/docs/dumper.md), and the
generated Rust `Debug` impls and opt-in serde `Serialize` impls.

When a decoder reads
[malformed input](https://github.com/VeaaC/rapidproto/blob/main/docs/semantics.md#malformed-input),
the decode fails with an error. Not every decode reads every byte. Malformed bytes in parts a
decode skips don't fail it. The streaming decoder doesn't look inside a sub-message that no handler
decodes, for example, and a
[decode profile](https://github.com/VeaaC/rapidproto/blob/main/docs/profiles.md) skips the fields
it drops.

The arena decoder's
[depth limit](https://github.com/VeaaC/rapidproto/blob/main/docs/arena.md#depth-limits) makes a
decode fail once sub-messages and groups are nested over 100 levels. The streaming decoder has no
depth limit for sub-messages, because your handlers decode them by calling `decode`. In the arena,
a decoded message can be many times larger than its input, and an arena keeps growing until it
reaches its capacity limit, if it has one. A decode that would pass the limit fails. The streaming
decoder doesn't allocate, so any allocation during a streaming decode comes from your handlers.

For the promise to hold, in C++ and in Rust alike, you have to:

1. Give every arena you decode untrusted input into a
   [capacity limit](https://github.com/VeaaC/rapidproto/blob/main/docs/arena.md#limiting-memory)
   with `Arena::set_capacity_limit`, and decode with `decode`. `decode_owned` creates an arena of
   its own, which you can't limit.
2. Have a streaming handler that follows a recursive schema count the levels and stop at
   [a limit of its own](https://github.com/VeaaC/rapidproto/blob/main/docs/streaming.md#sub-messages).
3. Decode on a thread with stack enough for 100 levels.
   [How much that is](https://github.com/VeaaC/rapidproto/blob/main/docs/semantics.md#malformed-input)
   depends on the build and the schema. A debug build, or a recursive message type with many
   fields, can need more than a spawned Rust thread's default stack or the 1 MB a Windows program
   starts with, and the README gives the linker flag for a
   [bigger stack on Windows](https://github.com/VeaaC/rapidproto/blob/main/README.md#compatibility).

## In scope

- A crash, panic or hang, an out-of-bounds read or write, unbounded recursion, or undefined
  behavior caused by input to a decoder, the runtime or code that reads a decoded message.
- A decode that goes past a documented limit instead of failing, such as the depth limit or a
  capacity limit you've set.

## Out of scope

- A decode that returns a wrong value, or accepts malformed input it should have rejected, without
  any of the in-scope effects. That's an ordinary bug for a public issue.
- Out-of-range values. An `int32` sent a wider varint keeps its low 32 bits and a `bool` sent 2
  reads as true, as in protobuf.
- Enum numbers the schema doesn't list. Every enum is open, in proto2 as well.
- Invalid UTF-8 in a `string` field, which the decoders
  [don't check](https://github.com/VeaaC/rapidproto/blob/main/docs/semantics.md#strings-and-utf-8).
- Arena growth with no capacity limit set.
- A stack overflow from streaming handlers that recurse without counting levels, or from a stack
  too small for the depth limit.
- A malicious schema. If the schema reader crashes on a malformed one, report that in a public
  issue too.
- Benchmarks, tests and examples.

## Reporting a vulnerability

Report a suspected vulnerability through GitHub's
[private vulnerability reporting](https://docs.github.com/en/code-security/security-advisories/guidance-on-reporting-and-writing-information-about-vulnerabilities/privately-reporting-a-security-vulnerability),
which you'll find on the repository's Security tab under "Report a vulnerability". Please don't
open a public issue for it. A report is easiest to act on with the input that triggers the
problem, the schema, the RapidProto version, and the compiler or Rust toolchain you built with.
RapidProto is pre-1.0 and maintained on a best-effort basis. Only the latest C++ release and the
latest release of the Rust crates are supported.

## Testing

The C++ [fuzz targets](https://github.com/VeaaC/rapidproto/blob/main/CONTRIBUTING.md#fuzzing)
for the wire reader, both decoders and the schema reader run under AddressSanitizer and
UndefinedBehaviorSanitizer, and a UBSan report fails the run. On every pull request and push to
main, CI runs each target for 30 seconds from the committed seeds and runs the whole C++ test suite
under the same sanitizers plus LeakSanitizer. The Rust fuzz target runs the same way under
AddressSanitizer, decoding each input with the generated arena decoders and printing every message
through `Debug`. Miri runs the `rapidproto` crate's tests and the generated-code tests on every pull
request. The Rust streaming decoder, most C++ accessors, the C++ debug dumper, the `Serialize`
impls and code generation have tests but aren't fuzzed.
