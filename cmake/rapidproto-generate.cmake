# rapidproto_generate(), which turns .proto schemas into a header-only target you link. The usage
# comment is above the function, and docs/integration.md#cmake-integration has the full guide.
#
# The helper runs rapidproto::rapidprotoc: the in-tree ALIAS when RapidProto's sources are part of
# the build (this file included from CMakeLists.txt), or the imported target when
# find_package(rapidproto) included the installed copy. An imported generator already exists at
# configure time, and the helper asks it which files a run writes (--list-outputs). The in-tree one
# isn't asked; the helper declares a smaller set for it (see the two OUTPUT modes below). A cross
# build needs the imported generator (_rapidproto_require_host_tool). With the runtime copied beside
# the headers on every run, the output directory is all a target needs on its include path.

include_guard(GLOBAL)

# Fallback mode only: the path the CLI writes for the entry `proto_abs` with suffix `ext`, for the
# custom command to declare. It follows the CLI's rule for entries (canonical_entry_name in
# resolver.cpp, header_path in driver.hpp): the entry's path relative to the first import dir that
# contains it, as given and then with links resolved, else its file name, with `.proto` replaced by
# `ext`, under `out_dir`.
# `import_dirs_abs` holds the absolute import dirs in -I order.
function(_rapidproto_output_header out_var proto_abs ext out_dir import_dirs_abs)
  # The paths as given first, as canonical_entry_name tries them: file(RELATIVE_PATH) is lexical,
  # so an entry under a symlinked directory keeps the link's name. CMake has already collapsed any
  # `..` in the absolute paths it passes the CLI, so the CLI sees what the helper sees.
  set(_rel "")
  foreach(_dir IN LISTS import_dirs_abs)
    file(RELATIVE_PATH _candidate "${_dir}" "${proto_abs}")
    # A `..` component leaves the dir; a name like `..x` doesn't.
    if(NOT _candidate STREQUAL "" AND NOT _candidate MATCHES "^\\.\\.(/|$)"
       AND NOT IS_ABSOLUTE "${_candidate}")
      set(_rel "${_candidate}")
      break()
    endif()
  endforeach()
  # Then, as the CLI's weakly_canonical() fallback does, with symlinks resolved (REALPATH). Without
  # it, an import dir reached through a link that the entry isn't spelled under would make the
  # helper declare a header the CLI never writes, and the command would rerun on every build.
  #
  # Like weakly_canonical, resolve the longest existing prefix and re-attach the rest. REALPATH
  # leaves the whole path unresolved when its last component is missing, and an entry another rule
  # generates can be missing several directories deep, while the CLI resolves it at build time when
  # it exists. A build tree under macOS's /var, a link to /private/var, runs into this routinely.
  set(_probe "${proto_abs}")
  set(_missing_tail "")
  while(NOT EXISTS "${_probe}")
    get_filename_component(_parent "${_probe}" DIRECTORY)
    if(_parent STREQUAL "${_probe}")
      break()  # walked up to the root without finding anything that exists
    endif()
    get_filename_component(_missing_name "${_probe}" NAME)
    if(_missing_tail STREQUAL "")
      set(_missing_tail "${_missing_name}")
    else()
      set(_missing_tail "${_missing_name}/${_missing_tail}")
    endif()
    set(_probe "${_parent}")
  endwhile()
  get_filename_component(_probe_real "${_probe}" REALPATH)
  if(_missing_tail STREQUAL "")
    set(_proto_real "${_probe_real}")
  else()
    set(_proto_real "${_probe_real}/${_missing_tail}")
  endif()
  foreach(_dir IN LISTS import_dirs_abs)
    if(NOT _rel STREQUAL "")
      break()
    endif()
    get_filename_component(_dir_real "${_dir}" REALPATH)
    file(RELATIVE_PATH _candidate "${_dir_real}" "${_proto_real}")
    if(NOT _candidate MATCHES "^\\.\\.(/|$)")  # _proto_real lies under _dir_real
      set(_rel "${_candidate}")
      break()
    endif()
  endforeach()
  # Under no import dir the CLI names the header after the entry as given, without following links:
  # for `alias.proto`, a link to `../real/aaa.proto`, it writes alias.rp.hpp, not aaa.rp.hpp.
  if(_rel STREQUAL "")
    get_filename_component(_rel "${proto_abs}" NAME)
  endif()
  string(REGEX REPLACE "\\.proto$" "" _rel "${_rel}")
  set(${out_var} "${out_dir}/${_rel}${ext}" PARENT_SCOPE)
