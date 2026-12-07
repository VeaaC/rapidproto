//! The `rapidproto-rust` command line.

use std::path::PathBuf;
use std::process::{Command, Output};

fn proto_dir() -> PathBuf {
    PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("../../examples/consumer/proto")
}

fn run(args: &[&str]) -> Output {
    let proto = proto_dir();
    Command::new(env!("CARGO_BIN_EXE_rapidproto-rust"))
        .arg("-I")
        .arg(&proto)
        .args(args)
        .arg(proto.join("message.proto"))
        .output()
        .expect("run rapidproto-rust")
}

/// Runs with exactly `args`.
fn run_bare(args: &[&str]) -> Output {
    Command::new(env!("CARGO_BIN_EXE_rapidproto-rust"))
        .args(args)
        .output()
        .expect("run rapidproto-rust")
}

/// A fresh scratch directory for one test.
fn scratch(test: &str) -> PathBuf {
    let dir = std::env::temp_dir().join(format!("rp-cli-{}-{test}", std::process::id()));
    let _ = std::fs::remove_dir_all(&dir);
    std::fs::create_dir_all(&dir).expect("create a scratch directory");
    dir
}

/// What `output` printed on standard error, without the note a build on the wasm generator adds.
fn stderr(output: &Output) -> String {
    String::from_utf8_lossy(&output.stderr)
        .lines()
        .filter(|line| !line.starts_with("note: rapidproto-rust uses the slower wasm generator"))
        .map(|line| format!("{line}\n"))
        .collect()
}

#[test]
fn the_version_and_the_help_need_nothing_else() {
    let version = run_bare(&["--version"]);
    assert!(version.status.success(), "{version:?}");
    assert_eq!(
        String::from_utf8_lossy(&version.stdout),
        format!("rapidproto-rust {}\n", env!("CARGO_PKG_VERSION"))
    );
    let help = run_bare(&["--help"]);
    assert!(help.status.success(), "{help:?}");
    assert!(String::from_utf8_lossy(&help.stdout).starts_with("usage: rapidproto-rust "));
}

#[test]
fn a_usage_error_prints_the_usage_line() {
    let usage = "usage: rapidproto-rust --module-path <path> [options] <entry.proto>...\n";
    for (args, message) in [
        (
            ["--module-path", "crate"].as_slice(),
            "no .proto file given",
        ),
        (["--bogus", "a.proto"].as_slice(), "unknown flag '--bogus'"),
        (
            ["--module-path", "", "a.proto"].as_slice(),
            "'--module-path' needs a value",
        ),
        (
            ["--stream=yes", "a.proto"].as_slice(),
            "'--stream' takes no value",
        ),
        (
            ["--drop", "a.proto"].as_slice(),
            "no .proto file given\nnote: 'a.proto' was taken as the value of '--drop'",
        ),
        (["-", "a.proto"].as_slice(), "unknown flag '-'"),
    ] {
        let output = run_bare(args);
        assert_eq!(output.status.code(), Some(2), "{args:?}");
        assert_eq!(
            stderr(&output),
            format!("error: {message}\n{usage}"),
            "{args:?}"
        );
    }
}

#[test]
fn flags_that_conflict_print_no_usage_line() {
    let arena_only = "applies only to the arena decoder\n\
                      note: leave out --no-arena to generate it next to the streaming decoder";
    for (args, message) in [
        (
            ["--module-path", "crate", "--no-arena", "a.proto"].as_slice(),
            "'--no-arena' without '--stream' leaves nothing to generate".to_owned(),
        ),
        // The flag named is the one rapidprotoc names: a drop or raw entry before an unknown one.
        (
            [
                "--module-path",
                "crate",
                "--stream",
                "--no-arena",
                "--unknown",
                "x.Y",
                "--raw",
                "x.y",
                "a.proto",
            ]
            .as_slice(),
            format!("'--raw' {arena_only}"),
        ),
        (
            [
                "--module-path",
                "crate",
                "--stream",
                "--no-arena",
                "--unknown-present",
                "--unknown",
                "x.Y",
                "a.proto",
            ]
            .as_slice(),
            format!("'--unknown' {arena_only}"),
        ),
    ] {
        let output = run_bare(args);
        assert_eq!(output.status.code(), Some(2), "{args:?}");
        assert_eq!(stderr(&output), format!("error: {message}\n"), "{args:?}");
    }
}

#[test]
fn the_output_file_takes_any_spelling() {
    let dir = scratch("out");
    for (index, spelling) in ["-o", "--out", "-o=", "--out="].into_iter().enumerate() {
        let file = dir.join(format!("{index}.rs"));
        let file = file.to_str().expect("a UTF-8 path");
        let args = if spelling.ends_with('=') {
            vec![
                "--module-path".to_owned(),
                "crate".to_owned(),
                format!("{spelling}{file}"),
            ]
        } else {
            vec![
                "--module-path".to_owned(),
                "crate".to_owned(),
                spelling.to_owned(),
                file.to_owned(),
            ]
        };
        let output = run(&args.iter().map(String::as_str).collect::<Vec<_>>());
        assert!(output.status.success(), "{spelling}: {output:?}");
        assert!(output.stdout.is_empty(), "{spelling}");
        let rust = std::fs::read_to_string(file).expect("the output file");
        assert!(rust.contains("mod demo"), "{spelling}");
    }
    let _ = std::fs::remove_dir_all(&dir);
}

