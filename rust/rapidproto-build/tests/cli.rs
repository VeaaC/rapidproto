//! The `rapidproto-rust` command line.

use std::path::PathBuf;
use std::process::{Command, Output};

fn run(args: &[&str]) -> Output {
    let proto = PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("../../examples/consumer/proto");
    Command::new(env!("CARGO_BIN_EXE_rapidproto-rust"))
        .arg("-I")
        .arg(&proto)
        .args(args)
        .arg(proto.join("message.proto"))
        .output()
        .expect("run rapidproto-rust")
}

#[test]
fn the_module_path_is_required() {
    let output = run(&["--stream"]);
    assert_eq!(output.status.code(), Some(2));
    let stderr = String::from_utf8_lossy(&output.stderr);
    assert!(stderr.contains("--module-path"), "{stderr}");
}

#[test]
fn the_module_path_reaches_the_output() {
    for args in [
        ["--module-path", "crate::schema"].as_slice(),
        ["--module-path=crate::schema"].as_slice(),
    ] {
        let output = run(args);
        assert!(output.status.success(), "{output:?}");
        let rust = String::from_utf8_lossy(&output.stdout);
        assert!(rust.contains("const _: () = crate::schema::rp_check::C;"));
        assert!(!rust.contains("pub mod stream"), "stream is opt-in");
    }
}

#[test]
fn stream_and_arena_flags_select_the_models() {
    let output = run(&["--module-path", "crate", "--stream", "--no-arena"]);
    assert!(output.status.success(), "{output:?}");
    let rust = String::from_utf8_lossy(&output.stdout);
    assert!(rust.contains("pub mod stream"));
    assert!(!rust.contains("pub mod arena"));
}

#[test]
fn a_profile_after_another_may_start_with_a_byte_order_mark() {
    // The CLI joins every profile input into one text; a BOM in the middle would be a directive.
    let profile = std::env::temp_dir().join(format!("rp-cli-bom-{}.modes", std::process::id()));
    std::fs::write(&profile, "\u{feff}raw demo.Shape.origin\n").expect("write the profile");
    let output = run(&[
        "--module-path",
        "crate",
        "--drop",
        "demo.Shape.sides",
        "--field-modes",
        profile.to_str().expect("a UTF-8 temp path"),
    ]);
    let _ = std::fs::remove_file(&profile);
    assert!(output.status.success(), "{output:?}");
}

#[test]
fn a_bad_module_path_is_reported() {
    let output = run(&["--module-path", "schema"]);
    assert_eq!(output.status.code(), Some(1));
    let stderr = String::from_utf8_lossy(&output.stderr);
    assert!(
        stderr.contains("must be `crate` or a path from it"),
        "{stderr}"
    );
}
