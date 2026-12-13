//! Dogfooding gate: regenerate every committed `rustgen-golden` golden through each generator backend
//! this build has (the native library and the embedded wasm blob, see the crate docs) and assert it is
//! byte-identical to the checked-in file.
//!
//! The committed goldens are rustgen output pinned against the C++ generator by the `[rustgen-golden]`
//! case in `tests/test_rustgen.cpp`. So that case (C++ CI) and this test together prove every backend
//! the crate ships produces exactly what native rustgen does, continuously, through the code a
//! consumer's build script actually runs.
//!
//! The golden set mirrors that C++ case: one plain golden per `tests/corpus/**.proto` (stem =
//! basename) plus the `tests/bench/bench.proto` and `tests/wire_fixtures/wire_all.proto` goldens;
//! the stream-only golden; four field-modes goldens, whose profiles are mirrored from
//! `test_rustgen.cpp` (the `*_spec()` helpers); and the bench schema under
//! `tests/bench/records_sparse.modes`, a profile file both sides read. Each is generated for its
//! module in the golden crate, named after its stem. If either side changes, this test fails loudly
//! with a diff, which is the point.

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

/// Regenerate one golden and compare to the committed file; record the stem as verified.
fn check(stem: &str, generated: &str, backend: Backend, verified: &mut BTreeSet<String>) {
    let path = golden_dir().join(format!("{stem}.rs"));
    let committed = std::fs::read_to_string(&path)
        .unwrap_or_else(|e| panic!("read golden {}: {e}", path.display()));
    assert!(
        generated == committed,
        "{backend:?} output for golden '{stem}' differs from the committed golden {}.\n\
         The build's generator drifted from native rustgen, or a golden was not regenerated.",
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

/// A plain golden (no field modes), emitted with BOTH models (arena + stream), matching the committed
/// plain goldens (test_rustgen's `both`).
fn gen_plain(proto: &Path, stem: &str, backend: Backend) -> String {
    gen(config_for(proto, stem, backend).stream(true), proto)
}

/// A field-modes golden: `modes` is a `.modes` profile. Emitted arena-only (field modes are
/// arena-storage options, N/A to a streaming visitor), matching test_rustgen's modes goldens.
fn gen_modes(proto: &Path, stem: &str, modes: &str, backend: Backend) -> String {
    gen(config_for(proto, stem, backend).field_modes(modes), proto)
}

/// A stream-only golden (stream model, no arena): the `Config::arena(false).stream(true)` path.
fn gen_stream_only(proto: &Path, stem: &str, backend: Backend) -> String {
    gen(
        config_for(proto, stem, backend).arena(false).stream(true),
        proto,
    )
}

/// Every `*.proto` under `dir`, recursively, sorted (deterministic) — the plain-golden corpus.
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

    // The stream-only golden (no arena), mirroring test_rustgen.cpp's `streamonly` case.
    let nestenum = root.join("tests/corpus/nsedge/nestenum.proto");
    let generated = gen_stream_only(&nestenum, "streamonly", backend);
    check("streamonly", &generated, backend, &mut verified);
    let sibpkg = root.join("tests/corpus/nsedge/sibpkg.proto");
    let generated = gen_stream_only(&sibpkg, "streamonly_flat", backend);
    check("streamonly_flat", &generated, backend, &mut verified);

    // Field-modes goldens — profiles mirrored from test_rustgen.cpp's *_spec() helpers (no `name`
    // directive, matching their empty profile_name).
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

    // Every committed golden must have been regenerated and checked -- so a new golden cannot slip
    // in unverified by this gate.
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
        "committed goldens not covered by this gate ({backend:?}): {unverified:?}"
    );
}