#[test]
fn an_include_directory_takes_any_spelling() {
    let proto = proto_dir();
    let entry = proto.join("message.proto");
    let dir = proto.to_str().expect("a UTF-8 path");
    for spelling in [format!("-I{dir}"), format!("-I={dir}")] {
        let output = run_bare(&[
            "--module-path",
            "crate",
            &spelling,
            entry.to_str().expect("a UTF-8 path"),
        ]);
        assert!(output.status.success(), "{spelling}: {output:?}");
    }
}

#[test]
fn profile_errors_name_their_file_or_flag() {
    let dir = scratch("profiles");
    let first = dir.join("first.modes");
    let second = dir.join("second.modes");
    std::fs::write(&first, "drop demo.Shape.sides\n").expect("write a profile");
    std::fs::write(&second, "# lean\ndrop demo.Nope\n").expect("write a profile");
    let (first, second) = (
        first.to_str().expect("a UTF-8 path"),
        second.to_str().expect("a UTF-8 path"),
    );
    let output = run(&[
        "--module-path",
        "crate",
        "--field-modes",
        first,
        "--field-modes",
        second,
    ]);
    assert_eq!(output.status.code(), Some(1));
    assert_eq!(
        stderr(&output),
        format!("{second}:2:6: error: no field or type named 'demo.Nope'\n")
    );
    // A flag's entry has no place in a file: no location, and no note.
    let output = run(&[
        "--module-path",
        "crate",
        "--drop",
        "demo.Point",
        "--raw",
        "demo.Point",
    ]);
    assert_eq!(output.status.code(), Some(1));
    assert_eq!(stderr(&output), "error: 'demo.Point' is already dropped\n");
    // A profile that can't be read is named as given, with the reason as rapidprotoc words it.
    let missing = dir.join("missing.modes");
    let missing = missing.to_str().expect("a UTF-8 path");
    let output = run(&["--module-path", "crate", "--field-modes", missing]);
    assert_eq!(output.status.code(), Some(1));
    assert_eq!(
        stderr(&output),
        format!("error: cannot read '{missing}': No such file or directory\n")
    );
    let dir_path = dir.to_str().expect("a UTF-8 path");
    let output = run(&["--module-path", "crate", "--field-modes", dir_path]);
    assert_eq!(output.status.code(), Some(1));
    assert_eq!(
        stderr(&output),
        format!("error: '{dir_path}' is a directory\n")
    );
    let _ = std::fs::remove_dir_all(&dir);
}

#[test]
fn warnings_go_to_standard_error() {
    let dir = scratch("warnings");
    std::fs::write(
        dir.join("ms.proto"),
        "syntax = \"proto2\";\npackage ms;\n\
         message Container { option message_set_wire_format = true; extensions 4 to max; }\n",
    )
    .expect("write a schema");
    let output = run_bare(&[
        "--module-path",
        "crate",
        "-I",
        dir.to_str().expect("a UTF-8 path"),
        dir.join("ms.proto").to_str().expect("a UTF-8 path"),
    ]);
    assert!(output.status.success(), "{output:?}");
    assert!(
        stderr(&output).ends_with(
            "ms.proto:3:9: warning: 'ms.Container' uses the MessageSet wire format, so all of it \
             decodes as unknown fields\n"
        ),
        "{}",
        stderr(&output)
    );
    let _ = std::fs::remove_dir_all(&dir);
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
fn a_profile_may_start_with_a_byte_order_mark() {
    let dir = scratch("bom");
    let (good, bad) = (dir.join("good.modes"), dir.join("bad.modes"));
    std::fs::write(&good, "\u{feff}raw demo.Shape.origin\n").expect("write a profile");
    std::fs::write(&bad, "\u{feff}drop demo.Nope\n").expect("write a profile");
    let (good, bad) = (
        good.to_str().expect("a UTF-8 path"),
        bad.to_str().expect("a UTF-8 path"),
    );
    let output = run(&[
        "--module-path",
        "crate",
        "--drop",
        "demo.Shape.sides",
        "--field-modes",
        good,
    ]);
    assert!(output.status.success(), "{output:?}");
    // Its columns count the mark's bytes, as rapidprotoc's and the schema lexer's do.
    let output = run(&[
        "--module-path",
        "crate",
        "--field-modes",
        good,
        "--field-modes",
        bad,
    ]);
    assert_eq!(
        stderr(&output),
        format!("{bad}:1:9: error: no field or type named 'demo.Nope'\n")
    );
    let _ = std::fs::remove_dir_all(&dir);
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
