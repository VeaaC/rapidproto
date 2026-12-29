//! End-to-end smoke test: runs each generator backend this build has on the consumer example and
//! checks that it produces plausible Rust and reports errors the same way. The golden tests compare
//! the output byte for byte; this one checks that each backend is wired up.

use std::path::PathBuf;

use rapidproto_build::{
    fallback_reason, generate_with, GenError, Generated, Request, SourceFile, BACKENDS,
};

/// CI builds the crate once with a failing C++ compiler and sets `RAPIDPROTO_EXPECT_FALLBACK`, so
/// the build must have fallen back to the wasm generator.
#[test]
fn fell_back_when_expected() {
    if std::env::var_os("RAPIDPROTO_EXPECT_FALLBACK").is_some() {
        assert!(fallback_reason().is_some(), "expected the wasm fallback");
        assert_eq!(BACKENDS.len(), 1, "only the wasm generator: {BACKENDS:?}");
    }
}

// `request` through every backend, which must agree: the same output, warnings and sources read,
// or the same error code and message.
fn generate_each(request: &Request) -> Vec<Result<(Generated, Vec<String>), GenError>> {
    let results: Vec<_> = BACKENDS
        .iter()
        .map(|&b| generate_with(b, request))
        .collect();
    let comparable: Vec<_> = results
        .iter()
        .map(|r| {
            r.as_ref()
                .map(|(g, read)| (g.code.as_str(), &g.warnings, read))
                .map_err(|e| (e.code, e.message.as_str()))
        })
        .collect();
    assert!(
        comparable.windows(2).all(|w| w[0] == w[1]),
        "the backends {BACKENDS:?} disagree: {comparable:?}"
    );
    results
}

fn proto(name: &str) -> SourceFile {
    let path = PathBuf::from(env!("CARGO_MANIFEST_DIR"))
        .join("../../examples/consumer/proto")
        .join(name);
    SourceFile {
        name: name.to_owned(),
        body: std::fs::read_to_string(&path).expect("read fixture proto"),
    }
}

#[test]
fn generates_rust_for_the_consumer_example() {
    let request = Request {
        entries: vec!["message.proto".to_owned()],
        sources: vec![proto("message.proto"), proto("types.proto")],
        stream: true, // both decoders
        ..Request::default()
    };
    for result in generate_each(&request) {
        let (generated, _) = result.expect("generation succeeds");
        check_consumer_output(&generated.code);
        assert!(generated.warnings.is_empty(), "{:?}", generated.warnings);
    }
}

#[test]
fn the_generator_reports_the_sources_it_read() {
    // message.proto imports types.proto. The frame also offers a schema nothing imports.
    let unrelated = SourceFile {
        name: "unrelated.proto".to_owned(),
        body: "syntax = \"proto3\"; package other; message Other {}".to_owned(),
    };
    let request = Request {
        entries: vec!["message.proto".to_owned()],
        sources: vec![proto("message.proto"), proto("types.proto"), unrelated],
        ..Request::default()
    };
    for result in generate_each(&request) {
        let (_, read) = result.expect("generation succeeds");
        assert_eq!(read, ["message.proto", "types.proto"]);
    }
}

#[test]
fn profile_lines_and_profiles_reach_both_backends() {
    let request = |profile: &str, lines: &[(&str, &str)]| Request {
        entries: vec!["message.proto".to_owned()],
        sources: vec![proto("message.proto"), proto("types.proto")],
        profiles: vec![SourceFile {
            name: "p.modes".to_owned(),
            body: profile.to_owned(),
        }],
        lines: lines
            .iter()
            .map(|(directive, name)| ((*directive).to_owned(), (*name).to_owned()))
            .collect(),
        ..Request::default()
    };
    // A line given on its own has no place for an error to point at, or a note.
    for result in generate_each(&request(
        "",
        &[("drop", "demo.Point"), ("raw", "demo.Point")],
    )) {
        let error = result.expect_err("a conflict");
        assert_eq!(error.message, "error: 'demo.Point' is already dropped");
    }
    // A profile line conflicting with an earlier one in the file points at both.
    for result in generate_each(&request("drop demo.Point\nraw demo.Point\n", &[])) {
        let error = result.expect_err("a conflict");
        assert_eq!(
            error.message,
            "p.modes:2:5: error: 'demo.Point' is already dropped\np.modes:1:6: note: by this entry"
        );
    }
}