endfunction()

# The generator's binary, when it exists at configure time. An imported target (from find_package)
# must have one, at IMPORTED_LOCATION or a per-configuration location. If none exists on disk the
# install is broken, and that's an error rather than a quiet switch to the fallback mode. Empty for
# the in-tree target, whose binary may not exist at configure time.
function(_rapidproto_tool_location out_var tool target)
  set(_resolved "${tool}")
  get_target_property(_alias "${tool}" ALIASED_TARGET)
  if(_alias)
    set(_resolved "${_alias}")
  endif()
  get_target_property(_imported "${_resolved}" IMPORTED)
  if(NOT _imported)
    set(${out_var} "" PARENT_SCOPE)
    return()
  endif()
  set(_locations "")
  get_target_property(_loc "${_resolved}" IMPORTED_LOCATION)
  if(_loc)
    list(APPEND _locations "${_loc}")
  endif()
  get_target_property(_configs "${_resolved}" IMPORTED_CONFIGURATIONS)
  if(_configs)
    foreach(_cfg IN LISTS _configs)
      get_target_property(_loc "${_resolved}" IMPORTED_LOCATION_${_cfg})
      if(_loc)
        list(APPEND _locations "${_loc}")
      endif()
    endforeach()
  endif()
  foreach(_loc IN LISTS _locations)
    if(EXISTS "${_loc}")
      set(${out_var} "${_loc}" PARENT_SCOPE)
      return()
    endif()
  endforeach()
  if(NOT _locations)
    message(FATAL_ERROR
      "rapidproto_generate(${target}): the RapidProto install is broken; ${tool} has no "
      "IMPORTED_LOCATION")
  endif()
  list(REMOVE_DUPLICATES _locations)
  string(REPLACE ";" "\n" _missing "${_locations}")
  _rapidproto_indent(_missing "${_missing}")
  message(FATAL_ERROR
    "rapidproto_generate(${target}): the RapidProto install is broken or was moved; rapidprotoc "
    "isn't at\n${_missing}")
endfunction()

# `text` with each line indented, for the end of a message. CMake prints an indented line as it is,
# and rewraps the others, which splits a path at a space or a diagnostic's location from its
# `error:`.
function(_rapidproto_indent out_var text)
  string(STRIP "${text}" text)
  string(REPLACE "\n" "\n  " text "${text}")
  set(${out_var} "  ${text}" PARENT_SCOPE)
endfunction()

# Stops the configure if a configure-time run of the generator `bin` failed, showing what it printed
# on stderr. `rc` and `err` are that execute_process's RESULT_VARIABLE and ERROR_VARIABLE.
function(_rapidproto_check_run target bin rc err)
  if(rc EQUAL 0)
    return()
  endif()
  string(STRIP "${err}" err)
  if(NOT rc MATCHES "^[0-9]+$")
    # A child that couldn't launch, or that crashed, has a reason instead of an exit status.
    set(err "${bin}: ${rc}\n${err}")
  elseif(err STREQUAL "")
    set(err "${bin} exited with status ${rc}")
  endif()
  _rapidproto_indent(err "${err}")
  message(FATAL_ERROR "rapidproto_generate(${target}): rapidprotoc failed\n${err}")
endfunction()

