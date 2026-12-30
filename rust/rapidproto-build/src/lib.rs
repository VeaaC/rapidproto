//! Runs RapidProto's generator in `build.rs` to write Rust decoders for your Protobuf schemas.
//!
//! The generator reads proto2, proto3 and editions 2023 and 2024 schemas without protoc. Imports
//! of the well-known types, such as `google/protobuf/timestamp.proto`, need no file on disk.
//!
//! Your crate needs the [`rapidproto`] runtime as a dependency and this crate as a build
//! dependency. Write both requirements with `=` and the same version number. Mixed versions usually
//! fail to compile, starting with the error
//! `use the same version of rapidproto and rapidproto-build`. Before 1.0, a new minor version can
//! break your build script or the code that reads the messages, but a new patch version won't.
//! The `rapidproto` docs say [what that covers][versions].
//!
//! Here is a schema in `proto/message.proto` and the build script that generates its decoders:
//!
//! ```proto
//! syntax = "proto3";
//! package shop;
//!
//! message Order {
//!   string id = 1;
//!   repeated int64 quantities = 2;
//! }
//! ```
//!
//! ```no_run
//! // build.rs
//! fn main() -> Result<(), rapidproto_build::GenError> {
//!     rapidproto_build::Config::new("crate::schema")
//!         .include("proto")
//!         .compile(&["proto/message.proto"])?;
//!     Ok(())
//! }
//! ```
//!
//! [`Config::compile`] writes `message.rs` to `OUT_DIR`, taking the stem of the first path. The
//! `include!` goes in the module named by the path passed to [`Config::new`], `crate::schema`:
//!
//! ```ignore
//! // src/main.rs
//! mod schema {
//!     include!(concat!(env!("OUT_DIR"), "/message.rs"));
//! }
//!
//! use schema::arena::shop::Order;
//!
//! fn main() -> Result<(), rapidproto::DecodeError> {
//!     let input = b"\x0a\x03B12";
//!     let arena = rapidproto::Arena::new();
//!     let order = Order::decode(input, &arena)?;
//!     assert_eq!(order.id(), "B12");
//!     Ok(())
//! }
//! ```
//!
//! By default `Config` generates only [arena decoders]. For `package shop` they land in
//! `schema::arena::shop`. To see what a schema's messages, enums and fields turn into, browse the
//! runtime's [`example`] module, which also explains [how names are formed][names].
//!
//! Some other methods change the output:
//!
//! - [`Config::stream`] adds streaming decoders.
//! - [`Config::field_modes_file`] and [`Config::field_modes`] add a decode profile, and
//!   [`Config::drop`], [`Config::raw`] and [`Config::unknown_fields`] add single profile entries.
//! - [`Config::serde`] makes the arena messages and enums serializable with serde.
//!
//! [`Config::generate`] hands you the code and the schema's warnings, and writes nothing.
//!
//! To keep the generated code under version control and review its diffs like any other source,
//! generate it with the `rapidproto-rust` command instead of a build script.
//! `cargo install rapidproto-build --version 0.1.0` installs it. Its flags set the same options
//! as `Config`'s methods, and `rapidproto-rust --help` lists them.
//!
//! # How the generator runs
//!
//! RapidProto's generator is implemented in C++. The native generator is that C++ code built from
//! source during your build, which takes a C++17 compiler. The wasm generator is the same code
//! compiled ahead of time to WebAssembly, shipped in this crate and run in the [`wasmi`]
//! interpreter. Both produce the same generated code.
//!
//! The `native` and `wasm` features choose which of them your build has, and the default has both.
//! `Config` then uses the native generator if it built and the wasm generator if it didn't. When it
//! falls back, the first `compile` call prints a warning that begins
//! `rapidproto-build fell back to the slower wasm generator` and gives the reason, then a second
//! one that says what to do; [`fallback_reason`] gives the reason too. To build one generator only,
//! set `default-features = false` and pick its feature:
//!
//! - `native` leaves out the interpreter and its dependencies. Without a C++ compiler your crate
//!   then fails to build, with no generator to fall back to.
//! - `wasm` doesn't attempt the C++ build, so there's no warning. Pick it when your machines have
//!   no C++ compiler, as on a slim CI image.
//!
//! Cargo [compiles build scripts and their dependencies without optimization][build-override], in
//! release builds too, which leaves the wasm generator slow. It can take minutes on a large schema.
//! [The crate's README][times] has times for a few sizes. To optimize build-time code, add this to
//! your workspace root's `Cargo.toml`:
//!
//! ```toml
//! [profile.dev.build-override]
//! opt-level = 3
//!
//! [profile.release.build-override]
//! opt-level = 3
//! ```
//!
//! A workspace member's profiles are ignored, with a warning, and a dependency can't set them for
//! you. The override also covers every other proc macro and build script in the build, with their
//! dependencies, so those take longer to compile. Turn it on only when the wasm generator does the
//! work; the larger your schemas, the more it saves. The native generator is compiled optimized in
//! every profile and gains nothing from it.
//!
//! # Recursion limit
//!
//! rustc gives up instantiating generic code once it nests deeper than its recursion limit, which
//! defaults to 128. Generated code can reach it through a chain of message types in which each
//! holds the next as a field. Each message in the chain costs one level, and each `repeated` field
//! two. So a chain longer than about 128 messages, or about 64 joined by `repeated` fields, stops
//! the build, and rustc reports `reached the recursion limit while instantiating`. Few schemas have
//! chains that long. If yours does, set a higher limit at the top of the failing crate's root file,
//! such as `lib.rs` or `main.rs`:
//!
//! ```
//! #![recursion_limit = "256"]
//! ```
//!
//! With [`Config::serde`], serializing the messages can hit the limit as well, in whichever crate
//! calls the serializer. When the messages come from another crate, the error points into that
//! crate's generated file, but the attribute belongs in the one doing the serializing.
//!
//! [`rapidproto`]: https://docs.rs/rapidproto/latest/rapidproto/
//! [versions]: https://docs.rs/rapidproto/latest/rapidproto/#versions
//! [arena decoders]: https://docs.rs/rapidproto/latest/rapidproto/#arena-and-streaming-decoders
//! [`example`]: https://docs.rs/rapidproto/latest/rapidproto/example/index.html
//! [names]: https://docs.rs/rapidproto/latest/rapidproto/example/index.html#names
//! [`wasmi`]: https://docs.rs/wasmi/latest/wasmi/
//! [build-override]: https://doc.rust-lang.org/cargo/reference/profiles.html#build-dependencies
//! [times]: https://github.com/VeaaC/rapidproto/blob/main/rust/rapidproto-build/README.md#native-and-wasm-generators
#![warn(missing_docs)]

use std::collections::btree_map::Entry;
use std::collections::{BTreeMap, BTreeSet};
use std::env;
use std::path::{Component, Path, PathBuf};
use std::sync::{Mutex, PoisonError};

/// Why this build of the crate uses the wasm generator although the `native` feature is on: the
/// reason the native one did not build, such as `no C++17 compiler could build it`. `None` when it
/// built, or when the `native` feature is off.
///
/// [`Config::compile`] prints it in a cargo warning. A program that calls [`Config::generate`]
/// can print it itself.
pub fn fallback_reason() -> Option<&'static str> {
    NATIVE_FALLBACK
}

/// See [`fallback_reason`].
const NATIVE_FALLBACK: Option<&str> = option_env!("RAPIDPROTO_BUILD_FALLBACK");

/// With [`NATIVE_FALLBACK`], what to do in the build to get the native generator.
const NATIVE_FALLBACK_FIX: Option<&str> = option_env!("RAPIDPROTO_BUILD_FALLBACK_FIX");

/// One in-memory file: a `.proto` source, named as an `import` spells it (e.g. `"types.proto"`), or
/// a decode profile, named as its errors call it.
#[doc(hidden)]
#[derive(Clone, Debug)]
pub struct SourceFile {
    pub name: String,
    pub body: String,
}