#[test]
fn warnings_come_with_the_code() {
    let request = Request {
        entries: vec!["ms.proto".to_owned()],
        sources: vec![SourceFile {
            name: "ms.proto".to_owned(),
            body: "syntax = \"proto2\";\npackage ms;\n\
                   message Container { option message_set_wire_format = true; extensions 4 to max; }\n"
                .to_owned(),
        }],
        ..Request::default()
    };
    for result in generate_each(&request) {
        let (generated, _) = result.expect("generation succeeds");
        assert_eq!(
            generated.warnings,
            ["ms.proto:3:9: warning: 'ms.Container' uses the MessageSet wire format, so all of it \
              decodes as unknown fields"]
        );
        assert!(generated.code.contains("Container"));
    }
}

#[test]
fn serialize_impls_are_opt_in() {
    let request = |serde: bool| Request {
        entries: vec!["message.proto".to_owned()],
        sources: vec![proto("message.proto"), proto("types.proto")],
        serde,
        ..Request::default()
    };
    for result in generate_each(&request(false)) {
        let rust = result.expect("generation succeeds").0.code;
        assert!(!rust.contains("serde"), "no serde by default:\n{rust}");
    }
    for result in generate_each(&request(true)) {
        let rust = result.expect("generation succeeds").0.code;
        assert!(
            rust.contains("::rapidproto::serde::Serialize for"),
            "expected the Serialize impls:\n{rust}"
        );
    }
}

fn check_consumer_output(rust: &str) {
    assert!(
        rust.contains("mod demo"),
        "expected the demo module:\n{rust}"
    );
    assert!(
        rust.contains("Shape"),
        "expected the Shape message:\n{rust}"
    );
    assert!(
        rust.contains("pub mod stream") && rust.contains("Visitor<'a>"),
        "expected the stream visitor model:\n{rust}"
    );
}

#[test]
fn a_missing_import_is_reported_not_panicked() {
    // Only the entry is supplied; its import of types.proto cannot be resolved.
    let request = Request {
        entries: vec!["message.proto".to_owned()],
        sources: vec![proto("message.proto")],
        ..Request::default()
    };
    for result in generate_each(&request) {
        let error = result.expect_err("missing import should fail");
        assert_eq!(error.code, 3, "resolve-stage exit code");
        // The message is the diagnostic as rapidproto-rust prints it. Display is its first line
        // without the `error:` marker, to sit after someone else's colon; Debug, what a build
        // script's `main` prints, keeps the note.
        let (location, rest) = error
            .message
            .split_once(": error: ")
            .expect("a located error");
        assert!(location.starts_with("message.proto:"), "{}", error.message);
        assert_eq!(
            rest,
            "cannot find 'types.proto'\nnote: include the directory this import path is relative to"
        );
        assert_eq!(
            error.to_string(),
            format!("{location}: cannot find 'types.proto'")
        );
        assert_eq!(
            format!("{error:?}"),
            format!(
                "{location}: cannot find 'types.proto'\n\
                 note: include the directory this import path is relative to"
            )
        );
    }
}

/// The generator is the one place the options are validated; an invalid one is a clean bad-frame
/// error (exit 2) naming the option.
#[test]
fn an_invalid_module_path_is_rejected() {
    for module_path in [
        "",
        "demo",
        "crate::",
        "crate::1demo",
        "crate::de-mo",
        "crate::self",
    ] {
        let request = Request {
            entries: vec!["message.proto".to_owned()],
            sources: vec![proto("message.proto"), proto("types.proto")],
            module_path: module_path.to_owned(),
            ..Request::default()
        };
        for result in generate_each(&request) {
            let error = result.expect_err("invalid module path should fail");
            assert_eq!(error.code, 2, "bad-frame exit code for {module_path:?}");
            assert!(
                error.message.contains("must be `crate` or a path from it"),
                "error for {module_path:?}: {}",
                error.message
            );
        }
    }
}
