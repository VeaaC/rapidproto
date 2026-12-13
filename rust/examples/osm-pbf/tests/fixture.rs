//! The osmstat fixture test, over the committed `testdata/mini.osm.pbf`:
//!
//! 1. the file decodes, and every combination of decoder (arena or streaming) and execution
//!    (parallel or sequential) prints byte-identical stdout, so all four agree on what the file
//!    contains;
//! 2. that output equals the golden below;
//! 3. a truncated file makes osmstat exit nonzero with both decoders (a framing error must not pass
//!    as success), with one `osmstat:` line on stderr;
//! 4. bad arguments print the usage line and exit 2;
//! 5. a malformed data block gives one line naming where its Blob starts, in every combination.

use std::path::PathBuf;
use std::process::Command;

// Hand-derived from what testdata/make_fixture.py, the committed fixture's generator, encodes.
const GOLDEN: &str = "\
blocks           2
nodes            4 (dense 3, plain 1)
ways             1 (refs 3)
relations        1 (members 2)
tags             7 (nodes 4, ways 2, relations 1)
metadata rows    5
id sum           0000000000002ee9
bbox             lat [53.0000000, 53.0000020]  lon [8.7999999, 8.8000020]
distinct keys    3
  key amenity                  3
  key highway                  2
  key name                     2
";

fn fixture() -> PathBuf {
    PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("testdata/mini.osm.pbf")
}

fn osmstat(args: &[&str]) -> std::process::Output {
    Command::new(env!("CARGO_BIN_EXE_osmstat"))
        .args(args)
        .output()
        .expect("run osmstat")
}

#[test]
fn golden_and_modes_agree() {
    let fix = fixture();
    let fix = fix.to_str().unwrap();

    // Every decoder x execution combination must succeed and print the same bytes as the golden, so
    // the arena and streaming decoders are checked against each other and against a fixed
    // expectation, on both the parallel and the single-thread path.
    for args in [
        vec![fix],
        vec!["--sequential", fix],
        vec!["--stream", fix],
        vec!["--stream", "--sequential", fix],
    ] {
        let out = osmstat(&args);
        assert!(
            out.status.success(),
            "run {args:?} failed: {}",
            String::from_utf8_lossy(&out.stderr)
        );
        let stdout = String::from_utf8(out.stdout).unwrap();
        assert_eq!(
            stdout, GOLDEN,
            "stdout for {args:?} does not match the golden"
        );
    }
}

#[test]
fn truncated_file_is_rejected() {
    let bytes = std::fs::read(fixture()).expect("read fixture");
    let mut tmp = std::env::temp_dir();
    tmp.push("osmstat_truncated.osm.pbf");
    std::fs::write(&tmp, &bytes[..bytes.len() - 20]).expect("write truncated");
    for args in [
        vec![tmp.to_str().unwrap()],
        vec!["--sequential", tmp.to_str().unwrap()],
        vec!["--stream", tmp.to_str().unwrap()],
    ] {
        let out = osmstat(&args);
        assert!(
            !out.status.success(),
            "osmstat exited 0 on a truncated file (args {args:?})"
        );
        let stderr = String::from_utf8_lossy(&out.stderr);
        assert!(
            stderr.lines().count() == 1 && stderr.starts_with("osmstat: "),
            "want one `osmstat:` line (args {args:?}), got:\n{stderr}"
        );
    }
    let _ = std::fs::remove_file(&tmp);
}

#[test]
fn bad_arguments_print_the_usage_line() {
    for args in [vec![], vec!["--help"], vec!["a.osm.pbf", "b.osm.pbf"]] {
        let out = osmstat(&args);
        assert_eq!(out.status.code(), Some(2), "exit status for {args:?}");
        assert_eq!(
            String::from_utf8_lossy(&out.stderr),
            "usage: osmstat [--stream] [--sequential] <file.osm.pbf>\n",
            "stderr for {args:?}"
        );
    }
}

#[test]
fn bad_block_names_its_blob() {
    let mut bytes = std::fs::read(fixture()).expect("read fixture");
    // Byte 311 is the first tag (field 1, length-delimited) of the raw block's PrimitiveBlock,
    // whose Blob starts at 309. Wire type 7 makes it invalid.
    bytes[311] = 0x0f;
    let mut tmp = std::env::temp_dir();
    tmp.push("osmstat_bad_block.osm.pbf");
    std::fs::write(&tmp, &bytes).expect("write bad block");
    let path = tmp.to_str().unwrap();
    for args in [
        vec![path],
        vec!["--sequential", path],
        vec!["--stream", path],
        vec!["--stream", "--sequential", path],
    ] {
        let out = osmstat(&args);
        assert_eq!(out.status.code(), Some(1), "exit status for {args:?}");
        let stderr = String::from_utf8_lossy(&out.stderr);
        assert!(
            stderr.lines().count() == 1
                && stderr.starts_with("osmstat: bad PrimitiveBlock in the Blob at offset 309 ("),
            "stderr for {args:?}:\n{stderr}"
        );
    }
    let _ = std::fs::remove_file(&tmp);
}
