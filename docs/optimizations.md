# One optimization at a time

RapidProto generates a decoder for each message in a protobuf schema. Its C++
[arena decoder](arena.md) reads a message's bytes into a struct generated for that message. Most of
its speed comes from seven optimizations. We switched all seven off in the shipped code, then put
them back one at a time and measured after each. Together they take the decoder from 2.4 to 6.1
times the throughput of
[protoc's generated code](https://protobuf.dev/reference/cpp/cpp-generated/) on `Dataset`, a
benchmark payload of mixed records. RapidProto also generates a [streaming decoder](streaming.md),
which passes the fields you ask for to your [handlers](streaming.md#handlers) instead of building
a message. It comes up once here, where forced inlining changed it most.

## How a decoder reads protobuf

On the wire a message is nothing but its fields, one after another, each made of a tag and a value.
The tag holds the field's number, which the schema assigns, and the wire type, which says how the
value is stored. It's written as a varint, seven bits per byte with the low bits first. Every byte
but the last has its high bit set. Since a tag's value is the field number times eight plus the
wire type, the tags of fields 1 to 15 fit in one byte.

Most numbers are varints too, while `double`, `fixed32` and the other fixed-width types take 4 or 8
bytes. Strings, bytes, sub-messages and packed arrays are length-delimited, with a varint length in
front of their bytes. A repeated number field can arrive as one tagged value per element, or as a
packed array that holds its elements back to back in one length-delimited value under a single
tag. The protobuf [encoding guide](https://protobuf.dev/programming-guides/encoding/) covers the
rest.

Take this example message:

```proto
message Item {
  string name = 1;
  uint32 id = 2;
  repeated string tags = 3;
}
```

With `name = "ab", id = 150, tags = ["x"]` it encodes to ten bytes. Its first byte, `0x0a`, is the
tag of field 1 with wire type 2, length-delimited. The value 150 needs more than seven bits and
takes two bytes, `0x96 0x01`.

![The ten bytes 0a 02 61 62 10 96 01 1a 01 78 split into three fields, with the tag 0x0a worked out as field 1, wire type 2, and the varint 0x96 0x01 as 150.](ladder/diagram-wire.svg)

A decoder for this message is a loop. It reads a tag, picks the field by its number, checks the wire
type against the schema and decodes the value into the field's member of the struct. The arena
decoder allocates the struct and its arrays from its arena, where an allocation usually only moves a
pointer forward and everything is freed at once.

## The baseline

With all seven optimizations off, the loop for the example message comes down to this:

```cpp
// The baseline's loop for the example message, with plain names; error checks and the readers'
// bodies are left out.
while (p < end) {
    Tag tag;
    p = read_tag(p, end, &tag);  // a varint, split into field number and wire type
    switch (tag.field) {
    case 1:  // name
        if (tag.wire != WireType::Len) break;
        p = read_length_delimited(p, end, &bytes);
        msg.name = copy_to_arena(bytes, arena);
        continue;
    case 2:  // id
        if (tag.wire != WireType::Varint) break;
        p = read_varint(p, end, &value);
        msg.id = static_cast<std::uint32_t>(value);
        continue;
    case 3:  // one element of tags
        if (tag.wire != WireType::Len) break;
        p = read_length_delimited(p, end, &bytes);
        *append(msg.tags, arena) = copy_to_arena(bytes, arena);
        continue;
    }
    p = skip_value(p, end, tag);  // an unknown field, or a wrong wire type
}
```

`append` starts an array with room for four elements and doubles it when it's full, copying the
elements over. `copy_to_arena` copies the string's bytes into the arena. Every build in the series
checks the input as thoroughly as the shipped decoder does (see the
[decoding rules](semantics.md)).

We measured in September 2026 with clang++-20 and protoc from libprotobuf 4.25.3. Each figure is
the arena decoder's throughput over protoc's on the same input in the same program, each
throughput the median of five runs. Where a change needs explaining, we also give two figures from
the CPU's counters. Instructions per byte of input measure how much work the decoder does, and
instructions per cycle how smoothly that work runs. [Benchmarks](benchmarks.md) has today's
figures. Every chart shows the same benchmarks, whole messages first:

- [`Dataset`](benchmarks.md#c): 2,000 proto3 records that mix numbers, strings and sub-messages,
  each with a packed array of five `int32`.
- `google_message1`: a 228-byte proto2 message from
  [Google's benchmark payloads](benchmarks.md#googles-benchmark-payloads).
- `scalar records (dispatch-bound)`: 20,000 records of small numeric fields and two small
  sub-messages, the fields always in the same order and nearly all of them present. Most of the
  time goes to finding out which field comes next.
- `osm_blocks`: the 246 data blocks of an
  [OpenStreetMap extract](benchmarks.md#openstreetmap-data) of Bremen, decompressed before timing.
  They're mostly packed arrays.
- `packed double(fixed)`: 200 messages, each one packed array of 1,000 `double`s.
- `rv fx1`: arrays of a million packed varints, every one a single byte, from the
  [`rv` pools](benchmark-method.md#payloads).
- `rv mix13`: the same, with varints of one to three bytes in a uniform mix.

![Bar chart of the baseline build: the arena decoder's throughput as a multiple of protoc's on each benchmark, from 2.4 on Dataset down to 0.56 on packed double(fixed).](ladder/ladder-step0.svg)

Each bar is one of those figures, and the dashed line marks protoc. In the step charts, the part of
a bar that a step changed is blue for a gain, orange for a loss and grey when the change is within
that benchmark's noise. We take the noise to be how far protoc's own throughput on the same input
drifted across the builds, or 3% where that's less. For `scalar records` it's about 20%, which
keeps its gains of 18% and 16% at steps 4 and 6 grey.

## Borrowed strings

In the baseline every non-empty string cost an allocation and a copy. The decoder took room for the
string from the arena, copied its bytes there with `memcpy` and stored a pointer to the copy. Now it
leaves the bytes where they are, in the input you passed to `decode`, and stores a pointer to them.
Nothing is allocated or copied. In both builds the field is the same 12-byte `ArenaString` of
pointer and length, with an accessor that returns a `std::string_view`.

![In the baseline the string "/index.html" is copied from the input into the arena; with borrowed strings the field in the arena holds a pointer into the input and a length.](ladder/diagram-strings.svg)

`Dataset` decoded 42% faster and used 1.03 MB of arena memory instead of 1.23 MB.

![Bar chart of step 1, borrowed strings: Dataset gains 42% and reaches 3.5 times protoc's throughput; the other bars stay grey.](ladder/ladder-step1.svg)

The cost is a rule about lifetimes. Since the message points into the input, the input has to
[stay alive](arena.md#the-arena) for as long as you read the message. When that's awkward,
[`decode_owned`](arena.md#owned-messages) keeps the input, the arena and the message together.

## Packed pre-sizing

The baseline decoded a packed array value by value, as if each value had arrived on its own. Every
value went through a capacity check. Whenever the array filled up, the decoder allocated one twice
the size and copied everything over.

Yet the length in front of a packed array, read before the first value, bounds how many values it
holds. For fixed-width values it gives the count outright, 80 bytes being ten `double`s. With at
least one byte per varint, a packed varint array holds at most one value per byte. The decoder now
reserves that many slots up front and writes the values straight into them with no capacity check.
Afterwards it hands back the slots it didn't fill. Since the array is still the arena's most recent
allocation, that takes nothing more than moving the arena's pointer back.

![The baseline grows an array for 87 varints from 4 slots to 8, 16, 32 and on, doubling and copying each time; step 2 allocates 190 slots for the 190-byte packed array once and returns the unused tail to the arena.](ladder/diagram-presize.svg)

On a little-endian machine a packed array of fixed-width values has the same bytes as the finished
array, and the decoder copies it with one `memcpy`, the way protoc does.

`packed double(fixed)` decoded 93% faster, from about half protoc's speed to slightly ahead of it.
`rv fx1` gained 34%, `rv mix13` 20%, `osm_blocks` 18%, and `Dataset`, with its five-value array in
every record, 4%.

![Bar chart of step 2, packed pre-sizing: packed double(fixed) gains 93%, rv fx1 34%, rv mix13 20%, osm_blocks 18% and Dataset 4%.](ladder/ladder-step2.svg)

While a varint array decodes, the arena holds a slot for every one of the array's input bytes, 8
bytes of arena per input byte for 64-bit values. That peak counts when you
[limit the arena's memory](arena.md#limiting-memory).

## Forced inlining

The decode loop reads every value through small functions in RapidProto's `wire` namespace, such as
one that reads a varint and one that skips a field. In the baseline the compiler's own heuristics
decided which of those calls to inline.

This step marks every generated decode function `RP_FLATTEN`. The macro expands to the `flatten`
attribute, which makes the compiler inline every call written in the function. GCC then goes on
into the calls inside those, to any depth. Clang, the compiler we measured with, leaves those deeper
calls to its usual heuristics. A parent reaches a sub-message's decoder through a small helper, so
with Clang that decoder is one of the deeper calls and mostly stays a call. Unbounded, GCC's flatten
would copy every sub-message's decoder into its parent's, and the parent's into the grandparent's.
The generator counts a message's fields together with those of the sub-messages it pulls in. A
message that pulls in at least one and counts more than four stays a call in its parent.
RapidProto's design notes call this the
[flatten budget](https://github.com/VeaaC/rapidproto/blob/main/architecture.md#tuning-benchmark-driven-knobs).

`rv fx1` became 3.0 times as fast with flatten, running 11.75 instructions per byte of input instead
of 25.75. `osm_blocks` gained 33% and `Dataset` 22%.

![Bar chart of step 3, forced inlining: rv fx1 becomes 3.0 times as fast, osm_blocks gains 33%, scalar records 30%, Dataset 22% and rv mix13 21%.](ladder/ladder-step3.svg)

The streaming decoder, measured against [protozero](https://github.com/mapbox/protozero), gained
here too. On `rv fx1` it went from 11% slower than protozero to 2.0 times its throughput, and on
`sparse-skip`, where three fields in four have no handler and get skipped, it ran 71% faster. On
`nested-msg`, 2,000,000 one-field sub-messages each decoded from a handler, it ran 32% slower for a
reason we didn't look into.

Flattening makes the code bigger and slower to compile. With g++-13, a schema of 288 messages from
Google's public API definitions didn't finish compiling within 280 seconds under unbounded flatten.
With the budget it took 129.

## Fused tag reads

Before each field the loop has to know whether any input is left, whether the next tag is valid and
which field it names. In the baseline the loop compared its position with the end before `read_tag`
compared it again inside its varint read. Only once the whole varint was read did it split off the
field number and wire type and check them.

`read_tag_or_end` settles all three with one comparison against the end and reports a tag, the end
of the input or an error. When the first byte's high bit is clear, that byte is the whole tag. A
shift and a mask then give the field number and wire type without a varint loop. A second fast path
handles two-byte tags.

```cpp
// The top of the loop after this step, with error reporting left out.
TagState state;
p = read_tag_or_end(p, end, &tag, &state);  // the only end check
if (state == TagState::End) break;
if (state == TagState::Error) return false;

// Inside read_tag_or_end, after the end check, a one-byte tag:
if ((*p & 0x80) == 0) {
    field = *p >> 3;
    wire = *p & 7;
    if (field != 0 && wire != 6 && wire != 7) {  // field 0 and wire types 6 and 7 are invalid
        // ... store the tag, set state to TagState::Tag ...
        return p + 1;
    }
}
```

The fused read made `Dataset` 11% faster and `google_message1` 10%.

![Bar chart of step 4, fused tag reads: Dataset gains 11% and google_message1 10%; the other bars stay grey.](ladder/ladder-step4.svg)

## SWAR varint kernels

A pre-sized packed varint array still decoded a byte at a time. The loop added each byte's low
seven bits to the value and tested its high bit to see whether the value went on, one branch per
byte. When all values have the same length, the branch predictor learns the pattern. When
lengths vary from value to value, it keeps guessing wrong. At this point `rv mix13`, with values of
one to three bytes, ran at 1.14 instructions per cycle, against 4.84 on `rv fx1`.

SWAR, short for SIMD within a register, treats a 64-bit integer as eight bytes side by side. The
decoder loads eight input bytes at once and handles them together with plain integer arithmetic.
`bytemask8` gathers the eight high bits into a mask with a multiply and a shift. One instruction
then finds the next value's end in the mask, which gives its length and where the value after it
starts, with no test per byte. `compact7` joins that value's seven-bit groups into one number in
three rounds of shifts and masks.

```cpp
#include <cstdint>

// Bit i of the result is the high bit of byte i of w: set while a varint continues.
inline std::uint64_t bytemask8(std::uint64_t w) noexcept {
    return ((w & 0x8080808080808080ULL) * 0x0002040810204081ULL) >> 56U;
}

// Joins the low seven bits of each byte into one value, byte 0 lowest.
inline std::uint64_t compact7(std::uint64_t x) noexcept {
    x = ((x & 0x7F007F007F007F00ULL) >> 1U) | (x & 0x007F007F007F007FULL);
    x = ((x & 0x3FFF00003FFF0000ULL) >> 2U) | (x & 0x00003FFF00003FFFULL);
    x = ((x & 0x0FFFFFFF00000000ULL) >> 4U) | (x & 0x000000000FFFFFFFULL);
    return x;
}
```

![Eight bytes in one 64-bit load: one multiply and one shift turn their high bits into the mask 1 0 1 0 0 1 1 0, and three shift-and-mask rounds per value turn the bytes into the values 150, 300, 8 and 49874.](ladder/diagram-swar.svg)

Each loop built this way is a kernel fitted to one mix of value lengths. The decoder has several and
picks one by the lengths it finds in an array's first 64 bytes. An array shorter than 256 bytes
stays with the byte loop, where scanning those 64 bytes first would cost more than it saves.

The kernels made `rv mix13` 2.1 times as fast while it ran 80% more instructions per byte, now at
4.3 per cycle. `rv fx1` gained only 13%, though its instructions per byte fell by two thirds. With
every value one byte long, its branch had always gone the same way and been predicted all along.

![Bar chart of step 5, SWAR varint kernels: rv mix13 becomes 2.1 times as fast, rv fx1 gains 13% and osm_blocks 4%.](ladder/ladder-step5.svg)

The kernels make the decoder bigger. They're compiled once per element type and kept out of line,
where every packed field of that type shares them.

## The one-byte peek hub

Until this step, every field's tag was split into field number and wire type before a switch on the
number picked the field. For fields 1 to 15 the tag is a single byte that already names both. This
step puts a hub at the top of the loop. It peeks at the next byte without consuming it and switches
on the byte's raw value. Each case is the one-byte tag of a field the schema declares and jumps
straight to that field's code, a `goto` label inside the decode function. Any other byte goes on to
the fused read and the old switch, which now jumps to the same labels. For the example message, the
hub has three cases, and the compiler turns them into three compares.

![The hub peeks at one byte: 0x0a jumps to name, 0x10 to id and 0x1a to tags, and any other byte goes to the general fused tag read.](ladder/diagram-hub.svg)

A message with more fields, like the records of `Dataset` or `scalar records`, gets a jump table
instead, one indirect jump per field, just as its switch on the field number did. The hub saves the
work around that jump, since matching the raw byte takes the place of splitting the tag and
checking the wire type. `Dataset` decoded 23% faster, with 9% fewer instructions per byte and more
of them done per cycle.

![Bar chart of step 6, the one-byte peek hub: Dataset gains 23% and reaches 5.8 times protoc's throughput; the other bars stay grey.](ladder/ladder-step6.svg)

Fields numbered 16 and up take the general path as before, since their two-byte tags never match a
case.

## Field-order threading

protoc writes a message's fields in field-number order, so field 2 usually follows field 1. The
wire format doesn't [promise that order](https://protobuf.dev/programming-guides/encoding/#order),
and a decoder has to accept any, but it can bet on field-number order. Threading links each field's
code to the code of the fields that usually come next. Each field now ends with probes, each a
compare of the next byte with the tag of a likely successor. There are up to two for the fields
that usually follow, and a repeated field first checks for another value of its own. On a match the
decoder jumps straight to that field's code. When no probe matches, it goes back to the hub, having
spent a few compares. For the example message, the probes chain the three fields together.

![The example message threaded: after name the decoder tests the next byte for 0x10 or 0x1a, after id for 0x1a, after tags for another element, and on a miss it falls back to the hub.](ladder/diagram-threading.svg)

In a message with many fields, the hub's indirect jump lands somewhere different on every field,
and the CPU has to guess where. A probe is a compare and a branch to a fixed place. With the fields
in order, its outcome barely changes from one message to the next. Here are two of the example
message's labels as the generator writes them:

```cpp
// Trimmed: namespace qualifiers, the value reads and the error checks are left out.
// raw_tag(2, WireType::Varint) is 0x10 and raw_tag(3, WireType::Len) is 0x1a.
rp_do_1: {  // name
    // ... read the string, store it as the name ...
    if (rp_c < rp_cend && *rp_c == raw_tag(2, WireType::Varint)) { ++rp_c; goto rp_do_2; }
    if (rp_c < rp_cend && *rp_c == raw_tag(3, WireType::Len)) { ++rp_c; goto rp_do_3; }
    continue;  // back to the hub
}
rp_do_3: {  // one element of tags
    // ... append the string ...
    if (rp_c < rp_cend && *rp_c == raw_tag(3, WireType::Len)) { ++rp_c; goto rp_do_3; }
    continue;
}
```

Threading took `scalar records` from 1.4 to 2.1 times protoc's throughput, a gain of 56%. It ran
26% fewer instructions per byte, at 5.2 instructions per cycle instead of 4.1.
`google_message1` gained 23%.

![Bar chart of step 7, field-order threading: scalar records gains 56%, google_message1 23% and Dataset 6%, while osm_blocks runs 4% slower.](ladder/ladder-step7.svg)

`osm_blocks` ran 4% slower, because the measured build had a bug. When a packed array came next,
the probe tested for the tag a single element of that field carries. A packed array arrives under
its one length-delimited tag, so the probe always missed, and the decoder paid for the failed
compares on top of the hub's jump. The shipped decoder probes for the tag a packed array arrives
with. A later measurement found the fix made it 6% faster on `osm_blocks`.

## The finished decoder

![Bar chart of the baseline build against the finished decoder: every benchmark gains, Dataset becoming 2.5 times as fast at 6.1 times protoc's throughput and rv fx1 4.7 times as fast.](ladder/ladder-total.svg)

The totals include one build that has no section. Right after borrowed strings, it turned on a
tighter memory layout for the structs and moved no benchmark beyond its noise.

Each step's gain was measured on top of the steps before it, so another order would give other
numbers. With every other step in place, taking forced inlining back out costs `Dataset` 31% and
`rv fx1` nothing, because the SWAR kernel that now decodes that array runs as many instructions
either way. Borrowed strings are worth 55% on `Dataset` in the finished decoder, against the 42%
they gained as the first step.

Which optimizations matter depends on the data. Messages with many strings gain from borrowing,
packed arrays from pre-sizing and the SWAR kernels, and messages of many small fields from the
fused tag read, the hub and threading. Forced inlining sped up five of the seven benchmarks.
RapidProto's Rust arena decoder borrows strings, pre-sizes packed arrays, runs the same SWAR kernels
and has a hub too, but this series measured only C++.
