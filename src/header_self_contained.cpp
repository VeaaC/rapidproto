// Includes every public header, so clang-tidy lints them all under the strict root .clang-tidy
// rather than the relaxed tests/ config. check.sh fails if a header is missing here. That each
// header compiles on its own is checked by CMake's rapidproto_header_alone target, one
// translation unit per header.

#include "rapidproto/arena_runtime.hpp"              // IWYU pragma: keep
#include "rapidproto/arenagen/generator.hpp"         // IWYU pragma: keep
#include "rapidproto/arenagen/layout.hpp"            // IWYU pragma: keep
#include "rapidproto/arenagen/modes.hpp"             // IWYU pragma: keep
#include "rapidproto/arenagen/runtime_embedded.hpp"  // IWYU pragma: keep
#include "rapidproto/ast.hpp"                        // IWYU pragma: keep
#include "rapidproto/cli/driver.hpp"                 // IWYU pragma: keep
#include "rapidproto/codegen/emit.hpp"               // IWYU pragma: keep
#include "rapidproto/codegen/naming.hpp"             // IWYU pragma: keep
#include "rapidproto/codegen/printer.hpp"            // IWYU pragma: keep
#include "rapidproto/codegen/runtime_embedded.hpp"   // IWYU pragma: keep
#include "rapidproto/codegen/wire.hpp"               // IWYU pragma: keep
#include "rapidproto/combinators.hpp"                // IWYU pragma: keep
#include "rapidproto/dump_runtime.hpp"               // IWYU pragma: keep
#include "rapidproto/dumpgen/generator.hpp"          // IWYU pragma: keep
#include "rapidproto/dumpgen/runtime_embedded.hpp"   // IWYU pragma: keep
#include "rapidproto/features.hpp"                   // IWYU pragma: keep
#include "rapidproto/interpret.hpp"                  // IWYU pragma: keep
#include "rapidproto/lexer.hpp"                      // IWYU pragma: keep
#include "rapidproto/parser.hpp"                     // IWYU pragma: keep
#include "rapidproto/range.hpp"                      // IWYU pragma: keep
#include "rapidproto/resolve.hpp"                    // IWYU pragma: keep
#include "rapidproto/resolver.hpp"                   // IWYU pragma: keep
#include "rapidproto/result.hpp"                     // IWYU pragma: keep
#include "rapidproto/runtime.hpp"                    // IWYU pragma: keep
#include "rapidproto/rustgen/frame.hpp"              // IWYU pragma: keep
#include "rapidproto/rustgen/generator.hpp"          // IWYU pragma: keep
#include "rapidproto/rustgen/names.hpp"              // IWYU pragma: keep
#include "rapidproto/rustgen/pipeline.hpp"           // IWYU pragma: keep
#include "rapidproto/scalar.hpp"                     // IWYU pragma: keep
#include "rapidproto/source.hpp"                     // IWYU pragma: keep
#include "rapidproto/source_id.hpp"                  // IWYU pragma: keep
#include "rapidproto/streamgen/generator.hpp"        // IWYU pragma: keep
#include "rapidproto/wellknown.hpp"                  // IWYU pragma: keep
