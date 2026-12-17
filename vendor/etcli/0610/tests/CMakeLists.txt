# tests/ — Catch2 suites.
#
# One binary rather than one-per-suite, because allocation_guard.cpp's
# operator new/delete overrides must be linked into the same binary as every
# suite that arms them (cmake/module.cmake's etcli_test()). parser_robustness
# arms that same guard over its adversarial inputs, which is the reason the
# flag has external linkage rather than being file-local.
#
# module_tests.cpp from argpcli is deliberately NOT ported: it asserted the
# module exposed a `version` string constant, which etcli replaces with a
# consteval version() in :version — version.t.cpp covers it, and covers the
# shape rather than the literal.
#

etcli_test(unit
  SOURCES
    allocation_guard.cpp
    version.t.cpp
    introspect.t.cpp
    derive.t.cpp
    render.t.cpp
    foreign_renderer.t.cpp
    name_path.t.cpp
    declaration.t.cpp
    input.t.cpp
    command_selection.t.cpp
    option_grammar.t.cpp
    positional_inherited.t.cpp
    parse_errors.t.cpp
    parse_state.t.cpp
    parser_robustness.t.cpp
    conversion.t.cpp
    option_action.t.cpp
    boolean_count.t.cpp
    required_constraints.t.cpp
    typed_result.t.cpp
    results.t.cpp
    parse_placement.t.cpp
    run.t.cpp
    command_lifecycle.t.cpp
    environment.t.cpp
    run_policy.t.cpp
    validators.t.cpp
    generate_golden.t.cpp
    generate.t.cpp
    complete.t.cpp)

# The directory of the golden files (etcli-zig's output) the generators are compared with.
target_compile_definitions(etcli_unit_tests PRIVATE ETCLI_GOLDEN_DIR="${CMAKE_CURRENT_SOURCE_DIR}/golden")

# --- installed-package consumer gate (docs/roadmap.md M2) -------------------
#
# The path that rots silently: nothing in a normal build exercises
# find_package(etcli) against a real install, so a broken export set or
# module FILE_SET would go unnoticed until a consumer hit it. Forwards this
# configure's already-resolved toolchain values rather than restating the
# pinned-LLVM flags a second time.
add_test(NAME consumer_check
  COMMAND "${CMAKE_COMMAND}"
    "-DSOURCE_DIR=${CMAKE_SOURCE_DIR}"
    "-DBUILD_DIR=${CMAKE_BINARY_DIR}"
    "-DWORK_DIR=${CMAKE_BINARY_DIR}/consumer-check"
    "-DCXX_COMPILER=${CMAKE_CXX_COMPILER}"
    "-DTOOLCHAIN_CXX_FLAGS=${CMAKE_CXX_FLAGS}"
    "-DTOOLCHAIN_LINKER_FLAGS=${CMAKE_EXE_LINKER_FLAGS}"
    "-DTOOLCHAIN_STDLIB_MODULES_JSON=${CMAKE_CXX_STDLIB_MODULES_JSON}"
    -P "${CMAKE_SOURCE_DIR}/scripts/test-consumer.cmake")
# Shares the build-tree lock with the compile-fail lane: this test installs
# from the same build directory those tests build into.
set_tests_properties(consumer_check PROPERTIES
  LABELS "consumer" TIMEOUT 600 RESOURCE_LOCK "etcli_build_tree")


