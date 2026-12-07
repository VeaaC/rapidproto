//! The `rapidproto-rust` command-line tool, which generates Rust decoders from `.proto` files.
//!
//! It runs the same generator as [`rapidproto_build::Config`], through its public methods only, and
//! writes the code to a file or to standard output. `rapidproto-rust --help` lists its options.

use std::ffi::OsString;
use std::io::Write;
use std::path::PathBuf;
use std::process::ExitCode;

use rapidproto_build::Config;

/// The help; its first line is the usage a usage error prints.
const HELP: &str = "\
usage: rapidproto-rust --module-path <path> [options] <entry.proto>...

Input and output:
  --module-path <path>  name the module that includes the output, such as crate::schema
  -I <dir>              look for imported schemas in <dir> (repeatable; default: .)
  -o, --out <file>      write the generated Rust to <file> instead of standard output

Generated code:
  --stream              also generate streaming decoders
  --no-arena            don't generate arena decoders
  --serde               implement serde::Serialize, which needs rapidproto's serde feature

Decode profile, arena decoder only (repeatable):
  --field-modes <file>  read a profile from <file>; see Config::field_modes_file
  --drop <name>         drop a field, or every field of type <name>
  --raw <name>          keep a sub-message field raw, or every field of type <name>
  --unknown <message>   add has_unknown_fields() to <message>
  --unknown-present     add has_unknown_fields() to every message

Other:
  -h, --help            print this help
  --version             print the version
";

/// The flags that take a value.
const VALUE_FLAGS: &[&str] = &[
    "--module-path",
    "-I",
    "-o",
    "--out",
    "--field-modes",
    "--drop",
    "--raw",
    "--unknown",
];

/// The flags that take none.
const BOOL_FLAGS: &[&str] = &["--unknown-present", "--stream", "--no-arena", "--serde"];

/// A parsed command line.
struct Args {
    entries: Vec<PathBuf>,
    config: Config,
    out: Option<PathBuf>,
}

/// What the command line asks for.
enum Parsed {
    Run(Box<Args>),
    /// --help or --version, already answered.
    Done,
}

/// A usage error: the message, any `note:` lines, and whether the command line is malformed, which
/// rapidprotoc follows with the one-line usage.
struct Usage {
    message: String,
    malformed: bool,
}

impl Usage {
    fn malformed(message: impl Into<String>) -> Self {
        Usage {
            message: message.into(),
            malformed: true,
        }
    }

    fn conflict(message: impl Into<String>) -> Self {
        Usage {
            message: message.into(),
            malformed: false,
        }
    }
}

fn main() -> ExitCode {
    let args = match parse_args(std::env::args_os().skip(1)) {
        Ok(Parsed::Run(args)) => args,
        Ok(Parsed::Done) => return ExitCode::SUCCESS,
        Err(usage) => {
            print_error(&format!("error: {}", usage.message));
            if usage.malformed {
                print_error(HELP.lines().next().unwrap_or_default());
            }
            return ExitCode::from(2);
        }
    };
    match run(*args) {
        Ok(()) => ExitCode::SUCCESS,
        Err(diagnostic) => {
            print_error(&diagnostic);
            ExitCode::FAILURE
        }
    }
}

/// Prints `text` on standard error. Nothing else can be told when that fails, so it doesn't panic.
fn print_error(text: &str) {
    let _ = writeln!(std::io::stderr(), "{text}");
}

/// `error`'s description without Rust's ` (os error N)`, as rapidprotoc words it.
fn io_reason(error: &std::io::Error) -> String {
    let text = error.to_string();
    match text.rfind(" (os error ") {
        Some(at) if text.ends_with(')') => text[..at].to_owned(),
        _ => text,
    }
}

/// Generates and writes the code; the diagnostic to print on failure.
fn run(args: Args) -> Result<(), String> {
    if let Some(reason) = rapidproto_build::fallback_reason() {
        print_error(&format!(
            "note: rapidproto-rust uses the slower wasm generator because the native one did \
             not build: {reason}"
        ));
    }
    let generated = args.config.generate(&args.entries).map_err(|e| e.message)?;
    for warning in &generated.warnings {
        print_error(warning);
    }
    match &args.out {
        Some(path) => std::fs::write(path, generated.code).map_err(|e| {
            format!(
                "error: cannot write '{}': {}",
                path.display(),
                io_reason(&e)
            )
        }),
        None => std::io::stdout()
            .write_all(generated.code.as_bytes())
            .map_err(|e| format!("error: cannot write to standard output: {}", io_reason(&e))),
    }
}

/// `arg` as a string, or the usage error for one that isn't UTF-8.
fn utf8(arg: OsString) -> Result<String, Usage> {
    arg.into_string()
        .map_err(|arg| Usage::malformed(format!("'{}' is not valid UTF-8", arg.to_string_lossy())))
}