/// The inputs for one generation: the entry files (the roots of the import closure, each named as
/// an `import` would spell it), the sources the entries and their imports may pull in, and the
/// options. A superset of the sources is fine; only what the closure reaches is used.
#[doc(hidden)]
pub struct Request {
    /// The entry `.proto`s, named as an `import` would spell them.
    pub entries: Vec<String>,
    /// The entries and every file they may import.
    pub sources: Vec<SourceFile>,
    /// Decode profiles: each a `.modes` file's text (`drop`, `raw` and `unknown-fields` lines) and
    /// the name its errors call it. Empty for the default, which decodes every field.
    pub profiles: Vec<SourceFile>,
    /// Profile lines given on their own: the directive (`drop`, `raw` or `unknown-fields`) and the
    /// name it takes.
    pub lines: Vec<(String, String)>,
    /// Adds `has_unknown_fields()` to every arena message (see [`Config::unknown_present`]).
    pub unknown_present: bool,
    /// Generates the arena decoders (default on; see [`Config::arena`]).
    pub arena: bool,
    /// Generates the streaming decoders (default off; see [`Config::stream`]).
    pub stream: bool,
    /// Implements `serde::Serialize` (default off; see [`Config::serde`]).
    pub serde: bool,
    /// Where the generated file is included (see [`Config::new`]).
    pub module_path: String,
}

impl Default for Request {
    /// No entries or sources, no decode profile, arena decoders only, included at the crate root.
    fn default() -> Self {
        Request {
            entries: Vec::new(),
            sources: Vec::new(),
            profiles: Vec::new(),
            lines: Vec::new(),
            unknown_present: false,
            arena: true,
            stream: false,
            serde: false,
            module_path: "crate".to_owned(),
        }
    }
}

/// An error from the generator.
///
/// It displays as one line, such as `shop.proto:3:5: unknown type 'Money' in message 'shop.Order'`.
/// Its `Debug` form, which a build script's `main` prints when it returns the error, adds the
/// `note:` lines that follow it.
pub struct GenError {
    /// The generator's status: 2 for a malformed request, 3 for a schema that does not resolve, 4
    /// for a bad decode profile; negative for an I/O or internal failure. The tests read it.
    #[doc(hidden)]
    pub code: i32,
    /// The diagnostic as `rapidproto-rust` prints it: `shop.proto:3:5: error: unknown type ...`, or
    /// `error: ...` without a location, then any `note:` lines.
    pub message: String,
}

impl GenError {
    /// An error with no location, from `message` and any `note:` lines after it.
    fn new(code: i32, message: impl std::fmt::Display) -> Self {
        GenError {
            code,
            message: format!("error: {message}"),
        }
    }

    /// The diagnostic without its `error:` marker.
    fn unmarked(&self) -> String {
        without_severity(&self.message, "error")
    }
}

/// `diagnostic` with the `<severity>: ` after its location removed, or at its start when it has no
/// location: `a.proto:1:2: error: x` becomes `a.proto:1:2: x`.
fn without_severity(diagnostic: &str, severity: &str) -> String {
    let marker = format!(": {severity}: ");
    let first_line = diagnostic.lines().next().unwrap_or_default();
    // A location ends in `:<line>:<col>`, which keeps a path that itself holds the marker intact.
    let is_number = |part: Option<&str>| {
        part.is_some_and(|p| !p.is_empty() && p.bytes().all(|b| b.is_ascii_digit()))
    };
    let located = first_line
        .match_indices(&marker)
        .map(|(at, _)| at)
        .find(|&at| {
            let mut parts = first_line[..at].rsplitn(3, ':');
            let (column, line) = (parts.next(), parts.next());
            is_number(column) && is_number(line) && parts.next().is_some()
        });
    match located {
        Some(at) => format!(
            "{}: {}",
            &diagnostic[..at],
            &diagnostic[at + marker.len()..]
        ),
        None => diagnostic
            .strip_prefix(&marker[2..])
            .unwrap_or(diagnostic)
            .to_owned(),
    }
}

impl std::fmt::Display for GenError {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.write_str(self.unmarked().lines().next().unwrap_or_default())
    }
}

impl std::fmt::Debug for GenError {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.write_str(&self.unmarked())
    }
}

impl std::error::Error for GenError {}

/// Encodes a [`Request`] into the byte frame the generator takes, through either backend.
/// include/rapidproto/rustgen/frame.hpp in the repository documents the layout and decodes it, and
/// the generator validates the options. A layout change bumps the `RPWF7` magic on both sides and
/// needs the wasm blob and the cpp/ copy rebuilt with wasm/build-wasm.sh; CI checks both.
mod frame {
    use super::{GenError, Request};

    /// Writes a little-endian u32 count or length. A value past `u32::MAX` is an error, never
    /// truncated, so a huge source can't wrap its length prefix and corrupt the frame.
    fn put_len(buf: &mut Vec<u8>, n: usize) -> Result<(), GenError> {
        let len = u32::try_from(n).map_err(|_| {
            GenError::new(
                -1,
                "the schemas and profiles are over the generator's 4 GiB limit",
            )
        })?;
        buf.extend_from_slice(&len.to_le_bytes());
        Ok(())
    }

    fn put_bytes(buf: &mut Vec<u8>, bytes: &[u8]) -> Result<(), GenError> {
        put_len(buf, bytes.len())?;
        buf.extend_from_slice(bytes);
        Ok(())
    }

    pub(super) fn encode(request: &Request) -> Result<Vec<u8>, GenError> {
        let mut buf = Vec::new();
        buf.extend_from_slice(b"RPWF7\n");
        put_len(&mut buf, request.entries.len())?;
        for entry in &request.entries {
            put_bytes(&mut buf, entry.as_bytes())?;
        }
        for files in [&request.sources, &request.profiles] {
            put_len(&mut buf, files.len())?;
            for file in files {
                put_bytes(&mut buf, file.name.as_bytes())?;
                put_bytes(&mut buf, file.body.as_bytes()).map_err(|_| {
                    GenError::new(
                        -1,
                        format!("'{}' is over the generator's 4 GiB limit", file.name),
                    )
                })?;
            }
        }
        put_len(&mut buf, request.lines.len())?;
        for (directive, name) in &request.lines {
            put_bytes(&mut buf, directive.as_bytes())?;
            put_bytes(&mut buf, name.as_bytes())?;
        }
        buf.push(u8::from(request.unknown_present));
        buf.push(u8::from(request.arena));
        buf.push(u8::from(request.stream));
        buf.push(u8::from(request.serde));
        put_bytes(&mut buf, request.module_path.as_bytes())?;
        Ok(buf)
    }
}

/// A way to run the generator (see [How the generator runs](crate#how-the-generator-runs)).
#[doc(hidden)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Backend {
    #[cfg(rp_native)]
    Native,
    #[cfg(feature = "wasm")]
    Wasm,
}

/// The backends this build has, the one [`Config`] uses first.
#[doc(hidden)]
pub const BACKENDS: &[Backend] = &[
    #[cfg(rp_native)]
    Backend::Native,
    #[cfg(feature = "wasm")]
    Backend::Wasm,
];

/// What [`Config::generate`] makes: the code, and the schema's warnings.
#[derive(Debug)]
#[non_exhaustive]
pub struct Generated {
    /// The generated Rust.
    pub code: String,
    /// Each warning as `rapidproto-rust` prints it, such as
    /// `shop.proto:3:9: warning: 'shop.Box' uses the MessageSet wire format, so all of it decodes
    /// as unknown fields`. A warning names a part of the schema that the code decodes differently
    /// than the schema says. The code compiles either way.
    pub warnings: Vec<String>,
}