# Fails unless `tool` is an imported target, from find_package. In a cross build the in-tree
# generator is built for the target and can't run on the build machine.
function(_rapidproto_require_host_tool tool target)
  set(_resolved "${tool}")
  get_target_property(_alias "${tool}" ALIASED_TARGET)
  if(_alias)
    set(_resolved "${_alias}")
  endif()
  get_target_property(_imported "${_resolved}" IMPORTED)
  if(NOT _imported)
    message(FATAL_ERROR
      "rapidproto_generate(${target}): ${tool} is built for the target platform, so it can't run "
      "in this cross build; install RapidProto for the build machine and use "
      "find_package(rapidproto) instead of building it here")
  endif()
endfunction()

# rapidproto_generate(<target>
#   PROTOS <file.proto>...         # the entries, generated in one run with their imports
#   [GENERATOR arena|stream|both]  # the decoders to write (default: arena)
#   [DUMP]                         # also write <stem>.rp.dump.hpp, the debug dumper
#   [IMPORT_DIRS <dir>...]         # look for imported schemas in these directories, in order
#   [NAMESPACE_PREFIX <ns>]        # set the root namespace (default: rp)
#   [OUT_DIR <dir>]                # write the generated files under <dir>
#   [NO_WELLKNOWN]                 # don't fall back on the bundled well-known types
#   [FIELD_MODES <file>...]        # read a decode profile from each file; see docs/profiles.md
#   [DROP <name>...]               # drop a field, or every field of type <name>
#   [RAW <name>...]                # keep a sub-message field raw, or every field of type <name>
#   [UNKNOWN <message>...]         # add has_unknown_fields() to these messages
#   [UNKNOWN_PRESENT])             # add has_unknown_fields() to every message
#
# OUT_DIR defaults to ${CMAKE_CURRENT_BINARY_DIR}/rapidproto/<target>. DUMP, FIELD_MODES, DROP, RAW,
# UNKNOWN and UNKNOWN_PRESENT need the arena decoder.
#
# Creates the interface library <target>. Linking it, as in
# `target_link_libraries(app PRIVATE <target>)`, generates the headers before `app` compiles, puts
# OUT_DIR on its include path so `#include "<stem>.rp.hpp"` resolves, and requires C++17. Build
# <target>_generate to generate the headers alone. docs/integration.md#cmake-integration has the
# details.
#
# With GENERATOR both, one source file can include both headers, as examples/consumer does to
# decode the same bytes both ways. With the default root namespace the arena decoder's types are in
# `rp::arena::pkg`, the streaming decoder's in `rp::stream::pkg`, and both use the enums in
# `<stem>.rp.common.hpp`.
function(rapidproto_generate target)
  set(_options UNKNOWN_PRESENT NO_WELLKNOWN DUMP)
  set(_one OUT_DIR GENERATOR NAMESPACE_PREFIX)
  set(_multi PROTOS IMPORT_DIRS FIELD_MODES DROP RAW UNKNOWN)
  cmake_parse_arguments(RPG "${_options}" "${_one}" "${_multi}" ${ARGN})

  # A one-value keyword with an empty value is an error. cmake_parse_arguments leaves the variable
  # unset then, as if the keyword were missing, and `OUT_DIR ""` or `GENERATOR ${UNSET_VAR}` would
  # otherwise quietly get the default.
  foreach(_kw NAMESPACE_PREFIX GENERATOR OUT_DIR)
    if("${_kw}" IN_LIST RPG_KEYWORDS_MISSING_VALUES)
      message(FATAL_ERROR "rapidproto_generate(${target}): ${_kw} needs a value")
    endif()
  endforeach()

  # The value checks below use DEFINED, which asks whether a value was given. A truth test would
  # take `OUT_DIR N`, `NAMESPACE_PREFIX N` or a stray `N` as left out, since CMake reads `N`, `OFF`,
  # `0` and its other false words as false. PROTOS keeps a truth test, which refuses `PROTOS N` or a
  # `-NOTFOUND` value as missing at configure time.
  if(DEFINED RPG_UNPARSED_ARGUMENTS)
    message(FATAL_ERROR "rapidproto_generate(${target}): unexpected arguments: ${RPG_UNPARSED_ARGUMENTS}")
  endif()
  if(NOT RPG_PROTOS)
    message(FATAL_ERROR "rapidproto_generate(${target}): PROTOS is required")
  endif()
  if(NOT DEFINED RPG_GENERATOR)
    set(RPG_GENERATOR "arena")  # rapidprotoc's default as well
  endif()

  set(_jobs "")
  if(RPG_GENERATOR STREQUAL "stream" OR RPG_GENERATOR STREQUAL "both")
    list(APPEND _jobs "stream")
  endif()
  if(RPG_GENERATOR STREQUAL "arena" OR RPG_GENERATOR STREQUAL "both")
    list(APPEND _jobs "arena")
  endif()
  if(NOT _jobs)
    message(FATAL_ERROR
      "rapidproto_generate(${target}): GENERATOR must be stream, arena, or both (got '${RPG_GENERATOR}')")
  endif()

  if(NOT DEFINED RPG_OUT_DIR)
    set(RPG_OUT_DIR "${CMAKE_CURRENT_BINARY_DIR}/rapidproto/${target}")
  endif()
  # A relative OUT_DIR resolves against the source directory, a known bug that docs/integration.md
  # warns about.
  get_filename_component(RPG_OUT_DIR "${RPG_OUT_DIR}" ABSOLUTE)

  set(_common "")
  set(_import_dirs_abs "")
  foreach(_dir IN LISTS RPG_IMPORT_DIRS)
    get_filename_component(_dir_abs "${_dir}" ABSOLUTE)
    list(APPEND _import_dirs_abs "${_dir_abs}")
    list(APPEND _common "-I${_dir_abs}")
  endforeach()
  if(DEFINED RPG_NAMESPACE_PREFIX)
    list(APPEND _common "--namespace-prefix" "${RPG_NAMESPACE_PREFIX}")
  endif()
  if(RPG_NO_WELLKNOWN)
    list(APPEND _common "--no-wellknown")
  endif()

  # The depfile reruns generation when an imported schema changes. Ninja supports DEPFILE on every
  # CMake this file accepts; Makefiles need 3.20, and Xcode or Visual Studio 3.21. Without it
  # generation still works, but an edit to an import doesn't rerun it.
  set(_rpg_depfile TRUE)
  if(NOT CMAKE_GENERATOR MATCHES "Ninja")
    set(_rpg_depfile_cmake 3.20)
    if(CMAKE_GENERATOR MATCHES "Xcode|Visual Studio")
      set(_rpg_depfile_cmake 3.21)
    endif()
    if(CMAKE_VERSION VERSION_LESS _rpg_depfile_cmake)
      set(_rpg_depfile FALSE)
    endif()
  endif()
  if(NOT _rpg_depfile AND NOT DEFINED _RAPIDPROTO_DEPFILE_WARNED)
    message(WARNING
      "rapidproto_generate(): with ${CMAKE_GENERATOR}, CMake ${CMAKE_VERSION} doesn't regenerate "
      "the headers when an imported schema changes; touch a .proto listed in PROTOS after editing "
      "one, or use CMake ${_rpg_depfile_cmake} or later")
    set(_RAPIDPROTO_DEPFILE_WARNED TRUE CACHE INTERNAL "rapidproto depfile-unsupported warning shown")
  endif()

  # Under CMP0116 (CMake 3.20 and later) Ninja reads depfile paths relative to
  # CMAKE_CURRENT_BINARY_DIR, as the Makefile generators do; setting the policy also silences its
  # warning. Older CMake has no such policy, and Ninja reads the paths relative to the top build
  # directory. The CLI writes them relative to its working directory, which is whichever of the two
  # applies.
  if(POLICY CMP0116)
    cmake_policy(SET CMP0116 NEW)
    set(_rpg_workdir "${CMAKE_CURRENT_BINARY_DIR}")
  else()
    set(_rpg_workdir "${CMAKE_BINARY_DIR}")
  endif()

  # One run writes every selected decoder and the common header per file, declared together by one
  # custom command with one depfile. The flags and, in the fallback below, the declared headers
  # follow the selected decoders, arena before stream, the order the CLI writes them in.
  set(_model_flags "")
  set(_modes_files_abs "")
  if("arena" IN_LIST _jobs)
    list(APPEND _model_flags "--arena")
    if(RPG_UNKNOWN_PRESENT)
      list(APPEND _model_flags "--unknown-present")
    endif()
    foreach(_modes IN LISTS RPG_FIELD_MODES)
      get_filename_component(_modes_abs "${_modes}" ABSOLUTE)
      list(APPEND _modes_files_abs "${_modes_abs}")
      list(APPEND _model_flags "--field-modes=${_modes_abs}")
    endforeach()
    foreach(_name IN LISTS RPG_DROP)
      list(APPEND _model_flags "--drop=${_name}")
    endforeach()
    foreach(_name IN LISTS RPG_RAW)
      list(APPEND _model_flags "--raw=${_name}")
    endforeach()
    foreach(_name IN LISTS RPG_UNKNOWN)
      list(APPEND _model_flags "--unknown=${_name}")
    endforeach()
  elseif(DEFINED RPG_FIELD_MODES OR DEFINED RPG_DROP OR DEFINED RPG_RAW OR DEFINED RPG_UNKNOWN
         OR RPG_UNKNOWN_PRESENT)
    message(FATAL_ERROR
      "rapidproto_generate(${target}): FIELD_MODES/DROP/RAW/UNKNOWN/UNKNOWN_PRESENT shape the arena "
      "decoder; use GENERATOR arena or both (got '${RPG_GENERATOR}')")
  endif()
  if("stream" IN_LIST _jobs)
    list(APPEND _model_flags "--stream")
  endif()
  # The debug dumper (<stem>.rp.dump.hpp) needs the arena header, whose accessors it reads.
  if(RPG_DUMP)
    if(NOT "arena" IN_LIST _jobs)
      message(FATAL_ERROR
        "rapidproto_generate(${target}): DUMP emits a dumper over the arena decoder; use GENERATOR "
        "arena or both (got '${RPG_GENERATOR}')")
    endif()
    list(APPEND _model_flags "--dump")
  endif()

  set(_cli rapidproto::rapidprotoc)
  if(NOT TARGET ${_cli})
    # Checked before anything reads the target's properties. CMake's own error for a missing target
    # doesn't say what to do.
    message(FATAL_ERROR
      "rapidproto_generate(${target}): there is no ${_cli} target; call find_package(rapidproto) "
      "first, or add RapidProto's sources with add_subdirectory() or FetchContent")
  endif()
  if(CMAKE_CROSSCOMPILING)
    _rapidproto_require_host_tool(${_cli} ${target})
  endif()

  # CMake lists can't carry a path containing `;`, and an unbalanced `[` or `]` in a path merges the
  # list items after it. The helper doesn't support such paths, though the CLI does.
  set(_protos_abs "")
  foreach(_proto IN LISTS RPG_PROTOS)
    get_filename_component(_proto_abs "${_proto}" ABSOLUTE)
    list(APPEND _protos_abs "${_proto_abs}")
  endforeach()

  # The OUTPUT list comes from one of two modes. A generator that exists at configure time is asked
  # for it (query mode); the in-tree one, or any run with an entry missing at configure time, gets a
  # smaller list the helper works out itself (fallback mode).
  set(_outputs "")
  _rapidproto_tool_location(_cli_bin ${_cli} ${target})
  # The generator can't be asked about an entry that doesn't exist at configure time, such as one
  # another build rule generates. A misspelled entry looks the same: it passes configure, and the
  # build tool then fails on the missing file.
  if(_cli_bin)
    foreach(_proto_abs IN LISTS _protos_abs)
      if(NOT EXISTS "${_proto_abs}")
        set(_cli_bin "")
        break()
      endif()
    endforeach()
  endif()
  if(_cli_bin)
    # Query mode. --list-outputs resolves the schemas as a run would and prints every path the run
    # writes: the imported schemas' headers, the well-known types the schemas import and the runtime
    # copies included. A schema error fails the configure with the CLI's diagnostic. --list-inputs
    # prints the schema files the run reads. They become configure dependencies, and an added or
    # removed import re-runs the queries.
    #
    # The queries pass the generation command's flags except --depfile, --out-dir included, so a
    # refusal names the real directory.
    execute_process(
      COMMAND "${_cli_bin}" ${_common} ${_model_flags} --out-dir "${RPG_OUT_DIR}"
              --list-outputs ${_protos_abs}
      OUTPUT_VARIABLE _listed ERROR_VARIABLE _list_err RESULT_VARIABLE _list_rc)
    _rapidproto_check_run(${target} "${_cli_bin}" "${_list_rc}" "${_list_err}")
    string(REPLACE "\n" ";" _listed "${_listed}")
    foreach(_rel IN LISTS _listed)
      if(NOT _rel STREQUAL "")
        list(APPEND _outputs "${RPG_OUT_DIR}/${_rel}")
      endif()
    endforeach()
    execute_process(
      COMMAND "${_cli_bin}" ${_common} ${_model_flags} --out-dir "${RPG_OUT_DIR}"
              --list-inputs ${_protos_abs}
      OUTPUT_VARIABLE _inputs ERROR_VARIABLE _in_err RESULT_VARIABLE _in_rc)
    _rapidproto_check_run(${target} "${_cli_bin}" "${_in_rc}" "${_in_err}")
    string(REPLACE "\n" ";" _inputs "${_inputs}")
    # The binary is a configure input too, because an installed RapidProto upgraded in place may
    # write another set of files.
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${_inputs} "${_cli_bin}")
  else()
    # Fallback mode: the entries' headers and common headers, and the runtime copies. An imported
    # schema's headers are written but not declared. A deleted one comes back at the next run, which
    # touching an entry forces. Declaring them would mean repeating the resolver's naming rules in
    # CMake.
    foreach(_proto_abs IN LISTS _protos_abs)
      if("arena" IN_LIST _jobs)
        _rapidproto_output_header(_h "${_proto_abs}" ".rp.hpp" "${RPG_OUT_DIR}" "${_import_dirs_abs}")
        list(APPEND _outputs "${_h}")
      endif()
      if("stream" IN_LIST _jobs)
        _rapidproto_output_header(_h "${_proto_abs}" ".rp.stream.hpp" "${RPG_OUT_DIR}" "${_import_dirs_abs}")
        list(APPEND _outputs "${_h}")
      endif()
      if(RPG_DUMP)
        _rapidproto_output_header(_h "${_proto_abs}" ".rp.dump.hpp" "${RPG_OUT_DIR}" "${_import_dirs_abs}")
        list(APPEND _outputs "${_h}")
      endif()
      # The common header is declared too: every run produces it, whichever decoders are selected,
      # so a deleted one comes back.
      _rapidproto_output_header(_h "${_proto_abs}" ".rp.common.hpp" "${RPG_OUT_DIR}" "${_import_dirs_abs}")
      list(APPEND _outputs "${_h}")
    endforeach()
    # The runtime copies, at fixed paths.
    list(APPEND _outputs "${RPG_OUT_DIR}/rapidproto/runtime.hpp")
    if("arena" IN_LIST _jobs)
      list(APPEND _outputs "${RPG_OUT_DIR}/rapidproto/arena_runtime.hpp")
    endif()
    if(RPG_DUMP)
      list(APPEND _outputs "${RPG_OUT_DIR}/rapidproto/dump_runtime.hpp")
    endif()
  endif()
  # No two rapidproto_generate() calls may declare one path. CMake checks only a custom command's
  # first output for conflicts, and two targets that share an OUT_DIR share at least
  # rapidproto/runtime.hpp: Ninja then fails at build time ("multiple rules generate"), and Make
  # quietly uses whichever target builds last. Each declared path records its target for the error.
  foreach(_out IN LISTS _outputs)
    get_property(_owner GLOBAL PROPERTY "_rapidproto_output:${_out}")
    if("${_owner}" STREQUAL "${target}")
      # With the default OUT_DIR, which comes from the target name, a repeated name lands here.
      message(FATAL_ERROR
        "rapidproto_generate(${target}): an earlier call made this target; give each call its "
        "own target name")
    elseif(NOT "${_owner}" STREQUAL "")
      _rapidproto_indent(_file "${_out}")
      message(FATAL_ERROR
        "rapidproto_generate(${target}): rapidproto_generate(${_owner}) writes the same file; "
        "give the two targets OUT_DIRs that don't overlap\n${_file}")
    endif()
  endforeach()
  foreach(_out IN LISTS _outputs)
    set_property(GLOBAL PROPERTY "_rapidproto_output:${_out}" "${target}")
  endforeach()

  # The depfile is named after the first declared output, in both modes the first entry's first
  # decoder header. The CLI keeps that header first (plan_outputs in rapidproto/cli/driver.hpp) and
  # rewrites it on every run. It is then the depfile's first target, as Ninja requires, and its
  # mtime always advances, as Make needs. The CLI lists every entry's decoder header as a depfile
  # target, each with the import edges.
  list(GET _outputs 0 _anchor)
  set(_depfile_cli "")
  set(_depfile_cmd "")
  if(_rpg_depfile)
    set(_depfile_cli --depfile "${_anchor}.d")
    set(_depfile_cmd DEPFILE "${_anchor}.d")
  endif()
  # The headers must regenerate when the generator's binary changes, not just build after it. A
  # target name in DEPENDS gives the ordering, but through an ALIAS the dependency on the file has
  # been seen missing. The command depends on the dealiased target and on its file.
  set(_cli_dep "${_cli}")
  get_target_property(_cli_dealiased "${_cli}" ALIASED_TARGET)
  if(_cli_dealiased)
    set(_cli_dep "${_cli_dealiased}")
  endif()
  # One rapidprotoc run for the whole target: shared imports are read once, and a FIELD_MODES
  # profile resolves against all of the target's schemas and can cover several. An edit to any of
  # them regenerates the whole target.
  #
  # The command runs from the depfile's base directory (_rpg_workdir), where the relative targets
  # the CLI writes into the depfile match the build tool's names for the outputs. Its arguments are
  # all absolute, and nothing else depends on the working directory.
  add_custom_command(
    OUTPUT ${_outputs}
    COMMAND ${_cli} ${_common} ${_model_flags} --out-dir "${RPG_OUT_DIR}" ${_depfile_cli} ${_protos_abs}
    ${_depfile_cmd}
    DEPENDS ${_protos_abs} ${_modes_files_abs} ${_cli_dep} "$<TARGET_FILE:${_cli_dep}>"
    WORKING_DIRECTORY "${_rpg_workdir}"
    COMMENT "rapidproto: ${target}"
    VERBATIM)

  # <target>_generate builds the headers. The interface library depends on it, and linking the
  # library generates them. The library also carries OUT_DIR as an include directory and cxx_std_17,
  # because the headers need C++17 and a compiler's default standard may be older.
  add_custom_target(${target}_generate DEPENDS ${_outputs})
  add_library(${target} INTERFACE)
  add_dependencies(${target} ${target}_generate)
  target_include_directories(${target} INTERFACE "${RPG_OUT_DIR}")
  target_compile_features(${target} INTERFACE cxx_std_17)
endfunction()
