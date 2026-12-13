//! The generated OSM decoders (from `build.rs`). The one generated file holds both decoders:
//! `arena::OSMPBF` (messages in an [`Arena`](rapidproto::Arena), read through borrowing accessors;
//! used by [`walk_arena`](crate::walk_arena)) and `stream::OSMPBF` (the streaming decoder, used by
//! [`walk_stream`](crate::walk_stream)). The example runs the same workload through both.

// `pub(crate)`, not private: the stream macros reach the generated code through this path, and
// `walk_stream` calls them from outside this module.
pub(crate) mod generated {
    include!(concat!(env!("OUT_DIR"), "/fileformat.rs"));
}

/// The arena decoders: `decode()` into an `Arena`, then read the message through its accessors.
pub use generated::arena::OSMPBF as arena;
/// The streaming decoders: `Msg::new(bytes)?.decode(visitor)`, one handler call per field, with no
/// message built. The `*_stream!` macros and `*Visitor` traits live here too.
pub use generated::stream::OSMPBF as stream;
