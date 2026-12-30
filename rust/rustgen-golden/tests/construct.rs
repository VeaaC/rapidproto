//! Messages built with `new` from their `<Name>Init`, and read back with `to_init`.

use rapidproto::{Arena, ArenaExhausted, ProtoBytes, ProtoStr};

use rustgen_golden::arena_layout::arena::al::{
    layout::Choice, BigInit, BoolWrap, BoolWrapInit, Layout, LayoutInit, Point, PointInit,
};
use rustgen_golden::arena_layout::common::al::Color;
use rustgen_golden::arena_manyreq::arena::mr::{
    ManyRequired, ManyRequiredInit, ReqInline, ReqInlineInit,
};
use rustgen_golden::arena_modes_lean::arena::fm::{Blob, BlobInit, Holder as ModedHolder};
use rustgen_golden::arena_modes_lean::arena::fm::HolderInit as ModedHolderInit;
use rustgen_golden::arena_unknown_tracked::arena::au::{
    Flag, FlagInit, Holder as UnkHolder, HolderInit as UnkHolderInit,
};
use rustgen_golden::packed::arena::pk::{Packed, PackedInit};
use rustgen_golden::proto2::arena::p2::{Scalars, ScalarsInit, WithGroup};
use rustgen_golden::proto2::common::p2::Color as P2Color;
use rustgen_golden::proto3::arena::p3::msg::Pick;
use rustgen_golden::proto3::arena::p3::{Msg, MsgInit};
use rustgen_golden::proto3::common::p3::State;

/// The fuzz target's seed inputs. `msg` and `container` decode as `Msg`, every seed as
/// `WithGroup`, and `scalars` as the profile's `Holder`.
const SEEDS: [&[u8]; 4] = [
    include_bytes!("../fuzz/seeds/fuzz_arena/all_wire.bin"),
    include_bytes!("../fuzz/seeds/fuzz_arena/container.bin"),
    include_bytes!("../fuzz/seeds/fuzz_arena/msg.bin"),
    include_bytes!("../fuzz/seeds/fuzz_arena/scalars.bin"),
];

/// Decodes `input` as `$ty`, rebuilds the message from its `to_init`, and checks that the copy
/// prints the same. Evaluates to whether the input decoded.
macro_rules! round_trip {
    ($ty:ty, $input:expr) => {{
        let arena = Arena::new();
        match <$ty>::decode($input, &arena) {
            Ok(decoded) => {
                let rebuilt = <$ty>::new(decoded.to_init());
                assert_eq!(format!("{rebuilt:?}"), format!("{decoded:?}"));
                true
            }
            Err(_) => false,
        }
    }};
}

// `Debug` prints every field the accessors return, nested messages included, so a field that
// `to_init` or `new` lost or changed shows up in the comparison. The fuzz target runs the same
// check on whatever it decodes.
#[test]
fn a_decoded_message_rebuilt_from_its_fields_prints_the_same() {
    let mut decoded = [0; 3];
    for input in SEEDS {
        decoded[0] += usize::from(round_trip!(Msg, input));
        decoded[1] += usize::from(round_trip!(WithGroup, input));
        decoded[2] += usize::from(round_trip!(ModedHolder, input));
    }
    assert_eq!(decoded, [2, 4, 1], "seeds decoded as Msg, WithGroup and the profile's Holder");
}

#[test]
fn a_packed_message_rebuilt_from_its_fields_prints_the_same() {
    let packed = Packed::new(PackedInit {
        pd: &[1.5, -2.0],
        psf: &[-3],
        pf: &[4.25],
    });
    assert_eq!(packed.pd(), &[1.5, -2.0]);
    let copy = Packed::new(packed.to_init());
    assert_eq!(format!("{copy:?}"), format!("{packed:?}"));
}

#[test]
fn a_built_message_returns_its_fields_from_the_accessors() {
    let nums = [3, -1];
    let chunks = [ProtoBytes::from(b"ab"), ProtoBytes::from(b"")];
    let counts = [("a".into(), 1), ("b".into(), 2)];
    let inner = Msg::new(MsgInit {
        name: "inner".into(),
        ..Default::default()
    });
    let msg = Msg::new(MsgInit {
        implicit_i: 7,
        explicit_i: Some(0),
        name: "outer".into(),
        state: State::ON,
        self_: Some(&inner),
        nums: &nums,
        chunks: &chunks,
        counts: &counts,
        pick: Some(Pick::B("picked".into())),
        ..Default::default()
    });
    assert_eq!(msg.implicit_i(), 7);
    assert_eq!(msg.explicit_i(), Some(0), "an explicit zero is present");
    assert_eq!(msg.name(), "outer");
    assert_eq!(msg.state(), State::ON);
    assert_eq!(msg.self_().map(|m| m.name()), Some(ProtoStr::from("inner")));
    assert_eq!(msg.nums(), &[3, -1]);
    assert_eq!(msg.chunks()[0], b"ab");
    assert_eq!(msg.counts().get("b"), Some(&2));
    assert!(matches!(msg.pick(), Some(Pick::B(s)) if *s == "picked"));
    assert!(msg.unpacked().is_empty() && msg.ratio() == 0.0);
}

