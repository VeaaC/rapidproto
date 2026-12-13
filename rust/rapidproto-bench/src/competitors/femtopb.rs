//! femtopb arm: a decoder that borrows and doesn't allocate, the nearest ecosystem match for an
//! arena whose messages borrow from the input. Generated types borrow strings as `&'a str`, store
//! singular sub-messages inline as `Option<T>`, and decode repeated and packed fields lazily:
//! `Repeated<'a, T, _>` and `Packed<'a, T, _>` are iterators that decode each element on demand (no
//! backing `Vec`), yielding `Result<T>`. The checksum walk reads every element, so the lazy work
//! runs.
//!
//! Unlike quick-protobuf, femtopb's packed fixed-width path is sound: `Packed<f64>` decodes each
//! `double` per element (no `slice::from_raw_parts` over the unaligned input), so this arm runs and
//! is tested in debug like the others and carries no `‡`. Enums are open:
//! `EnumValue<Kind>::to_raw()` returns the raw i32 for known and unknown values alike.
//!
//! femtopb doesn't support `map` fields; its codegen emits a `compile_error!` for them. The
//! schema's only map is `Person.counters`, so `build.rs` strips that field before running
//! femtopb-build, and this arm reports `dataset` (the only scenario using `Person`) as unsupported:
//! `dataset()` returns `Arm::unsupported`, so the table lists and flags the gap. The other
//! scenarios have no maps and decode normally.
//!
//! The decode entry point is `M::decode(bytes)`, the top-level read with no length prefix.

use ::femtopb::Message;

use crate::Arm;

/// femtopb's generated decoders for `bench.proto` (rendered by `build.rs` with femtopb-build's pure
/// parser; a flat prost-style module, so the items sit at the top level, included directly).
/// `dead_code` is allowed because the `dataset` types (`Dataset`, `Person`, `Address`, `Attribute`)
/// are generated but unused: this arm doesn't decode `dataset`.
#[allow(dead_code)]
pub mod pb {
    include!(concat!(env!("OUT_DIR"), "/femtopb_gen/bench.rs"));
}

fn decode<'a, M: Message<'a>>(bytes: &'a [u8]) -> M {
    M::decode(bytes).expect("femtopb accepts the payload")
}

// No `dataset`: `Person.counters` is a map (see the module docs).
pub fn dataset() -> Arm {
    Arm::unsupported("femtopb", "no map<> support")
}

pub fn bigset() -> Arm {
    Arm::new("femtopb", |b| checksum_bigset(&decode::<pb::BigSet>(b)))
}

pub fn big() -> Arm {
    Arm::new("femtopb", |b| checksum_big(&decode::<pb::Big>(b)))
}

pub fn wideset() -> Arm {
    Arm::new("femtopb", |b| checksum_wideset(&decode::<pb::WideSet>(b)))
}

pub fn recordset() -> Arm {
    Arm::new("femtopb", |b| {
        checksum_recordset(&decode::<pb::RecordSet>(b))
    })
}

pub fn particleset() -> Arm {
    Arm::new("femtopb", |b| {
        checksum_particleset(&decode::<pb::ParticleSet>(b))
    })
}

// Each lazy element is a `Result` (decode can fail mid-walk) and is reached through `.iter()` (the
// owning `Packed`/`Repeated` and `.iter()` are iterable, `&field` isn't). The shared payloads are
// well-formed, so `expect` holds the agreement gate's contract: a decode error is a real mismatch
// and panics instead of being dropped.
fn checksum_bigset(bs: &pb::BigSet) -> u64 {
    bs.items.iter().fold(0u64, |sum, it| {
        sum.wrapping_add(checksum_big(&it.expect("femtopb decodes BigSet.items")))
    })
}

fn checksum_big(it: &pb::Big) -> u64 {
    let mut sum = 0u64;
    for n in it.numbers.iter() {
        sum = sum.wrapping_add(n.expect("femtopb decodes Big.numbers") as u64);
    }
    for r in it.reals.iter() {
        sum = sum.wrapping_add(r.expect("femtopb decodes Big.reals").to_bits());
    }
    for z in it.zz.iter() {
        sum = sum.wrapping_add(z.expect("femtopb decodes Big.zz") as u64);
    }
    for k in it.kinds.iter() {
        sum = sum.wrapping_add(k.expect("femtopb decodes Big.kinds").to_raw() as u64);
    }
    sum
}

fn checksum_wideset(ws: &pb::WideSet) -> u64 {
    let mut sum = 0u64;
    for it in ws.items.iter() {
        let it = it.expect("femtopb decodes WideSet.items");
        for v in it.a.iter() {
            sum = sum.wrapping_add(u64::from(v.expect("femtopb decodes Wide.a") as u32));
        }
        for v in it.b.iter() {
            sum = sum.wrapping_add(u64::from(v.expect("femtopb decodes Wide.b") as u32));
        }
        for v in it.c.iter() {
            sum = sum.wrapping_add(u64::from(v.expect("femtopb decodes Wide.c") as u32));
        }
        for v in it.d.iter() {
            sum = sum.wrapping_add(u64::from(v.expect("femtopb decodes Wide.d") as u32));
        }
        for x in it.s.iter() {
            sum = sum.wrapping_add(x.expect("femtopb decodes Wide.s").len() as u64);
        }
        for x in it.t.iter() {
            sum = sum.wrapping_add(x.expect("femtopb decodes Wide.t").len() as u64);
        }
    }
    sum
}

fn checksum_recordset(rs: &pb::RecordSet) -> u64 {
    let mut sum = 0u64;
    for r in rs.records.iter() {
        let r = r.expect("femtopb decodes RecordSet.records");
        sum = sum
            .wrapping_add(r.f1 as u64)
            .wrapping_add(r.f2 as u64)
            .wrapping_add(r.f3 as u64)
            .wrapping_add(r.f4 as u64)
            .wrapping_add(u64::from(r.f5))
            .wrapping_add(r.f6 as u64)
            .wrapping_add(u64::from(r.f7))
            .wrapping_add(r.f8)
            .wrapping_add(r.f9 as u64)
            .wrapping_add(r.f10 as u64)
            .wrapping_add(r.f11 as u64)
            .wrapping_add(r.f12 as u64)
            .wrapping_add(r.f13 as u64)
            .wrapping_add(r.f14 as u64)
            .wrapping_add(r.f15 as u64)
            .wrapping_add(r.f18 as u64)
            .wrapping_add(r.f19 as u64)
            .wrapping_add(r.f20 as u64);
        for s in [r.s1.as_ref(), r.s2.as_ref()].into_iter().flatten() {
            sum = sum
                .wrapping_add(s.a as u64)
                .wrapping_add(s.b as u64)
                .wrapping_add(s.c as u64)
                .wrapping_add(s.d as u64)
                .wrapping_add(u64::from(s.e))
                .wrapping_add(u64::from(s.f));
        }
    }
    sum
}

fn checksum_particleset(ps: &pb::ParticleSet) -> u64 {
    let mut sum = 0u64;
    for p in ps.items.iter() {
        let p = p.expect("femtopb decodes ParticleSet.items");
        sum = sum
            .wrapping_add(p.id as u64)
            .wrapping_add(u64::from(p.color));
        if let Some(v) = &p.position {
            sum = sum
                .wrapping_add(v.x.to_bits())
                .wrapping_add(v.y.to_bits())
                .wrapping_add(v.z.to_bits());
        }
        if let Some(v) = &p.velocity {
            sum = sum
                .wrapping_add(v.x.to_bits())
                .wrapping_add(v.y.to_bits())
                .wrapping_add(v.z.to_bits());
        }
    }
    sum
}
