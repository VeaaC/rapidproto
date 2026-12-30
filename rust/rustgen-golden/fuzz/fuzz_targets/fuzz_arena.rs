//! libFuzzer harness: arena `decode()` over arbitrary bytes, each into a fresh `Arena`, through
//! six generated decoders chosen so their decode arms differ most:
//!   * the proto3 message (strings, repeated fields, maps, oneofs, recursion to the depth limit),
//!   * proto2 groups, and the packed and fixed-width message,
//!   * the message with 65 `required` fields,
//!   * unknown-field tracking (the per-message unknown flag, with a bool wrapper stored inline),
//!   * a decode profile (raw payloads, groups among them, and dropped-field skips), plus the
//!     deferred decode of a captured raw payload.
//!
//! On a successful decode the message's `Debug` output goes to a counting sink. That calls every
//! accessor, recursively, so the read side runs on the fuzzer's input too; `black_box` keeps the
//! count from being optimized away. Then the message is rebuilt with `new` from its `to_init`, and
//! the copy must print the same. A built message never has unknown fields of its own, so the
//! unknown-field message gets that check only when its input had none at the top level.
//!
//! cargo-fuzz builds this with AddressSanitizer and debug assertions, which turn on overflow
//! checks. The separate Miri job checks the arena's unsafe code under strict provenance and
//! Stacked Borrows.
#![no_main]

use std::fmt::{self, Write};
use std::hint::black_box;

use libfuzzer_sys::fuzz_target;
use rapidproto::Arena;

use rustgen_golden::arena_manyreq::arena::mr::ManyRequired;
use rustgen_golden::arena_modes_lean::arena::fm::{Blob, Holder as ModedHolder};
use rustgen_golden::arena_unknown_tracked::arena::au::Holder as UnkHolder;
use rustgen_golden::packed::arena::pk::Packed;
use rustgen_golden::proto2::arena::p2::WithGroup;
use rustgen_golden::proto3::arena::p3::Msg;

// Counts the bytes `Debug` writes, so printing runs in full without allocating.
struct Count(usize);

impl Write for Count {
    fn write_str(&mut self, s: &str) -> fmt::Result {
        self.0 += s.len();
        Ok(())
    }
}

fn print(message: &dyn fmt::Debug) {
    let mut count = Count(0);
    write!(count, "{message:?}").expect("Debug fails only when the sink does");
    black_box(count.0);
}

/// Panics unless `rebuilt` prints like `decoded`.
fn same(decoded: &dyn fmt::Debug, rebuilt: &dyn fmt::Debug) {
    assert_eq!(format!("{rebuilt:?}"), format!("{decoded:?}"));
}

fuzz_target!(|data: &[u8]| {
    // 1. proto3: presence, repeated fields, maps, oneofs, recursion up to the depth limit.
    {
        let arena = Arena::new();
        if let Ok(m) = Msg::decode(data, &arena) {
            print(m);
            same(m, &Msg::new(m.to_init()));
        }
    }
    // 2. proto2 groups, then the packed and fixed-width message.
    {
        let arena = Arena::new();
        if let Ok(g) = WithGroup::decode(data, &arena) {
            print(g);
            same(g, &WithGroup::new(g.to_init()));
        }
    }
    {
        let arena = Arena::new();
        if let Ok(p) = Packed::decode(data, &arena) {
            print(p);
            same(p, &Packed::new(p.to_init()));
        }
    }
    // 3. 65 `required` fields.
    {
        let arena = Arena::new();
        if let Ok(r) = ManyRequired::decode(data, &arena) {
            print(r);
            same(r, &ManyRequired::new(r.to_init()));
        }
    }
    // 4. Unknown-field tracking.
    {
        let arena = Arena::new();
        if let Ok(h) = UnkHolder::decode(data, &arena) {
            print(h);
            if !h.has_unknown_fields() {
                same(h, &UnkHolder::new(h.to_init()));
            }
        }
    }
    // 5. Decode profile: raw payloads (required, repeated, group) and dropped-field skips. A
    //    captured raw payload must then go through its field type's decoder without UB, whatever
    //    it holds.
    {
        let arena = Arena::new();
        if let Ok(h) = ModedHolder::decode(data, &arena) {
            print(h);
            same(h, &ModedHolder::new(h.to_init()));
            if let Some(payload) = h.blob() {
                if !payload.is_empty() {
                    let scratch = Arena::new();
                    if let Ok(blob) = Blob::decode(&payload, &scratch) {
                        print(blob);
                        same(blob, &Blob::new(blob.to_init()));
                    }
                }
            }
        }
    }
});