# --- compile-fail lane -----------------------------------------------------
#
# Fixtures under compile_fail/ must NOT compile. Each is an OBJECT library kept
# out of the default build (EXCLUDE_FROM_ALL) and driven by a ctest that builds
# it, requires the build to fail, and requires the diagnostic to contain a
# rule-specific marker — see scripts/test-compile-fail.cmake for why the marker
# match is the part that matters.
#
# These fixtures are excluded from `make lint`: clang-format and clang-tidy
# would both be reporting on code that is supposed to be ill-formed, and
# clang-tidy would surface every deliberate static_assert as a finding.
function(etcli_compile_fail name source marker)
  set(_target "etcli_compile_fail_${name}")
  add_library(${_target} OBJECT EXCLUDE_FROM_ALL "${source}")
  set_target_properties(${_target} PROPERTIES
    CXX_STANDARD 26
    CXX_STANDARD_REQUIRED ON
    CXX_MODULE_STD ON)
  target_link_libraries(${_target} PRIVATE etcli::etcli etcli::run etcli::generate)
  add_test(NAME "compile_fail.${name}"
    COMMAND "${CMAKE_COMMAND}"
      "-DBINARY_DIR=${CMAKE_BINARY_DIR}"
      "-DTARGET=${_target}"
      "-DMARKER=${marker}"
      -P "${CMAKE_SOURCE_DIR}/scripts/test-compile-fail.cmake")
  # RESOURCE_LOCK because this test drives the build system: two ninja
  # processes in one build tree under `ctest -j` would race, and the failure
  # would look like a flaky compile-fail case rather than what it is.
  set_tests_properties("compile_fail.${name}" PROPERTIES
    LABELS "compile-fail" TIMEOUT 300 RESOURCE_LOCK "etcli_build_tree")
endfunction()

set(_cf "${CMAKE_CURRENT_SOURCE_DIR}/compile_fail")

# The harness proving itself: a bare `static_assert(false)`. If this stops
# failing, every other case below is meaningless, so it is worth one test.
etcli_compile_fail(sentinel "${_cf}/sentinel.cpp" "etcli compile-fail sentinel")

# Name grammar and fixed_string capacity.
etcli_compile_fail(name_grammar "${_cf}/name_grammar.cpp" "etcli name-path: malformed command name")
etcli_compile_fail(name_capacity "${_cf}/name_capacity.cpp" "etcli name-path: name exceeds fixed_string capacity")

# Declaration capacities — the bounds that make the allocation-free promise
# possible, and which must be hard errors rather than truncation.
etcli_compile_fail(option_overflow "${_cf}/declaration_option_overflow.cpp" "etcli declaration: too many options")
etcli_compile_fail(text_overflow "${_cf}/declaration_text_overflow.cpp" "etcli declaration: text exceeds max_text")
etcli_compile_fail(name_overflow "${_cf}/declaration_name_overflow.cpp" "etcli declaration: name exceeds max_name")
etcli_compile_fail(node_overflow "${_cf}/declaration_node_overflow.cpp" "etcli declaration: too many nodes")

# Semantic declaration validation.
etcli_compile_fail(declaration_name_grammar "${_cf}/declaration_name_grammar.cpp" "etcli declaration: malformed name")
etcli_compile_fail(duplicate_option "${_cf}/declaration_duplicate_option.cpp" "etcli declaration: duplicate option name")
etcli_compile_fail(duplicate_command "${_cf}/declaration_duplicate_command.cpp" "etcli declaration: duplicate command name")
etcli_compile_fail(path_option_collision "${_cf}/declaration_path_option_collision.cpp"
  "etcli declaration: option collides along invocation path")
etcli_compile_fail(visibility "${_cf}/declaration_visibility.cpp" "etcli declaration: incoherent visibility")
etcli_compile_fail(positional_order "${_cf}/declaration_positional_order.cpp" "etcli declaration: positional ordering")
etcli_compile_fail(option_action "${_cf}/declaration_option_action.cpp" "etcli declaration: incoherent option action")
etcli_compile_fail(default_value "${_cf}/declaration_default_value.cpp" "etcli declaration: incoherent default value")
etcli_compile_fail(default_count "${_cf}/declaration_default_count.cpp" "etcli declaration: incoherent default value")
etcli_compile_fail(default_flag "${_cf}/declaration_default_flag.cpp" "etcli declaration: incoherent default value")
etcli_compile_fail(default_conversion "${_cf}/declaration_default_conversion.cpp" "etcli declaration: incoherent default value")
etcli_compile_fail(default_positional_required "${_cf}/declaration_default_positional_required.cpp"
  "etcli declaration: incoherent default value")
etcli_compile_fail(default_positional_variadic "${_cf}/declaration_default_positional_variadic.cpp"
  "etcli declaration: incoherent default value")
etcli_compile_fail(constraint_reference "${_cf}/declaration_constraint_reference.cpp"
  "etcli declaration: invalid constraint reference")
