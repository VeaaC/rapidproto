//! Generates every committed `rustgen-golden` golden through each generator backend this build has
//! (the native library and the embedded wasm blob, see the crate docs) and checks that the output
//! matches the committed file byte for byte.
//!
//! The `[rustgen-golden]` case in `tests/test_rustgen.cpp` checks the same goldens against the Rust
//! generator built from the repository's sources. Together the two tests keep every backend the
//! crate ships producing what that build produces, through the code a user's build script runs.
//!
//! The golden set is that C++ case's, and the two lists change together: one plain golden per
//! `tests/corpus/**.proto` (the stem is the file's base name), the `tests/bench/bench.proto`,
//! `tests/wire_fixtures/wire_all.proto`, `tests/rustgen_fixtures/wide_mask.proto` and
//! `tests/rustgen_fixtures/packed_varints.proto` goldens, the three stream-only goldens, four
//! decode-profile goldens whose profiles are copied from the `*_spec()` helpers in
//! `test_rustgen.cpp`, and the bench schema under `tests/bench/records_sparse.modes`, a profile
//! file both sides read. Each is generated for its module in the golden crate, named after its
//! stem. A mismatch fails the test with the golden's path.

use std::collections::BTreeSet;
use std::path::{Path, PathBuf};

use rapidproto_build::{Backend, Config, BACKENDS};

fn repo_root() -> PathBuf {
    PathBuf::from(env!("CARGO_MANIFEST_DIR"))
        .join("../..")
        .canonicalize()
        .expect("repo root")
}

fn golden_dir() -> PathBuf {
    repo_root().join("rust/rustgen-golden/goldens")
}

/// Compares one generated golden with the committed file and records the stem as verified.
fn check(stem: &str, generated: &str, backend: Backend, verified: &mut BTreeSet<String>) {
    let path = golden_dir().join(format!("{stem}.rs"));
    let committed = std::fs::read_to_string(&path)
        .unwrap_or_else(|e| panic!("read golden {}: {e}", path.display()));
    assert!(
        generated == committed,
        "{backend:?} output for golden '{stem}' differs from the committed golden {}.\n\
         The build's generator drifted from the repository's, or a golden was not regenerated.",
        path.display()
    );
    verified.insert(stem.to_owned());
}

/// The config every golden starts from: its module in the golden crate (test_rustgen's
/// `golden_module`), the proto's own directory as the include path, and the `Serialize` impls.
fn config_for(proto: &Path, stem: &str, backend: Backend) -> Config {
    let segment = if stem == "pub" { "r#pub" } else { stem };
    Config::new(format!("crate::{segment}"))
        .include(proto.parent().expect("proto has a parent dir"))
        .serde(true)
        .backend(backend)
}

/// Generate `proto` under `config`, panicking with the proto's path on failure.
fn gen(config: Config, proto: &Path) -> String {
    config
        .generate(&[proto])
        .unwrap_or_else(|e| panic!("generate {}: {e}", proto.display()))
        .code
}

/// A plain golden (no decode profile) with both decoders, arena and streaming, as test_rustgen's
/// `both` generates the committed plain goldens.
fn gen_plain(proto: &Path, stem: &str, backend: Backend) -> String {
    gen(config_for(proto, stem, backend).stream(true), proto)
}

/// A decode-profile golden: `modes` is a `.modes` profile. Arena decoders only, since a profile
/// applies only to them, as in test_rustgen's profile goldens.
fn gen_modes(proto: &Path, stem: &str, modes: &str, backend: Backend) -> String {
    gen(config_for(proto, stem, backend).field_modes(modes), proto)
}

/// A stream-only golden (streaming decoders, no arena): the `Config::arena(false).stream(true)`
/// path.
fn gen_stream_only(proto: &Path, stem: &str, backend: Backend) -> String {
    gen(
        config_for(proto, stem, backend).arena(false).stream(true),
        proto,
    )
}

/// Every `*.proto` under `dir`, recursively and sorted: the schemas of the plain goldens.
fn corpus_protos(dir: &Path, out: &mut Vec<PathBuf>) {
    let mut entries: Vec<_> = std::fs::read_dir(dir)
        .unwrap_or_else(|e| panic!("read {}: {e}", dir.display()))
        .map(|e| e.expect("dir entry").path())
        .collect();
    entries.sort();
    for path in entries {
        if path.is_dir() {
            corpus_protos(&path, out);
        } else if path.extension().is_some_and(|e| e == "proto") {
            out.push(path);
        }
    }
}

#[test]
fn goldens_match_through_every_backend() {
    for &backend in BACKENDS {
        goldens_match(backend);
    }
}