/// Runs the generator on `request` through `backend`, and returns what it generated with the names
/// of the request's sources it read. Public so the tests can check that the backends agree.
#[doc(hidden)]
pub fn generate_with(
    backend: Backend,
    request: &Request,
) -> Result<(Generated, Vec<String>), GenError> {
    let frame = frame::encode(request)?;
    let (status, text) = match backend {
        #[cfg(rp_native)]
        Backend::Native => native::run(&frame)?,
        #[cfg(feature = "wasm")]
        Backend::Wasm => wasm::run(frame)?,
    };
    if status != 0 {
        return Err(GenError {
            code: status,
            message: String::from_utf8_lossy(&text).trim_end().to_owned(),
        });
    }
    // The warnings and the names of the sources read, one per line, then the code.
    let cut_short = || internal("the generator's output is cut short");
    let (warnings, rest) = section(&text).ok_or_else(cut_short)?;
    let (read, code) = section(rest).ok_or_else(cut_short)?;
    let lines = |bytes: &[u8]| -> Vec<String> {
        String::from_utf8_lossy(bytes)
            .lines()
            .map(str::to_owned)
            .collect()
    };
    let generated = Generated {
        code: String::from_utf8_lossy(code).into_owned(),
        warnings: lines(warnings),
    };
    Ok((generated, lines(read)))
}

/// The section at the start of `text`, a little-endian u32 length and that many bytes, and the
/// bytes after it.
fn section(text: &[u8]) -> Option<(&[u8], &[u8])> {
    let (len, rest) = text.split_first_chunk::<4>()?;
    rest.split_at_checked(usize::try_from(u32::from_le_bytes(*len)).ok()?)
}

/// The generator compiled by the build script, called in-process through its C ABI
/// (src/rustgen/native_entry.cpp in the repository).
#[cfg(rp_native)]
mod native {
    use std::ffi::{c_char, c_int, c_void};

    use super::{internal, GenError};

    type Sink = extern "C" fn(context: *mut c_void, data: *const c_char, len: usize);

    extern "C" {
        fn rapidproto_rustgen_run(
            frame: *const c_char,
            frame_len: usize,
            sink: Sink,
            context: *mut c_void,
        ) -> c_int;
    }

    // The stack the generator gets, as much as the wasm module links with: room for the parser's
    // and resolver's depth-capped recursion on a deep schema, whatever thread the caller is on.
    const STACK_BYTES: usize = 8 << 20;

    /// The generator's status and its output (the warnings, the names of the sources read and the
    /// code, or the error message).
    pub(super) fn run(frame: &[u8]) -> Result<(i32, Vec<u8>), GenError> {
        std::thread::scope(|scope| {
            std::thread::Builder::new()
                .stack_size(STACK_BYTES)
                .spawn_scoped(scope, || call(frame))
                .map_err(internal)?
                .join()
                .map_err(|_| internal("the native generator panicked"))
        })
    }

    fn call(frame: &[u8]) -> (i32, Vec<u8>) {
        // Copies the output the generator hands over; `context` is the `Vec` below.
        extern "C" fn sink(context: *mut c_void, data: *const c_char, len: usize) {
            // SAFETY: `context` is the `&mut Vec<u8>` passed to the call, alive and unaliased for
            // its duration; `data` is valid for `len` bytes during this callback.
            unsafe {
                let out = &mut *context.cast::<Vec<u8>>();
                out.extend_from_slice(std::slice::from_raw_parts(data.cast::<u8>(), len));
            }
        }
        let mut text = Vec::new();
        // SAFETY: `frame` is valid for `frame.len()` bytes, and `sink` and `context` fit each
        // other; the generator calls `sink` once, before returning, and lets no exception escape.
        let status = unsafe {
            rapidproto_rustgen_run(
                frame.as_ptr().cast(),
                frame.len(),
                sink,
                std::ptr::from_mut(&mut text).cast(),
            )
        };
        if status == -1 {
            let detail = String::from_utf8_lossy(&text);
            text = format!("error: internal error in the native generator: {detail}").into_bytes();
        }
        (status, text)
    }
}

/// The embedded wasm generator in the wasmi interpreter: the frame as stdin, the output on stdout
/// or stderr, the status as the exit code.
#[cfg(feature = "wasm")]
mod wasm {
    use std::io::Cursor;
    use std::sync::OnceLock;

    use wasmi::{Engine, Linker, Module, Store};
    use wasmi_wasi::sync::WasiCtxBuilder;
    use wasmi_wasi::wasi_common::pipe::{ReadPipe, WritePipe};
    use wasmi_wasi::WasiCtx;

    use super::{internal, GenError};

    /// The embedded generator. Rebuilt by `wasm/build-wasm.sh` and byte-checked in CI, so it stays
    /// in sync with the generator source.
    const RUSTGEN_WASM: &[u8] = include_bytes!("../wasm/rustgen.wasm");

    /// The generator's status and its output (the warnings, the names of the sources read and the
    /// code, or the error message).
    pub(super) fn run(frame: Vec<u8>) -> Result<(i32, Vec<u8>), GenError> {
        // Validating the embedded generator is the one expensive step, and it never changes, so it
        // is compiled once per process; only the store and the instance are per call.
        let (engine, module) = compiled();

        // In-memory stdio: the frame as stdin, stdout and stderr captured. The pipes are cloneable
        // handles over a shared buffer: the WasiCtx holds one clone, and this function keeps the
        // other to read afterwards.
        let stdout = WritePipe::new_in_memory();
        let stderr = WritePipe::new_in_memory();
        let wasi = WasiCtxBuilder::new()
            .stdin(Box::new(ReadPipe::from(frame)))
            .stdout(Box::new(stdout.clone()))
            .stderr(Box::new(stderr.clone()))
            .build();

        let mut store = Store::new(engine, wasi);
        let mut linker: Linker<WasiCtx> = Linker::new(engine);
        wasmi_wasi::sync::add_to_linker(&mut linker, |ctx| ctx).map_err(internal)?;

        let instance = linker
            .instantiate_and_start(&mut store, module)
            .map_err(internal)?;
        let start = instance
            .get_typed_func::<(), ()>(&store, "_start")
            .map_err(internal)?;
        let run = start.call(&mut store, ());

        // Drop the store to release its clone of the pipe buffers, so the captured bytes can be
        // taken out.
        drop(store);
        let exit = match run {
            Ok(()) => 0,
            // A WASI `proc_exit(n)` surfaces here; anything else is a real trap, not a clean exit.
            Err(error) => match error.i32_exit_status() {
                Some(code) => code,
                None => return Err(internal(error)),
            },
        };
        Ok((exit, take(if exit == 0 { stdout } else { stderr })))
    }

    /// The embedded generator, compiled once and reused across calls. It is fixed when this crate
    /// builds, so a failed compile here means a broken build, hence the panic.
    fn compiled() -> &'static (Engine, Module) {
        static CELL: OnceLock<(Engine, Module)> = OnceLock::new();
        CELL.get_or_init(|| {
            let engine = Engine::default();
            let module = Module::new(&engine, RUSTGEN_WASM)
                .expect("the embedded generator is a valid module");
            (engine, module)
        })
    }

    /// Takes the bytes a finished in-memory pipe captured; the caller holds the only handle.
    fn take(pipe: WritePipe<Cursor<Vec<u8>>>) -> Vec<u8> {
        pipe.try_into_inner()
            .expect("pipe still shared after the store was dropped")
            .into_inner()
    }
}

/// A failure that isn't a generator error, such as a trap in the interpreter, a thread that didn't
/// start, or a file that can't be read. It has no exit code, so it is reported as -1.
fn internal(error: impl std::fmt::Display) -> GenError {
    GenError::new(-1, error)
}

/// A decode profile as `Config` was given it.
#[derive(Debug)]
enum Profile {
    /// From [`Config::field_modes_file`]: read when generating, its errors naming the path.
    File(PathBuf),
    /// From [`Config::field_modes`]: its errors call it `<field-modes>`, or `<field-modes N>` for
    /// the Nth.
    Text(String),
}