etcli_compile_fail(completion "${_cf}/declaration_completion.cpp" "etcli declaration: incoherent completion metadata")
etcli_compile_fail(completion_unsafe "${_cf}/declaration_completion_unsafe.cpp" "etcli declaration: incoherent completion metadata")
etcli_compile_fail(completion_provider "${_cf}/declaration_completion_provider.cpp"
  "etcli declaration: malformed completion provider")
etcli_compile_fail(generated_name "${_cf}/declaration_generated_name.cpp" "etcli declaration: generated name collision")
etcli_compile_fail(negation "${_cf}/declaration_negation.cpp" "etcli declaration: incoherent boolean negation")
etcli_compile_fail(negation_capacity "${_cf}/declaration_negation_capacity.cpp" "etcli declaration: negation exceeds max_name")
etcli_compile_fail(reserved_help "${_cf}/declaration_reserved_help.cpp" "etcli declaration: reserved name")
etcli_compile_fail(generated_path_collision "${_cf}/declaration_generated_path_collision.cpp"
  "etcli declaration: generated option collides along invocation path")
etcli_compile_fail(environment_name "${_cf}/declaration_environment_name.cpp"
  "etcli declaration: incoherent environment fallback")
etcli_compile_fail(environment_action "${_cf}/declaration_environment_action.cpp"
  "etcli declaration: incoherent environment fallback")
etcli_compile_fail(deprecation_text "${_cf}/declaration_deprecation_text.cpp" "etcli declaration: incoherent visibility")
etcli_compile_fail(root_visibility "${_cf}/declaration_root_visibility.cpp" "etcli declaration: incoherent visibility")
etcli_compile_fail(value_name "${_cf}/declaration_value_name.cpp" "etcli declaration: incoherent value name")
etcli_compile_fail(value_name_action "${_cf}/declaration_value_name_action.cpp" "etcli declaration: incoherent value name")
etcli_compile_fail(validator_action "${_cf}/declaration_validator_action.cpp" "etcli declaration: incoherent validator")
etcli_compile_fail(default_validator "${_cf}/declaration_default_validator.cpp" "etcli declaration: incoherent default value")

# `parse` requires a valid tree.
etcli_compile_fail(parse_invalid_tree "${_cf}/parse_invalid_tree.cpp" "etcli parse: the declaration tree is not valid")

# The handler table is checked against its tree.
etcli_compile_fail(handlers_unknown_path "${_cf}/handlers_unknown_path.cpp"
  "etcli handlers: the path names no command of the tree")
etcli_compile_fail(handlers_duplicate_path "${_cf}/handlers_duplicate_path.cpp"
  "etcli handlers: a command is named by two entries")
etcli_compile_fail(handlers_wrong_signature "${_cf}/handlers_wrong_signature.cpp"
  "etcli handlers: a handler does not fit its command")

# Typed-result index bounds.
etcli_compile_fail(typed_result_command_index "${_cf}/typed_result_command_index.cpp"
  "etcli typed result: command index out of range")
etcli_compile_fail(typed_result_option_index "${_cf}/typed_result_option_index.cpp"
  "etcli typed result: option index out of range")
etcli_compile_fail(typed_result_positional_index "${_cf}/typed_result_positional_index.cpp"
  "etcli typed result: positional index out of range")


