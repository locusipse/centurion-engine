# src/ — the one etcli module and its partitions.
#
# Partition files are named `etcli-<partition>.cppm` for the partition
# `etcli:<partition>`; where a partition name has two words it is
# `snake_case` in the module name and `kebab-case` in the filename
# (`etcli-option-grammar.cppm` declares `etcli:option_grammar`), carried over
# from argpcli. There is one library target for all of them — see
# cmake/module.cmake's header comment on why partitions must not be split
# across targets.
#
# Listed in dependency order rather than alphabetically: it is the order the
# port landed them, and it is the order a reader should follow.

etcli_library(
  INTERFACE
    etcli-version.cppm
    etcli-introspect.cppm
    etcli-names.cppm
    etcli-declaration.cppm
    etcli-validation.cppm
    etcli-input.cppm
    etcli-parser.cppm
    etcli-option-grammar.cppm
    etcli-argument-scan.cppm
    etcli-positional-grammar.cppm
    etcli-parse-errors.cppm
    etcli-parse-state.cppm
    etcli-conversion.cppm
    etcli-result.cppm
    etcli-actions.cppm
    etcli-render.cppm
    etcli-derive.cppm
    etcli.cppm)


# The second module, `etcli.run` (src/run/).
add_subdirectory(run)

# The third module, `etcli.generate` (src/generate/).
add_subdirectory(generate)