/// Options for generating decoders.
///
/// The [crate docs](crate) show how to use it in `build.rs`.
#[derive(Debug)]
pub struct Config {
    module_path: String,
    includes: Vec<PathBuf>,
    profiles: Vec<Profile>,
    lines: Vec<(String, String)>, // directive, name
    unknown_present: bool,
    arena: bool,
    stream: bool,
    serde: bool,
    backend: Backend,
}

impl Config {
    /// Creates a config whose output you include at `module_path`.
    ///
    /// A new config generates only arena decoders and applies no
    /// [decode profile](Config::field_modes_file). Until you add directories with
    /// [`include`](Config::include), an import can name any `.proto` file under the current
    /// directory, by its path relative to it. A build script runs in the package root.
    ///
    /// The module path names the module that will hold the `include!`, written from the crate root:
    /// `crate` for the root itself, or a path such as `crate::schema`. Each segment after `crate`
    /// is an ASCII identifier, with keywords written raw, as in `crate::r#type`. `new` accepts any
    /// string. [`generate`](Config::generate) and [`compile`](Config::compile) return a
    /// [`GenError`] for most malformed paths, but a bare keyword, as in `crate::type`, gets past
    /// them and fails to compile in the generated file.
    ///
    /// The generated code refers to its own items by absolute paths that start with the module
    /// path, so it compiles only in the module that path names. Anywhere else, rustc rejects it
    /// with E0433 errors in the generated file, each saying it can't find a module on that path.
    /// The module can't be inside a function body, whose items have no `crate::` path; in a
    /// doctest, that means declaring `fn main` yourself. Include each file once per crate. A
    /// package's library, binaries and `tests/` files are separate crates, though, and each can
    /// include it at the same path.
    ///
    /// Two generated files need two module paths, and two `Config`s with them, as in the example
    /// below. A schema that both files import is then generated into each, as separate types. To
    /// share them, pass both schemas to one `compile`, which writes a single file.
    ///
    /// # Examples
    ///
    /// ```no_run
    /// // build.rs
    /// use rapidproto_build::{Config, GenError};
    ///
    /// fn main() -> Result<(), GenError> {
    ///     Config::new("crate::proto::orders")
    ///         .include("proto")
    ///         .compile(&["proto/orders.proto"])?;
    ///     Config::new("crate::proto::users")
    ///         .include("proto")
    ///         .stream(true)
    ///         .compile(&["proto/users.proto"])?;
    ///     Ok(())
    /// }
    /// ```
    ///
    /// ```ignore
    /// // src/lib.rs
    /// pub mod proto {
    ///     pub mod orders {
    ///         include!(concat!(env!("OUT_DIR"), "/orders.rs"));
    ///     }
    ///     pub mod users {
    ///         include!(concat!(env!("OUT_DIR"), "/users.rs"));
    ///     }
    /// }
    /// ```
    pub fn new(module_path: impl Into<String>) -> Self {
        Config {
            module_path: module_path.into(),
            includes: Vec::new(),
            profiles: Vec::new(),
            lines: Vec::new(),
            unknown_present: false,
            arena: true,
            stream: false,
            serde: false,
            backend: BACKENDS[0],
        }
    }

    /// Adds a directory to search for `.proto` files.
    ///
    /// Once you add one, the current directory is no longer searched. If several directories have the
    /// same file, the first one added wins.
    pub fn include(mut self, dir: impl Into<PathBuf>) -> Self {
        self.includes.push(dir.into());
        self
    }

    /// Adds the decode profile in the file at `path`, which changes what the arena decoders store.
    ///
    /// A profile holds one directive per line, and `#` starts a comment:
    ///
    /// - `drop pkg.Msg.field` removes the field and its accessor.
    /// - `raw pkg.Msg.field` keeps a message or group field as its encoded message. The accessor
    ///   returns it as [`ProtoBytes`], in an `Option` for a singular field and in a slice for a
    ///   `repeated` one, ready for the field type's `decode`.
    /// - `unknown-fields pkg.Msg` adds `has_unknown_fields()` to the message.
    ///
    /// `drop` and `raw` also take a message type, `pkg.Msg`, to cover every field of that type, and
    /// `drop` takes an enum type the same way. A directive for a field wins over one for its type.
    /// Neither applies to a `oneof` member, `raw` does not apply to a `map` field, and `drop` does
    /// not apply to a `required` field. Naming such a field fails, and a directive for its type
    /// leaves it as it is.
    ///
    /// The file is read when the code is generated, and its errors name it, as in
    /// `lean.modes:3:6: no field or type named 'shop.Order.note'`. [`compile`](Config::compile)
    /// tells cargo to run the build script again when it changes. Several profiles, and the entries
    /// that [`drop`](Config::drop), [`raw`](Config::raw) and
    /// [`unknown_fields`](Config::unknown_fields) add, combine into one. A profile leaves the
    /// streaming decoders as they are, and generating with one fails while
    /// [`arena`](Config::arena) is off.
    ///
    /// ```no_run
    /// // build.rs
    /// rapidproto_build::Config::new("crate::schema")
    ///     .field_modes_file("lean.modes")
    ///     .compile(&["shop.proto"])
    ///     .expect("generate decoders");
    /// ```
    ///
    /// [`ProtoBytes`]: https://docs.rs/rapidproto/latest/rapidproto/struct.ProtoBytes.html
    pub fn field_modes_file(mut self, path: impl Into<PathBuf>) -> Self {
        self.profiles.push(Profile::File(path.into()));
        self
    }

    /// Adds a decode profile from its text, written as for
    /// [`field_modes_file`](Config::field_modes_file).
    ///
    /// Its errors name it `<field-modes>`, as in
    /// `<field-modes>:1:6: no field or type named 'shop.Order.notes'`. A second one is
    /// `<field-modes 2>`, and so on.
    ///
    /// ```no_run
    /// // build.rs
    /// rapidproto_build::Config::new("crate::schema")
    ///     .field_modes("drop shop.Order.notes\nraw shop.Order.items")
    ///     .compile(&["shop.proto"])
    ///     .expect("generate decoders");
    /// ```
    pub fn field_modes(mut self, modes: impl Into<String>) -> Self {
        self.profiles.push(Profile::Text(modes.into()));
        self
    }

    /// Drops the field `name` from the arena decoders, or every field of the type `name`.
    ///
    /// It adds to the decode profile like a `drop` line, under the rules
    /// [`field_modes_file`](Config::field_modes_file) lists.
    pub fn drop(mut self, name: impl Into<String>) -> Self {
        self.lines.push(("drop".to_owned(), name.into()));
        self
    }

    /// Keeps the message or group field `name` encoded, for a later `decode`, or every such field
    /// of the message type `name`.
    pub fn raw(mut self, name: impl Into<String>) -> Self {
        self.lines.push(("raw".to_owned(), name.into()));
        self
    }

    /// Adds `has_unknown_fields()` to the arena message `message`.
    pub fn unknown_fields(mut self, message: impl Into<String>) -> Self {
        self.lines
            .push(("unknown-fields".to_owned(), message.into()));
        self
    }

    /// Adds `has_unknown_fields()` to every arena message.
    ///
    /// It returns `true` if the encoded message had a field the schema does not declare. Unknown
    /// fields inside a sub-message do not count. It is part of the
    /// [decode profile](Config::field_modes_file), which needs the arena decoders.
    pub fn unknown_present(mut self, yes: bool) -> Self {
        self.unknown_present = yes;
        self
    }

    /// Generates arena decoders, which decode the whole message into an [`Arena`].
    ///
    /// They are on by default. At least one of `arena` and [`stream`](Config::stream) must be on,
    /// and a [decode profile](Config::field_modes_file) needs `arena`.
    ///
    /// [`Arena`]: https://docs.rs/rapidproto/latest/rapidproto/struct.Arena.html
    pub fn arena(mut self, yes: bool) -> Self {
        self.arena = yes;
        self
    }