# The generators: the documentation table, the providers table and the
# constant forms, each rejected with its own marker.
etcli_compile_fail(docs_unknown_path "${_cf}/docs_unknown_path.cpp" "etcli docs: the path names no command of the tree")
etcli_compile_fail(docs_duplicate_path "${_cf}/docs_duplicate_path.cpp" "etcli docs: a command is named by two entries")
etcli_compile_fail(docs_example_empty_command "${_cf}/docs_example_empty_command.cpp" "etcli docs: an example has an empty command")
etcli_compile_fail(docs_example_duplicate_title "${_cf}/docs_example_duplicate_title.cpp" "etcli docs: two examples share a title")
etcli_compile_fail(docs_exit_code_undescribed "${_cf}/docs_exit_code_undescribed.cpp" "etcli docs: an exit code has an empty description")
etcli_compile_fail(docs_exit_code_repeated "${_cf}/docs_exit_code_repeated.cpp" "etcli docs: an exit code is documented twice")
etcli_compile_fail(docs_empty_entry "${_cf}/docs_empty_entry.cpp" "etcli docs: a list entry is empty")
etcli_compile_fail(docs_text_overflow "${_cf}/docs_text_overflow.cpp" "etcli docs: text exceeds max_text")
etcli_compile_fail(providers_unknown_name "${_cf}/providers_unknown_name.cpp" "etcli providers: the name is declared by no completion of the tree")
etcli_compile_fail(providers_duplicate_name "${_cf}/providers_duplicate_name.cpp" "etcli providers: a provider is named by two entries")
etcli_compile_fail(providers_does_not_fit "${_cf}/providers_does_not_fit.cpp" "etcli providers: a provider does not fit")
etcli_compile_fail(generate_man_section "${_cf}/generate_man_section.cpp" "etcli generate: the man section must be 1 to 9")
etcli_compile_fail(generate_unknown_path "${_cf}/generate_unknown_path.cpp" "etcli generate: the path names no command of the tree")

# --- fuzz lane -------------------------------------------------------------
#
# The parser is the only part of etcli that consumes untrusted input, and
# everything it does to that input is bounded index arithmetic over borrowed
# views — the shape that reads one past the end when a bound is wrong.
#
# The target carries its own `-fsanitize=fuzzer,address,undefined`, so it works
# from any preset and does not require the asan preset. Default ON for Clang
# rather than opt-in: a fuzz target nobody builds is a fuzz target that stops
# compiling, and the registered ctest below is deterministic and takes under a
# second, so there is no reason to hide it behind a flag.
# The default is computed, not a generator expression: option() coerces its
# default to BOOL, and an unevaluated genex is not a recognized true constant,
# so it silently caches OFF — which looks exactly like "fuzzing is disabled on
# purpose".
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
  set(_fuzzers_default ON)
else()
  set(_fuzzers_default OFF)
endif()
option(ETCLI_ENABLE_FUZZERS "Build the libFuzzer token-parser target" ${_fuzzers_default})

if(ETCLI_ENABLE_FUZZERS)
  set(_fuzz_flags -fsanitize=fuzzer,address,undefined -fno-omit-frame-pointer)
  add_executable(etcli_token_fuzzer fuzz/token_fuzzer.cpp)
  set_target_properties(etcli_token_fuzzer PROPERTIES
    CXX_STANDARD 26
    CXX_STANDARD_REQUIRED ON
    CXX_MODULE_STD ON)
  etcli_apply_warnings(etcli_token_fuzzer)
  target_link_libraries(etcli_token_fuzzer PRIVATE etcli::etcli etcli::run etcli::generate)
  target_compile_options(etcli_token_fuzzer PRIVATE ${_fuzz_flags})
  target_link_options(etcli_token_fuzzer PRIVATE ${_fuzz_flags})

  # Deterministic gate: libFuzzer runs each supplied file exactly once and
  # exits, so replaying the checked-in seeds is a fixed-cost regression test
  # rather than a random campaign. It is the part that belongs in ctest; the
  # exploratory run is the `fuzz-smoke` target below.
  file(GLOB _fuzz_seeds CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/fuzz/corpus/*")
  add_test(NAME fuzz_seed_corpus COMMAND etcli_token_fuzzer ${_fuzz_seeds})
  set_tests_properties(fuzz_seed_corpus PROPERTIES LABELS "fuzz" TIMEOUT 120)

  # The first corpus directory is libFuzzer's writable working corpus, so it is
  # a throwaway under the build tree; the checked-in seeds are passed as an
  # extra read-only input directory and are never mutated by the run.
  add_custom_target(fuzz-smoke
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/fuzz-corpus"
    COMMAND etcli_token_fuzzer -runs=100000 -max_total_time=30
            "${CMAKE_CURRENT_BINARY_DIR}/fuzz-corpus"
            "${CMAKE_CURRENT_SOURCE_DIR}/fuzz/corpus"
    DEPENDS etcli_token_fuzzer
    COMMENT "Short libFuzzer run over the seed corpus"
    VERBATIM)
endif()
