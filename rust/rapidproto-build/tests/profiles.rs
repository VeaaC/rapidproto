//! Decode profiles through `Config`'s public methods.

use std::path::PathBuf;

use rapidproto_build::{Config, GenError, Generated};

fn proto_dir() -> PathBuf {
    PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("../../examples/consumer/proto")
}

/// What `config` generates for the consumer example's schema.
fn generate(config: Config) -> Result<Generated, GenError> {
    config
        .include(proto_dir())
        .generate(&[proto_dir().join("message.proto")])
}

/// The diagnostic `config` gives for the consumer example's schema.
fn error_of(config: Config) -> String {
    generate(config).expect_err("a profile error").message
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
    let dir = PathBuf::from(env!("CARGO_TARGET_TMPDIR")).join("profile-needs-arena");
    std::fs::create_dir_all(&dir).expect("create the profile's directory");
    let file = dir.join("lean.modes");
    std::fs::write(&file, "drop demo.Shape.sides\n").expect("write the profile");
    let each_profile = |base: fn() -> Config| {
        [
            base().field_modes_file(&file),
            base().field_modes("drop demo.Shape.sides"),
            base().drop("demo.Shape.sides"),
            base().raw("demo.Shape.origin"),
            base().unknown_fields("demo.Shape"),
            base().unknown_present(true),
        ]
    };
    for config in each_profile(|| Config::new("crate").arena(false).stream(true)) {
        assert_eq!(
            error_of(config),
            "error: a decode profile applies only to the arena decoder, which is turned off"
        );
    }
    for config in each_profile(|| Config::new("crate").stream(true)) {
        generate(config).expect("a profile next to the arena decoders");
    }
}