    /// Generates streaming decoders, which pass the fields you select to your handlers.
    ///
    /// They are off by default. The [`rapidproto::stream`] docs show how to use them.
    ///
    /// Each message gets a `msg_stream!` macro, which builds a visitor from your handlers. The macro
    /// expands where you call it and reaches the rest of the generated code through the path given to
    /// [`Config::new`], so each module on that path must be visible from the call. Make the
    /// modules `pub` to call it from `tests/` or another crate. To call it from elsewhere in the
    /// crate, a module nested below the crate root needs `pub(crate)`.
    ///
    /// A `proc-macro` crate cannot export macros, so streaming decoders do not compile there. Put
    /// the generated code in a separate crate instead.
    ///
    /// [`rapidproto::stream`]: https://docs.rs/rapidproto/latest/rapidproto/stream/index.html
    pub fn stream(mut self, yes: bool) -> Self {
        self.stream = yes;
        self
    }

    /// Implements `serde::Serialize` for the arena messages and the types generated for the schema's
    /// enums.
    ///
    /// It is off by default. When it is on, the generated code needs the `serde` feature of
    /// `rapidproto`, and does not compile without it. The [`rapidproto` docs] describe the output.
    ///
    /// To make this optional in your own crate, declare a `serde` feature that enables
    /// `rapidproto/serde`, and read it in `build.rs`:
    ///
    /// ```no_run
    /// // build.rs
    /// rapidproto_build::Config::new("crate::schema")
    ///     .serde(std::env::var_os("CARGO_FEATURE_SERDE").is_some())
    ///     .compile(&["message.proto"])
    ///     .expect("generate decoders");
    /// ```
    ///
    /// [`rapidproto` docs]: https://docs.rs/rapidproto/latest/rapidproto/#serde
    pub fn serde(mut self, yes: bool) -> Self {
        self.serde = yes;
        self
    }

    /// Generates through `backend` instead of the default one, so the tests can check that the
    /// backends agree.
    #[doc(hidden)]
    pub fn backend(mut self, backend: Backend) -> Self {
        self.backend = backend;
        self
    }

    /// Generates decoders for `entries` and everything they import, and returns the code with the
    /// schema's warnings, such as one for a message in the MessageSet wire format.
    ///
    /// [`Config::compile`] also writes the file and tells cargo when to re-run the build script.
    ///
    /// Imports resolve against every `.proto` file under the include directories. A symbolic link
    /// to the include directory, or to a directory between it and the link, is skipped, so a loop
    /// ends.
    ///
    /// An entry is named by its path as given, relative to the first include directory that holds
    /// it, as protoc names one. An entry reached through a symbolic link keeps the link's name. An
    /// include directory with a `..` after a directory name is still tried in turn, with links
    /// resolved on both sides. An entry with such a `..`, or one that no include directory holds as
    /// given, is named by its resolved path. If no include directory holds that either, it is named
    /// by its file name. Generating fails when two entries get one name, or when an import of an
    /// entry's name would read a different file, such as one an earlier include directory holds.
    pub fn generate(&self, entries: &[impl AsRef<Path>]) -> Result<Generated, GenError> {
        self.generate_reading(entries)
            .map(|(generated, _)| generated)
    }

    /// [`Config::generate`], which also returns the paths of the `.proto` files the generator read.
    fn generate_reading(
        &self,
        entries: &[impl AsRef<Path>],
    ) -> Result<(Generated, Vec<PathBuf>), GenError> {
        // The profiles first, as rapidprotoc reads them, so an unreadable profile is reported
        // before any include directory or entry.
        let mut profiles = Vec::with_capacity(self.profiles.len());
        let mut texts = 0;
        for profile in &self.profiles {
            profiles.push(match profile {
                Profile::File(path) => SourceFile {
                    name: path.display().to_string(),
                    body: read_profile(path)?,
                },
                Profile::Text(text) => {
                    texts += 1;
                    SourceFile {
                        name: if texts == 1 {
                            "<field-modes>".to_owned()
                        } else {
                            format!("<field-modes {texts}>")
                        },
                        body: text.clone(),
                    }
                }
            });
        }

        // Canonicalize the include dirs once. The source walk keys files under them, and naming
        // falls back on them wherever the paths as given can't place an entry. Errors name a
        // directory or an entry as it was given.
        let cannot_read_dir = |dir: &Path, e: std::io::Error| {
            internal(format!(
                "cannot read include directory '{}': {}",
                dir.display(),
                io_reason(&e)
            ))
        };
        let given = self.include_dirs();
        let includes: Vec<PathBuf> = given
            .iter()
            .map(|dir| dir.canonicalize().map_err(|e| cannot_read_dir(dir, e)))
            .collect::<Result<_, _>>()?;

        let mut sources = BTreeMap::new();
        for (include, dir) in includes.iter().zip(&given) {
            collect_protos(include, include, &mut vec![include.clone()], &mut sources)
                .map_err(|e| cannot_read_dir(dir, e))?;
        }
        // Read each entry before the naming checks, or a directory given as an entry can fail as
        // shadowed.
        let mut named = Vec::with_capacity(entries.len());
        for entry in entries {
            let entry = entry.as_ref();
            let canonical = entry.canonicalize().map_err(|e| cannot_read(entry, &e))?;
            let body = std::fs::read_to_string(&canonical).map_err(|e| cannot_read(entry, &e))?;
            let name = entry_name(entry, &given, &canonical, &includes);
            named.push((entry, name, canonical, body));
        }
        // The generator knows a file by its name, so of two files with one name it would read one.
        for (at, (entry, name, canonical, _)) in named.iter().enumerate() {
            let earlier = named[..at]
                .iter()
                .find(|(_, n, c, _)| n == name && c != canonical);
            if let Some((other, ..)) = earlier {
                return Err(one_name(other, entry, name));
            }
        }
        let mut entry_names = Vec::with_capacity(named.len());
        for (entry, name, canonical, body) in named {
            match sources.entry(name.clone()) {
                Entry::Occupied(mut slot) => {
                    // Every import of `name` reads the include directory's file instead of the
                    // entry (protoc calls the entry shadowed).
                    if slot.get().0.canonicalize().ok().as_ref() != Some(&canonical) {
                        let first = given
                            .iter()
                            .map(|dir| {
                                if dir == Path::new(".") {
                                    PathBuf::from(&name)
                                } else {
                                    dir.join(&name)
                                }
                            })
                            .find(|path| path.is_file())
                            .unwrap_or_else(|| slot.get().0.clone());
                        return Err(shadowed(entry, &first, &name));
                    }
                    slot.get_mut().0 = entry.to_path_buf();
                }
                Entry::Vacant(slot) => {
                    slot.insert((entry.to_path_buf(), body));
                }
            }
            entry_names.push(name);
        }
        let (mut paths, sources): (BTreeMap<String, PathBuf>, Vec<SourceFile>) = sources
            .into_iter()
            .map(|(name, (path, body))| ((name.clone(), path), SourceFile { name, body }))
            .unzip();
        let request = Request {
            entries: entry_names,
            sources,
            profiles,
            lines: self.lines.clone(),
            unknown_present: self.unknown_present,
            arena: self.arena,
            stream: self.stream,
            serde: self.serde,
            module_path: self.module_path.clone(),
        };
        let (generated, read) = generate_with(self.backend, &request)?;
        let read = read.iter().filter_map(|name| paths.remove(name)).collect();
        Ok((generated, read))
    }