fn parse_args(argv: impl Iterator<Item = OsString>) -> Result<Parsed, Usage> {
    let mut entries = Vec::new();
    let mut module_path = None;
    let mut includes = Vec::new();
    let mut profiles = Vec::new();
    let mut lines = Vec::new(); // directive, name
    let (mut unknown_present, mut stream, mut arena, mut serde) = (false, false, true, false);
    let mut out = None;
    // The last flag that took a .proto file as its value from the following argument, and the file.
    let mut proto_taken: Option<(String, String)> = None;
    let mut argv = argv;
    while let Some(arg) = argv.next() {
        let arg = utf8(arg)?;
        // Like the error lines, these don't panic on a closed or full stdout.
        if arg == "-h" || arg == "--help" {
            let _ = std::io::stdout().write_all(HELP.as_bytes());
            return Ok(Parsed::Done);
        }
        if arg == "--version" {
            let _ = writeln!(
                std::io::stdout(),
                "rapidproto-rust {}",
                env!("CARGO_PKG_VERSION")
            );
            return Ok(Parsed::Done);
        }
        if !arg.starts_with('-') {
            entries.push(PathBuf::from(arg));
            continue;
        }
        // `--flag=value`, `-o=<file>`, `-I<dir>` and `-I=<dir>` carry their value; protoc reads
        // `-I=` so too.
        let (name, inline) = match arg.split_once('=') {
            Some((name, value)) if name.starts_with("--") || name == "-o" => {
                (name.to_owned(), Some(value.to_owned()))
            }
            _ if arg.starts_with("-I") && arg.len() > 2 => {
                let value = &arg[2..];
                (
                    "-I".to_owned(),
                    Some(value.strip_prefix('=').unwrap_or(value).to_owned()),
                )
            }
            _ => (arg.clone(), None),
        };
        if BOOL_FLAGS.contains(&name.as_str()) || name == "--help" || name == "--version" {
            if inline.is_some() {
                return Err(Usage::malformed(format!("'{name}' takes no value")));
            }
            match name.as_str() {
                "--unknown-present" => unknown_present = true,
                "--stream" => stream = true,
                "--no-arena" => arena = false,
                "--serde" => serde = true,
                _ => unreachable!("--help and --version without a value are answered above"),
            }
            continue;
        }
        if !VALUE_FLAGS.contains(&name.as_str()) {
            return Err(Usage::malformed(format!("unknown flag '{name}'")));
        }
        let value = match inline {
            Some(value) => value,
            None => {
                let value = utf8(argv.next().unwrap_or_default())?;
                if value.len() > ".proto".len() && value.ends_with(".proto") {
                    proto_taken = Some((name.clone(), value.clone()));
                }
                value
            }
        };
        if value.is_empty() {
            return Err(Usage::malformed(format!("'{name}' needs a value")));
        }
        match name.as_str() {
            "--module-path" => module_path = Some(value),
            "-I" => includes.push(value),
            "-o" | "--out" => out = Some(PathBuf::from(value)),
            "--field-modes" => profiles.push(value),
            "--drop" => lines.push(("--drop", value)),
            "--raw" => lines.push(("--raw", value)),
            _ => lines.push(("--unknown", value)),
        }
    }
    if entries.is_empty() {
        let mut message = "no .proto file given".to_owned();
        if let Some((flag, file)) = proto_taken {
            message += &format!("\nnote: '{file}' was taken as the value of '{flag}'");
        }
        return Err(Usage::malformed(message));
    }
    let module_path = module_path.ok_or_else(|| Usage::malformed("'--module-path' is required"))?;
    if !arena && !stream {
        return Err(Usage::conflict(
            "'--no-arena' without '--stream' leaves nothing to generate",
        ));
    }
    // The flag rapidprotoc would name: a profile file, then a drop or raw entry, then the others.
    let profile_flag = if !profiles.is_empty() {
        Some("--field-modes")
    } else if let Some((flag, _)) = lines.iter().find(|(flag, _)| *flag != "--unknown") {
        Some(*flag)
    } else if !lines.is_empty() {
        Some("--unknown")
    } else {
        unknown_present.then_some("--unknown-present")
    };
    if let (false, Some(flag)) = (arena, profile_flag) {
        return Err(Usage::conflict(format!(
            "'{flag}' applies only to the arena decoder\nnote: leave out --no-arena to generate it \
             next to the streaming decoder"
        )));
    }
    let mut config = Config::new(module_path)
        .unknown_present(unknown_present)
        .stream(stream)
        .arena(arena)
        .serde(serde);
    for dir in includes {
        config = config.include(dir);
    }
    for path in profiles {
        config = config.field_modes_file(path);
    }
    for (flag, name) in lines {
        config = match flag {
            "--drop" => config.drop(name),
            "--raw" => config.raw(name),
            _ => config.unknown_fields(name),
        };
    }
    Ok(Parsed::Run(Box::new(Args {
        entries,
        config,
        out,
    })))
}
