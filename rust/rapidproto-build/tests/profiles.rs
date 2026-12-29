//! Decode profiles through `Config`'s public methods.

use std::path::PathBuf;

use rapidproto_build::Config;

fn proto_dir() -> PathBuf {
    PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("../../examples/consumer/proto")
}

/// The diagnostic `config` gives for the consumer example's schema.
fn error_of(config: Config) -> String {
    config
        .include(proto_dir())
        .generate(&[proto_dir().join("message.proto")])
        .expect_err("a profile error")
        .message
}

#[test]
fn text_profiles_are_numbered() {
    let config = Config::new("crate")
        .field_modes("name a")
        .field_modes("drop demo.Shape.sides")
        .field_modes("name b");
    assert_eq!(
        error_of(config),
        "<field-modes 3>:1:6: error: profile already named 'a'\n<field-modes>:1:6: note: named here"
    );
}

#[test]
fn an_empty_name_says_what_the_entry_needs() {
    for (config, message) in [
        (
            Config::new("crate").drop(""),
            "'drop' needs a field or type",
        ),
        (Config::new("crate").raw(""), "'raw' needs a field or type"),
        (
            Config::new("crate").unknown_fields(""),
            "'unknown-fields' needs a message",
        ),
    ] {
        assert_eq!(error_of(config), format!("error: {message}"));
    }
}

#[test]
fn profiles_are_read_before_the_schemas() {
    let dir = PathBuf::from(env!("CARGO_TARGET_TMPDIR")).join("profiles-read-order");
    let missing = dir.join("missing.modes");
    let error = Config::new("crate")
        .field_modes_file(&missing)
        .generate(&[dir.join("missing.proto")])
        .expect_err("nothing to read");
    assert_eq!(
        error.message,
        format!(
            "error: cannot read '{}': No such file or directory",
            missing.display()
        )
    );
}

#[test]
fn a_profile_needs_the_arena_decoders() {
    let stream_only = || Config::new("crate").arena(false).stream(true);
    for config in [
        stream_only().field_modes("drop demo.Shape.sides"),
        stream_only().drop("demo.Shape.sides"),
        stream_only().raw("demo.Shape.origin"),
        stream_only().unknown_fields("demo.Shape"),
        stream_only().unknown_present(true),
    ] {
        assert_eq!(
            error_of(config),
            "error: a decode profile applies only to the arena decoder, which is turned off"
        );
    }
}