    /// Generates decoders for `entries` and everything they import, writes them to `OUT_DIR`, and
    /// returns the file's path.
    ///
    /// The file is named after the first entry, so `proto/message.proto` gives `message.rs`. A second
    /// call whose first entry has the same name, such as `other/message.proto`, fails. Use
    /// [`Config::generate`] to write such files under names of your own.
    ///
    /// Cargo re-runs the build script when an entry, a `.proto` file the entries import or a
    /// [profile file](Config::field_modes_file) changes. `compile` arranges this with
    /// `cargo:rerun-if-changed` lines, which stop Cargo from watching the rest of the package; if
    /// the build script reads another file, print a `cargo:rerun-if-changed` line for it too.
    ///
    /// It passes the schema's warnings to cargo as cargo warnings.
    pub fn compile(&self, entries: &[impl AsRef<Path>]) -> Result<PathBuf, GenError> {
        // Warned from here, in the user's build script, because cargo hides the warnings of a
        // dependency's build script. This crate's build.rs sets the reason and the fix together.
        if let (Some(reason), Some(fix)) = (NATIVE_FALLBACK, NATIVE_FALLBACK_FIX) {
            static WARNED: std::sync::Once = std::sync::Once::new();
            WARNED.call_once(|| {
                println!(
                    "cargo:warning=rapidproto-build fell back to the slower wasm generator because \
                     the native one did not build: {reason}"
                );
                println!(
                    "cargo:warning={fix}, or depend on rapidproto-build with `default-features = \
                     false, features = [\"wasm\"]` to use the wasm one without this warning"
                );
            });
        }
        let out_dir = env::var_os("OUT_DIR").ok_or_else(|| {
            GenError::new(
                -1,
                "OUT_DIR is unset\nnote: call compile() from a build script, or use generate()",
            )
        })?;
        // One file covers the whole closure; name it after the first entry's stem, so several
        // compile() calls in one build script land in distinct files.
        let stem = entries
            .first()
            .and_then(|e| e.as_ref().file_stem())
            .map_or_else(|| "schema".to_owned(), |s| s.to_string_lossy().into_owned());
        let out_path = PathBuf::from(out_dir).join(format!("{stem}.rs"));
        // A build script runs once per process, so this remembers the files of this build only.
        // Checked before generating, so a clash fails fast.
        static WRITTEN: Mutex<BTreeSet<PathBuf>> = Mutex::new(BTreeSet::new());
        let first = WRITTEN
            .lock()
            .unwrap_or_else(PoisonError::into_inner)
            .insert(out_path.clone());
        if !first {
            return Err(GenError::new(
                -1,
                format!(
                    "an earlier compile() call in this build script also writes '{stem}.rs'\n\
                     note: call generate() and write each file under a name of your own"
                ),
            ));
        }
        let (generated, read) = self.generate_reading(entries)?;
        for warning in &generated.warnings {
            println!("cargo:warning={}", without_severity(warning, "warning"));
        }
        std::fs::write(&out_path, generated.code).map_err(|e| {
            GenError::new(
                -1,
                format!("cannot write '{}': {}", out_path.display(), io_reason(&e)),
            )
        })?;

        // Rebuild tracking: the schemas the generator read, the entries among them, and the profile
        // files.
        for path in &read {
            println!("cargo:rerun-if-changed={}", path.display());
        }
        for profile in &self.profiles {
            if let Profile::File(path) = profile {
                println!("cargo:rerun-if-changed={}", path.display());
            }
        }
        Ok(out_path)
    }

    /// The include path: the added directories, or the cwd (the crate root in a build script) when
    /// none was added.
    fn include_dirs(&self) -> Vec<PathBuf> {
        if self.includes.is_empty() {
            vec![PathBuf::from(".")]
        } else {
            self.includes.clone()
        }
    }
}

/// The profile file at `path`, read as rapidprotoc reads one. Bytes that aren't UTF-8 become
/// U+FFFD, so a name holding them matches no field. Only a regular file is read, so a directory
/// doesn't read as an empty profile and a device such as `/dev/zero` doesn't read forever.
fn read_profile(path: &Path) -> Result<String, GenError> {
    if let Ok(metadata) = std::fs::metadata(path) {
        if !metadata.is_file() {
            let kind = if metadata.is_dir() {
                "a directory"
            } else {
                "not a regular file"
            };
            return Err(internal(format!("'{}' is {kind}", path.display())));
        }
    }
    let bytes = std::fs::read(path).map_err(|e| cannot_read(path, &e))?;
    Ok(String::from_utf8_lossy(&bytes).into_owned())
}

/// The error for two entries, `first` and `second`, that are both named `name`.
fn one_name(first: &Path, second: &Path, name: &str) -> GenError {
    GenError::new(
        3,
        format!(
            "'{}' and '{}' would both be named '{name}'\n\
             note: pick include directories under which their paths differ",
            first.display(),
            second.display()
        ),
    )
}

/// The error for `entry`, named `name`, when every import of `name` reads `shadow` instead.
fn shadowed(entry: &Path, shadow: &Path, name: &str) -> GenError {
    GenError::new(
        3,
        format!(
            "'{}' is shadowed by '{}', which an import of '{name}' finds first\n\
             note: pass '{}' instead, or put a directory that holds '{}' first among the \
             include directories",
            entry.display(),
            shadow.display(),
            shadow.display(),
            entry.display()
        ),
    )
}

/// The error for `path`, a file that can't be read.
fn cannot_read(path: &Path, error: &std::io::Error) -> GenError {
    internal(format!(
        "cannot read '{}': {}",
        path.display(),
        io_reason(error)
    ))
}

/// `error`'s description without Rust's ` (os error N)`, as rapidprotoc words it.
fn io_reason(error: &std::io::Error) -> String {
    let text = error.to_string();
    match text.rfind(" (os error ") {
        Some(at) if text.ends_with(')') => text[..at].to_owned(),
        _ => text,
    }
}

/// Names `entry` by its path as given, relative to the first of `given` that holds it, so an entry
/// through a linked directory keeps the name its imports use. A directory of `given` with a `..`
/// after a directory name is compared resolved, against `canonical`. An entry with such a `..`, or
/// one no directory holds, is [`import_relative_name`] of the resolved paths.
fn entry_name(entry: &Path, given: &[PathBuf], canonical: &Path, includes: &[PathBuf]) -> String {
    if let Some(entry) = absolute_as_given(entry) {
        for (dir, include) in given.iter().zip(includes) {
            let name = match absolute_as_given(dir) {
                Some(dir) => entry.strip_prefix(dir).map(to_slash),
                None => canonical.strip_prefix(include).map(to_slash),
            };
            if let Ok(name) = name {
                return name;
            }
        }
    }
    import_relative_name(canonical, includes)
}

/// `path` made absolute without resolving symbolic links, and without its `.` components. Leading
/// `..`s step up from the working directory, since on POSIX `current_dir` has no links and on
/// Windows a `..` drops the name before it. Any other `..` gives `None`, as it may follow a link.
fn absolute_as_given(path: &Path) -> Option<PathBuf> {
    let relative = matches!(
        path.components().next(),
        Some(Component::CurDir | Component::ParentDir | Component::Normal(_))
    );
    let absolute;
    let (mut out, components) = if relative {
        (std::env::current_dir().ok()?, path.components())
    } else {
        absolute = std::path::absolute(path).ok()?;
        (PathBuf::new(), absolute.components())
    };
    let mut leading = relative;
    for component in components {
        match component {
            Component::CurDir => {}
            Component::ParentDir if leading => {
                out.pop();
            }
            Component::ParentDir => return None,
            other => {
                leading = false;
                out.push(other);
            }
        }
    }
    Some(out)
}

/// The name an `import` would use for `entry`: its path relative to the first `includes` directory
/// that contains it, otherwise its file name. `entry` and `includes` must already be canonicalized
/// (see [`Config::generate`]) so the prefix comparison is done in matching terms.
fn import_relative_name(entry: &Path, includes: &[PathBuf]) -> String {
    for include in includes {
        if let Ok(rel) = entry.strip_prefix(include) {
            return to_slash(rel);
        }
    }
    entry
        .file_name()
        .map(|n| n.to_string_lossy().into_owned())
        .unwrap_or_default()
}

