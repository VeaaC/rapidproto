//! Checks the generated `serde::Serialize` impls through the differential test's dump serializer
//! (`rapidproto-diff`): the one-line JSON that `tests/differential.py` compares.
//!
//! A fast in-tree check that the generator and the dump serializer agree on that JSON;
//! `tests/differential.py`'s Rust arm checks it against protobuf across the test schemas.

use rapidproto::Arena;
use rapidproto_diff::to_line;

use rustgen_golden::proto3::arena::p3::Msg;

fn put_varint(b: &mut Vec<u8>, mut v: u64) {
    while v >= 0x80 {
        b.push(0x80 | (v & 0x7f) as u8);
        v >>= 7;
    }
    b.push(v as u8);
}
fn put_tag(b: &mut Vec<u8>, field: u32, wire: u32) {
    put_varint(b, (u64::from(field) << 3) | u64::from(wire));
}
fn put_var(b: &mut Vec<u8>, field: u32, v: u64) {
    put_tag(b, field, 0);
    put_varint(b, v);
}
fn put_len(b: &mut Vec<u8>, field: u32, payload: &[u8]) {
    put_tag(b, field, 2);
    put_varint(b, payload.len() as u64);
    b.extend_from_slice(payload);
}

#[test]
fn proto3_present_fields_only_in_declaration_order() {
    // implicit_i=300 (implicit and non-zero, so written), explicit_i absent (skipped), name="hi",
    // state=ON (1, an implicit enum), self absent, nums=[1,2] (packed).
    let mut buf = Vec::new();
    put_var(&mut buf, 1, 300);
    put_len(&mut buf, 3, b"hi");
    put_var(&mut buf, 4, 1);
    let mut packed = Vec::new();
    put_varint(&mut packed, 1);
    put_varint(&mut packed, 2);
    put_len(&mut buf, 6, &packed);

    let arena = Arena::new();
    let msg = Msg::decode(&buf, &arena).unwrap();
    let json = to_line(msg).unwrap();

    // Present fields only, under their proto names, in declaration order (maps and the oneof member
    // come last); an enum as its number, a repeated field as an array.
    assert_eq!(
        json,
        r#"{"implicit_i":300,"name":"hi","state":1,"nums":[1,2]}"#
    );
}

#[test]
fn proto3_empty_message_is_empty_object() {
    let arena = Arena::new();
    let msg = Msg::decode(&[], &arena).unwrap();
    assert_eq!(to_line(msg).unwrap(), "{}");
}

#[test]
fn proto3_default_valued_implicit_fields_are_omitted() {
    // implicit_i=0 and state=UNKNOWN (0) on the wire: like protobuf JSON, the dump omits implicit
    // fields at their default, so the object stays empty.
    let mut buf = Vec::new();
    put_var(&mut buf, 1, 0);
    put_var(&mut buf, 4, 0);
    let arena = Arena::new();
    let msg = Msg::decode(&buf, &arena).unwrap();
    assert_eq!(to_line(msg).unwrap(), "{}");
}

#[test]
fn proto3_bytes_valued_map_renders_as_opaque_hex() {
    // A `map<string, bytes>` value serializes as a lowercase hex string, where serde's default
    // would give a sequence of u8.
    let mut entry = Vec::new();
    put_len(&mut entry, 1, b"k"); // map key (string)
    put_len(&mut entry, 2, &[0x68, 0x69]); // map value (bytes "hi")
    let mut buf = Vec::new();
    put_len(&mut buf, 22, &entry); // blobs = map<string, bytes>
    let arena = Arena::new();
    let msg = Msg::decode(&buf, &arena).unwrap();
    assert_eq!(to_line(msg).unwrap(), r#"{"blobs":{"k":"6869"}}"#);
}

#[test]
fn proto3_repeated_and_oneof_strings_and_bytes() {
    // Elements of a repeated `bytes` field and a `bytes` oneof member serialize as opaque hex too;
    // a `string` oneof member as its text.
    let mut buf = Vec::new();
    put_len(&mut buf, 23, &[0xab]); // pick.e (bytes)
    put_len(&mut buf, 24, &[0x68, 0x69]); // chunks
    put_len(&mut buf, 24, &[]);
    let arena = Arena::new();
    let msg = Msg::decode(&buf, &arena).unwrap();
    assert_eq!(to_line(msg).unwrap(), r#"{"chunks":["6869",""],"e":"ab"}"#);

    let mut sbuf = Vec::new();
    put_len(&mut sbuf, 11, b"txt"); // pick.b (string)
    let msg = Msg::decode(&sbuf, &arena).unwrap();
    assert_eq!(to_line(msg).unwrap(), r#"{"b":"txt"}"#);
}