#[test]
fn an_option_left_none_leaves_its_field_absent() {
    let set = Scalars::new(ScalarsInit {
        i32: 5,
        i64: Some(-2),
        b: Some(false),
        s: Some("".into()),
        color: Some(P2Color::RED),
        ..Default::default()
    });
    assert_eq!(set.i32(), 5);
    assert_eq!(set.i64(), Some(-2));
    assert_eq!(set.b(), Some(false), "an explicit `false` is present");
    assert_eq!(set.s(), Some(ProtoStr::from("")));
    assert_eq!(set.color(), Some(P2Color::RED));
    let unset = Scalars::new(ScalarsInit::default());
    assert_eq!((unset.i64(), unset.b(), unset.s()), (None, None, None));
    assert_eq!(unset.color(), None);
}

// `pt` and `flag` are stored inline in `Layout`, and `bg` behind a pointer; all three take a
// reference. `b1` and `b2` live in the presence mask.
#[test]
fn inline_and_pointer_sub_messages_both_take_a_reference() {
    let point = Point::new(PointInit { x: 1, y: 2 });
    let big = rustgen_golden::arena_layout::arena::al::Big::new(BigInit {
        a: 10,
        b: 20,
        c: 30,
    });
    let flag = BoolWrap::new(BoolWrapInit { value: true });
    let points = [Point::new(PointInit { x: 5, y: 6 })];
    let grid = [(9, Point::new(PointInit { x: 7, y: 8 }))];
    let layout = Layout::new(LayoutInit {
        b1: true,
        opt: Some(3),
        oname: Some("o".into()),
        color: Color::BLUE,
        pt: Some(&point),
        bg: Some(&big),
        flag: Some(&flag),
        points: &points,
        grid: &grid,
        choice: Some(Choice::Cp(&point)),
        ..Default::default()
    });
    assert!(layout.b1() && !layout.b2());
    assert_eq!((layout.opt(), layout.oname()), (Some(3), Some("o".into())));
    assert_eq!(layout.pt().map(|p| (p.x(), p.y())), Some((1, 2)));
    assert_eq!(layout.bg().map(|b| b.c()), Some(30));
    assert_eq!(layout.flag().map(|f| f.value()), Some(true));
    assert!(layout.hs().is_none());
    assert_eq!(layout.points()[0].y(), 6);
    assert_eq!(layout.grid().get(&9).map(|p| p.x()), Some(7));
    assert!(matches!(layout.choice(), Some(Choice::Cp(p)) if p.x() == 1));
    let copy = Layout::new(layout.to_init());
    assert_eq!(format!("{copy:?}"), format!("{layout:?}"));
}

#[test]
fn to_init_gives_a_copy_with_one_field_changed() {
    let msg = Msg::new(MsgInit {
        implicit_i: 1,
        name: "before".into(),
        ..Default::default()
    });
    let changed = Msg::new(MsgInit {
        name: "after".into(),
        ..msg.to_init()
    });
    assert_eq!((changed.implicit_i(), changed.name()), (1, "after".into()));
}

#[test]
fn a_required_field_left_out_holds_its_zero_value() {
    let many = ManyRequired::new(ManyRequiredInit::default());
    assert_eq!((many.f1(), many.f65()), (0, 0));
    // `s` is a required message stored inline, so its accessor always returns `Some`.
    let req = ReqInline::new(ReqInlineInit::default());
    assert_eq!(req.s().map(|s| s.x()), Some(None));
}

#[test]
fn a_built_message_has_no_unknown_fields() {
    let flag = Flag::new(FlagInit { value: true });
    let holder = UnkHolder::new(UnkHolderInit {
        flag: Some(&flag),
        n: 4,
    });
    assert!(!holder.has_unknown_fields());
    assert!(!holder.flag().is_some_and(Flag::has_unknown_fields));
}

// A raw field takes its encoded bytes, and a dropped field has no init field at all.
#[test]
fn a_profile_shapes_the_init_struct() {
    let blob = Blob::new(BlobInit {
        payload: Some(ProtoBytes::from(b"p")),
        ..Default::default()
    });
    let by_name = [("x".into(), blob)];
    let holder = ModedHolder::new(ModedHolderInit {
        must: 2,
        blob: Some(ProtoBytes::from(b"\x08\x01")),
        by_name: &by_name,
        ..Default::default()
    });
    assert_eq!(holder.blob(), Some(ProtoBytes::from(b"\x08\x01")));
    assert_eq!(holder.by_name().get("x").and_then(|b| b.payload()), Some(b"p".into()));
}

/// A chain of `depth` messages whose parts all live in `arena`.
fn tree_in<'a>(arena: &'a Arena<'_>, depth: u32) -> Result<&'a Msg<'a>, ArenaExhausted> {
    let mut node: Option<&'a Msg<'a>> = None;
    for level in 0..depth {
        let name = arena.alloc_slice(format!("level {level}").as_bytes())?;
        let nums = arena.alloc_from_iter((0..level).map(|n| n as i32))?;
        let built = Msg::new(MsgInit {
            name: ProtoStr::new(name),
            nums,
            self_: node,
            ..Default::default()
        });
        node = Some(arena.alloc(built)?);
    }
    Ok(node.expect("depth > 0"))
}

#[test]
fn a_tree_built_in_an_arena_outlives_the_function_that_built_it() {
    let arena = Arena::new();
    let top = tree_in(&arena, 3).unwrap();
    assert_eq!(top.name(), "level 2");
    assert_eq!(top.nums(), &[0, 1]);
    let bottom = top.self_().and_then(Msg::self_).unwrap();
    assert_eq!((bottom.name(), bottom.self_().is_none()), ("level 0".into(), true));
}