/// Adds the path and text of every `.proto` under `dir`, recursively, keyed by its path relative to
/// `root` (the include dir) with forward slashes, so the key matches an `import` string on any
/// platform. `chain` holds the canonical paths of the directories from `root` down to `dir`, which
/// comes last.
///
/// Symbolic links are followed, as protoc follows them when it opens an import, and a file is keyed
/// by its path through the link. A directory whose canonical path is on `chain` is skipped, since a
/// link has led back into the walk. One reached by two paths is walked under each.
///
/// Only `dir` itself must be readable. Below it, a directory or file that can't be read, or isn't
/// UTF-8, is skipped: an import that needs it fails as a missing import, or finds a file of the
/// same name in a later include dir. So an include path over a large tree (the CLI's default, the
/// current directory) doesn't fail on an unrelated file.
fn collect_protos(
    root: &Path,
    dir: &Path,
    chain: &mut Vec<PathBuf>,
    out: &mut BTreeMap<String, (PathBuf, String)>,
) -> std::io::Result<()> {
    for entry in std::fs::read_dir(dir)?.flatten() {
        let path = entry.path();
        let Ok(file_type) = entry.file_type() else {
            continue;
        };
        // The canonical path of a subdirectory. Resolving one takes a system call per component, so
        // only a link is resolved; any other directory's is `dir`'s plus its name.
        let canonical = if file_type.is_symlink() {
            path.canonicalize().ok().filter(|target| target.is_dir())
        } else if file_type.is_dir() {
            chain.last().map(|parent| parent.join(entry.file_name()))
        } else {
            None
        };
        if let Some(canonical) = canonical {
            if !chain.contains(&canonical) {
                chain.push(canonical);
                // An unreadable subdirectory is skipped.
                let _ = collect_protos(root, &path, chain, out);
                chain.pop();
            }
        } else if path.extension().is_some_and(|e| e == "proto") {
            let rel = path.strip_prefix(root).unwrap_or(&path);
            // The first include dir wins, as in protoc: keep this file only if no earlier include
            // dir provided the same key.
            if let Entry::Vacant(slot) = out.entry(to_slash(rel)) {
                if let Ok(body) = std::fs::read_to_string(&path) {
                    slot.insert((path, body));
                }
            }
        }
    }
    Ok(())
}

/// A relative path with forward slashes, as import keys are written on every OS.
fn to_slash(path: &Path) -> String {
    path.components()
        .filter_map(|c| match c {
            Component::Normal(s) => Some(s.to_string_lossy()),
            _ => None,
        })
        .collect::<Vec<_>>()
        .join("/")
}

#[cfg(test)]
mod tests {
    use std::collections::BTreeMap;
    use std::fs;
    use std::path::PathBuf;

    use super::{collect_protos, without_severity, Config};

    /// A fresh, empty directory for one test.
    fn scratch(test: &str) -> PathBuf {
        let dir = std::env::temp_dir().join(format!("rp-build-{}-{test}", std::process::id()));
        let _ = fs::remove_dir_all(&dir);
        fs::create_dir_all(&dir).expect("create a scratch directory");
        dir
    }

    #[test]
    fn compile_tracks_the_entries_and_their_imports_only() {
        let dir = scratch("tracked");
        fs::create_dir(dir.join("sub")).unwrap();
        fs::write(
            dir.join("a.proto"),
            "syntax = \"proto3\"; import \"sub/b.proto\"; message A { B b = 1; }",
        )
        .unwrap();
        fs::write(dir.join("sub/b.proto"), "syntax = \"proto3\"; message B {}").unwrap();
        fs::write(dir.join("c.proto"), "syntax = \"proto3\"; message C {}").unwrap();

        let entry = dir.join("a.proto");
        let (_, read) = Config::new("crate")
            .include(&dir)
            .generate_reading(&[&entry])
            .unwrap();
        let include = dir.canonicalize().unwrap();
        assert_eq!(read, [entry, include.join("sub").join("b.proto")]);
        fs::remove_dir_all(&dir).unwrap();
    }

    #[cfg(unix)]
    #[test]
    fn a_symlink_loop_below_a_linked_directory_ends_the_walk() {
        let dir = scratch("loop");
        fs::create_dir_all(dir.join("include")).unwrap();
        fs::create_dir_all(dir.join("elsewhere/inner/deeper")).unwrap();
        std::os::unix::fs::symlink("../elsewhere", dir.join("include/lib")).unwrap();
        std::os::unix::fs::symlink("..", dir.join("elsewhere/inner/deeper/up")).unwrap();
        fs::write(
            dir.join("elsewhere/inner/x.proto"),
            "syntax = \"proto3\"; message X {}",
        )
        .unwrap();

        // `up` leads back to `inner`, which the walk is inside, so `x.proto` is keyed once.
        let root = dir.join("include").canonicalize().unwrap();
        let mut sources = BTreeMap::new();
        collect_protos(&root, &root, &mut vec![root.clone()], &mut sources).unwrap();
        assert_eq!(sources.keys().collect::<Vec<_>>(), ["lib/inner/x.proto"]);
        fs::remove_dir_all(&dir).unwrap();
    }

    #[cfg(unix)]
    #[test]
    fn a_schema_in_a_linked_directory_is_imported_through_the_link() {
        let dir = scratch("linked");
        for sub in ["include", "elsewhere"] {
            fs::create_dir(dir.join(sub)).unwrap();
        }
        fs::write(
            dir.join("elsewhere/b.proto"),
            "syntax = \"proto3\"; package b; message B {}",
        )
        .unwrap();
        std::os::unix::fs::symlink("../elsewhere", dir.join("include/lib")).unwrap();
        let entry = dir.join("include/a.proto");
        fs::write(
            &entry,
            "syntax = \"proto3\"; import \"lib/b.proto\"; message A { b.B b = 1; }",
        )
        .unwrap();

        let (generated, read) = Config::new("crate")
            .include(dir.join("include"))
            .generate_reading(&[&entry])
            .unwrap();
        assert!(generated.code.contains("pub struct B<'a>"));
        // Tracked by its path through the link.
        let include = dir.join("include").canonicalize().unwrap();
        assert_eq!(read, [entry, include.join("lib").join("b.proto")]);
        fs::remove_dir_all(&dir).unwrap();
    }

    /// Writes each `(path, text)` under `dir`, creating its directories.
    fn write_all(dir: &std::path::Path, files: &[(&str, &str)]) {
        for (path, text) in files {
            let path = dir.join(path);
            fs::create_dir_all(path.parent().unwrap()).unwrap();
            fs::write(path, text).unwrap();
        }
    }

    // `b.proto` imports `lnk/a.proto`, the name the entry `lnk/a.proto` must have too, or `A` is
    // read twice under two names.
    #[cfg(unix)]
    #[test]
    fn an_entry_through_a_linked_directory_keeps_the_link_s_name() {
        let dir = scratch("entrylink");
        write_all(
            &dir,
            &[
                ("real/a.proto", "syntax = \"proto3\"; message A {}"),
                (
                    "real/b.proto",
                    "syntax = \"proto3\"; import \"lnk/a.proto\"; message B { A a = 1; }",
                ),
            ],
        );
        std::os::unix::fs::symlink("real", dir.join("lnk")).unwrap();
        let generated = Config::new("crate")
            .include(&dir)
            .generate(&[dir.join("lnk/a.proto"), dir.join("lnk/b.proto")])
            .unwrap();
        assert!(generated.code.contains("pub struct B<'a>"));
        fs::remove_dir_all(&dir).unwrap();
    }