fn goldens_match(backend: Backend) {
    let root = repo_root();
    let mut verified = BTreeSet::new();

    // Plain goldens: one per corpus proto (stem = basename). Stems are distinct across subdirs (the
    // C++ case asserts it), so a basename stem is unambiguous.
    let mut protos = Vec::new();
    corpus_protos(&root.join("tests/corpus"), &mut protos);
    for proto in &protos {
        let stem = proto.file_stem().unwrap().to_string_lossy();
        check(
            &stem,
            &gen_plain(proto, &stem, backend),
            backend,
            &mut verified,
        );
    }

    // The bench schema's golden (generated like a corpus proto, from tests/bench/).
    let bench = root.join("tests/bench/bench.proto");
    check(
        "bench",
        &gen_plain(&bench, "bench", backend),
        backend,
        &mut verified,
    );
    // The bench schema under its drop profile, from the file test_rustgen.cpp reads.
    let config = config_for(&bench, "bench_records_sparse", backend)
        .field_modes_file(root.join("tests/bench/records_sparse.modes"));
    check(
        "bench_records_sparse",
        &gen(config, &bench),
        backend,
        &mut verified,
    );
    // The wire-fixture schema's golden (from tests/wire_fixtures/).
    let wire_all = root.join("tests/wire_fixtures/wire_all.proto");
    let generated = gen_plain(&wire_all, "wire_all", backend);
    check("wire_all", &generated, backend, &mut verified);
    // The two-word presence mask's golden (from tests/rustgen_fixtures/).
    let wide_mask = root.join("tests/rustgen_fixtures/wide_mask.proto");
    let generated = gen_plain(&wide_mask, "wide_mask", backend);
    check("wide_mask", &generated, backend, &mut verified);
    // The packed-varint conversions' golden (from tests/rustgen_fixtures/).
    let packed_varints = root.join("tests/rustgen_fixtures/packed_varints.proto");
    let generated = gen_plain(&packed_varints, "packed_varints", backend);
    check("packed_varints", &generated, backend, &mut verified);

    // The stream-only goldens (no arena), generated as test_rustgen.cpp generates them.
    let nestenum = root.join("tests/corpus/nsedge/nestenum.proto");
    let generated = gen_stream_only(&nestenum, "streamonly", backend);
    check("streamonly", &generated, backend, &mut verified);
    let sibpkg = root.join("tests/corpus/nsedge/sibpkg.proto");
    let generated = gen_stream_only(&sibpkg, "streamonly_flat", backend);
    check("streamonly_flat", &generated, backend, &mut verified);
    let stream_keys = root.join("tests/rustgen_fixtures/stream_keys.proto");
    let generated = gen_stream_only(&stream_keys, "stream_keys", backend);
    check("stream_keys", &generated, backend, &mut verified);

    // Decode-profile goldens, with the profiles of test_rustgen.cpp's `*_spec()` helpers (no
    // `name` directive, since their `profile_name` is empty).
    let corpus = |rel: &str| root.join("tests/corpus").join(rel);
    for (stem, proto, modes) in [
        (
            "proto3_modes",
            "proto3.proto",
            "drop p3.Msg.name\ndrop p3.Msg.flags\ndrop p3.Msg.blobs\nraw p3.Msg.self\n\
             unknown-fields p3.Msg\n",
        ),
        (
            "arena_modes_lean",
            "arena_modes.proto",
            "drop fm.Holder.debug\ndrop fm.Holder.extra\ndrop fm.Holder.old_ids\n\
             raw fm.Blob\nraw fm.Holder.grp\n",
        ),
        (
            "arena_unknown_tracked",
            "arena_unknown.proto",
            "unknown-fields au.Holder\nunknown-fields au.Flag\nunknown-fields au.Clash\n",
        ),
        (
            "messageset_unknown",
            "messageset.proto",
            "unknown-fields ms.Outer.Container\n",
        ),
    ] {
        let generated = gen_modes(&corpus(proto), stem, modes, backend);
        check(stem, &generated, backend, &mut verified);
    }

    // Every committed golden must have been generated and checked, so a new golden can't go
    // unchecked.
    let mut committed = BTreeSet::new();
    for entry in std::fs::read_dir(golden_dir()).expect("read golden dir") {
        let path = entry.expect("dir entry").path();
        if path.extension().is_some_and(|e| e == "rs") {
            committed.insert(path.file_stem().unwrap().to_string_lossy().into_owned());
        }
    }
    let unverified: Vec<_> = committed.difference(&verified).collect();
    assert!(
        unverified.is_empty(),
        "committed goldens not covered by this test ({backend:?}): {unverified:?}"
    );
}
