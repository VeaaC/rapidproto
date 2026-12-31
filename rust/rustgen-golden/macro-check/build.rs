// Writes two calls of every `*_stream!` macro in the goldens, one per form, each selecting every
// field, into one block. tests/corpus_compile_rust.py looks for the same line prefixes as this
// script, in the code it generates for its sample of the fetched corpus.

use std::fmt::Write as _;
use std::path::{Path, PathBuf};
use std::{env, fs};

fn main() {
    let goldens = Path::new(env!("CARGO_MANIFEST_DIR")).join("../goldens");
    println!("cargo::rerun-if-changed={}", goldens.display());
    let mut files: Vec<PathBuf> = fs::read_dir(&goldens)
        .expect("read goldens")
        .map(|entry| entry.expect("golden entry").path())
        .filter(|path| path.extension().is_some_and(|e| e == "rs"))
        .collect();
    files.sort();

    let (mut macros, mut called) = (0, 0);
    let mut calls = String::from("{\nlet mut state = ();\n");
    for file in files {
        let text = fs::read_to_string(&file).expect("read golden");
        let mut path = "";
        let mut keys = Vec::new();
        for line in text.lines().map(str::trim_start) {
            if line.starts_with("macro_rules! ") {
                macros += 1;
            } else if let Some(rest) = line.strip_prefix("($($f:ident => $c:expr),* $(,)?) => { ") {
                // Each key's calls of the macro's `@r` arms name the macro by its path.
                let (_, rest) = rest.split_once(" [$crate").expect("the macro's path");
                path = rest.split_once("!(@r").expect("the macro's path").0;
            } else if line.starts_with("(@r $m:ident $l:lifetime $bad:ident) =>") {
                // Every macro has at least `unknown`. No rows found means the shape changed.
                assert!(!keys.is_empty(), "no field rows in {}", file.display());
                let plain = keys.iter().map(|key| format!("{key} => |_| ()"));
                let shared = keys.iter().map(|key| format!("{key} => |_, _| ()"));
                let plain = plain.collect::<Vec<_>>().join(", ");
                let shared = shared.collect::<Vec<_>>().join(", ");
                let path = format!("::rustgen_golden{path}");
                writeln!(calls, "let _ = {path}! {{ {plain} }};").unwrap();
                writeln!(calls, "let _ = {path}!(&mut state; {{ {shared} }});").unwrap();
                keys.clear();
                called += 1;
            } else if let Some(rest) = line.strip_prefix("(@r $m:ident $l:lifetime ") {
                keys.push(rest.split_once(')').expect("a field row").0);
            }
        }
    }
    calls.push_str("}\n");
    // If the macros' shape changes, this must fail, not silently stop checking anything.
    assert!(
        called > 0 && called == macros,
        "found {macros} macros but built calls for {called}"
    );
    let out = PathBuf::from(env::var_os("OUT_DIR").expect("OUT_DIR"));
    fs::write(out.join("calls.rs"), calls).expect("write calls");
}