    // `shared/../shared` holds no `a.proto`, so `proto` names the entry `lnk/a.proto`, the name
    // `b.proto` imports.
    #[cfg(unix)]
    #[test]
    fn an_include_directory_spelled_with_dot_dot_that_does_not_hold_the_entry_is_passed_over() {
        let dir = scratch("dotdotpass");
        write_all(
            &dir,
            &[
                ("shared/keep.proto", "syntax = \"proto3\";"),
                ("proto/real/a.proto", "syntax = \"proto3\"; message A {}"),
                (
                    "proto/b.proto",
                    "syntax = \"proto3\"; import \"lnk/a.proto\"; message B { A a = 1; }",
                ),
            ],
        );
        std::os::unix::fs::symlink("real", dir.join("proto/lnk")).unwrap();
        let generated = Config::new("crate")
            .include(dir.join("shared/../shared"))
            .include(dir.join("proto"))
            .generate(&[dir.join("proto/lnk/a.proto"), dir.join("proto/b.proto")])
            .unwrap();
        assert!(generated.code.contains("pub struct B<'a>"));
        fs::remove_dir_all(&dir).unwrap();
    }

    // A `..` that starts a relative path steps up from the working directory, as in
    // `include("../proto")`, and the entry keeps the link's name.
    #[cfg(unix)]
    #[test]
    fn paths_that_start_with_dot_dot_keep_the_link_s_name() {
        let dir = scratch("leadingdotdot");
        write_all(
            &dir,
            &[
                ("proto/real/a.proto", "syntax = \"proto3\"; message A {}"),
                (
                    "proto/b.proto",
                    "syntax = \"proto3\"; import \"lnk/a.proto\"; message B { A a = 1; }",
                ),
            ],
        );
        std::os::unix::fs::symlink("real", dir.join("proto/lnk")).unwrap();
        let up: PathBuf = std::env::current_dir()
            .unwrap()
            .components()
            .skip(1)
            .map(|_| std::path::Component::ParentDir)
            .collect();
        let proto = up.join(dir.strip_prefix("/").unwrap()).join("proto");
        let generated = Config::new("crate")
            .include(&proto)
            .generate(&[proto.join("lnk/a.proto"), proto.join("b.proto")])
            .unwrap();
        assert!(generated.code.contains("pub struct B<'a>"));
        fs::remove_dir_all(&dir).unwrap();
    }

    // Through `..` the path as given isn't trusted, so the entry gets its resolved path's name,
    // `a.proto`, the name `b.proto` imports.
    #[test]
    fn an_entry_through_dot_dot_gets_its_resolved_name() {
        let dir = scratch("dotdot");
        write_all(
            &dir,
            &[
                ("inc/sub/x.proto", "syntax = \"proto3\"; message X {}"),
                ("inc/a.proto", "syntax = \"proto3\"; message A {}"),
                (
                    "inc/b.proto",
                    "syntax = \"proto3\"; import \"a.proto\"; message B { A a = 1; }",
                ),
            ],
        );
        let generated = Config::new("crate")
            .include(dir.join("inc"))
            .generate(&[dir.join("inc/sub/../a.proto"), dir.join("inc/b.proto")])
            .unwrap();
        assert!(generated.code.contains("pub struct B<'a>"));
        fs::remove_dir_all(&dir).unwrap();
    }

    // `other/c.proto` is under no include directory, so it is named `c.proto` too.
    #[test]
    fn two_entries_with_one_name_are_refused() {
        let dir = scratch("onename");
        let message = "syntax = \"proto3\"; message C {}";
        write_all(
            &dir,
            &[("proto/c.proto", message), ("other/c.proto", message)],
        );
        let error = Config::new("crate")
            .include(dir.join("proto"))
            .generate(&[dir.join("proto/c.proto"), dir.join("other/c.proto")])
            .unwrap_err();
        assert!(
            error.message.contains("would both be named 'c.proto'"),
            "{error}"
        );
        fs::remove_dir_all(&dir).unwrap();
    }

    // An import of `b.proto` finds `inc/b.proto` first, so the entry `inc2/b.proto` would be lost.
    #[test]
    fn an_entry_an_earlier_include_directory_shadows_is_refused() {
        let dir = scratch("shadowed");
        write_all(
            &dir,
            &[
                ("inc/b.proto", "syntax = \"proto3\"; message X {}"),
                ("inc2/b.proto", "syntax = \"proto3\"; message Y {}"),
            ],
        );
        let inc = dir.join("inc");
        let error = Config::new("crate")
            .include(&inc)
            .include(dir.join("inc2"))
            .generate(&[dir.join("inc2/b.proto")])
            .unwrap_err();
        let shadow = format!("is shadowed by '{}'", inc.join("b.proto").display());
        assert!(error.message.contains(&shadow), "{error}");
        fs::remove_dir_all(&dir).unwrap();
    }

    // The first include directory, spelled with `..`, holds `sub/x.proto`, the name `ux.proto`
    // imports. The second holds it as given, under the name `x.proto`, but comes later.
    #[test]
    fn an_include_directory_spelled_with_dot_dot_keeps_its_place_in_the_order() {
        let dir = scratch("includedotdot");
        write_all(
            &dir,
            &[
                (
                    "inc/sub/deeper/keep.proto",
                    "syntax = \"proto3\"; message Keep {}",
                ),
                ("inc/sub/x.proto", "syntax = \"proto3\"; message SX {}"),
                (
                    "inc/ux.proto",
                    "syntax = \"proto3\"; import \"sub/x.proto\"; message UX { SX x = 1; }",
                ),
            ],
        );
        let generated = Config::new("crate")
            .include(dir.join("inc/sub/deeper/../.."))
            .include(dir.join("inc/sub"))
            .generate(&[dir.join("inc/sub/x.proto"), dir.join("inc/ux.proto")])
            .unwrap();
        assert!(generated.code.contains("pub struct UX<'a>"));
        fs::remove_dir_all(&dir).unwrap();
    }

    // The shadowing file is named under the include directory the build script gave, here the link
    // `lnk`.
    #[cfg(unix)]
    #[test]
    fn the_shadowing_file_is_named_under_its_include_directory_as_given() {
        let dir = scratch("shadowlink");
        write_all(
            &dir,
            &[
                ("inc/b.proto", "syntax = \"proto3\"; message X {}"),
                ("inc2/b.proto", "syntax = \"proto3\"; message Y {}"),
            ],
        );
        std::os::unix::fs::symlink("inc", dir.join("lnk")).unwrap();
        let error = Config::new("crate")
            .include(dir.join("lnk"))
            .include(dir.join("inc2"))
            .generate(&[dir.join("inc2/b.proto")])
            .unwrap_err();
        let shadow = format!("is shadowed by '{}'", dir.join("lnk/b.proto").display());
        assert!(error.message.contains(&shadow), "{error}");
        fs::remove_dir_all(&dir).unwrap();
    }

    // An entry that is a directory fails to read, before the naming checks, which would call it
    // shadowed by `inc/b.proto`.
    #[test]
    fn an_entry_that_is_a_directory_cannot_be_read() {
        let dir = scratch("direntry");
        write_all(
            &dir,
            &[
                ("inc/b.proto", "syntax = \"proto3\";"),
                ("inc2/b.proto/keep.proto", "syntax = \"proto3\";"),
            ],
        );
        let error = Config::new("crate")
            .include(dir.join("inc"))
            .include(dir.join("inc2"))
            .generate(&[dir.join("inc2/b.proto")])
            .unwrap_err();
        assert!(error.message.starts_with("error: cannot read"), "{error}");
        fs::remove_dir_all(&dir).unwrap();
    }

    #[test]
    fn the_severity_marker_comes_out_after_the_location() {
        assert_eq!(
            without_severity("a.proto:1:2: error: x", "error"),
            "a.proto:1:2: x"
        );
        assert_eq!(
            without_severity("a.proto:1:2: warning: x", "warning"),
            "a.proto:1:2: x"
        );
        assert_eq!(without_severity("error: x\nnote: y", "error"), "x\nnote: y");
        // A path that holds the marker keeps it.
        assert_eq!(
            without_severity("d: error: e/u.proto:3:17: error: x", "error"),
            "d: error: e/u.proto:3:17: x"
        );
        assert_eq!(
            without_severity("error: u.proto:3:17: error: x", "error"),
            "error: u.proto:3:17: x"
        );
    }
}
