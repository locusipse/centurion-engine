# Example programs. Each is built and then run by ctest with fixed arguments;
# the docs quote these files, so a run that stops matching its expected output
# fails the suite. Label: examples.

etcli_example(greet SOURCES greet.cpp)
etcli_example(files SOURCES files.cpp)
etcli_example(derived SOURCES derived.cpp)
etcli_example(notes SOURCES notes.cpp)
etcli_example(pack SOURCES pack.cpp)

# etcli_example_run(<test-name> <target> <expected-regex> [args...])
#
# PASS_REGULAR_EXPRESSION decides the result on its own, so a run expected to
# fail with a usage error is checked by its message rather than its exit code.
function(etcli_example_run test_name target expected)
  add_test(NAME example.${test_name} COMMAND ${target} ${ARGN})
  set_tests_properties(example.${test_name} PROPERTIES
    LABELS "examples"
    PASS_REGULAR_EXPRESSION "${expected}")
endfunction()

etcli_example_run(greet.default greet "Hello, world\\.")
etcli_example_run(greet.options greet "HELLO, ADA!\nHELLO, ADA!\n$" --name Ada --times 2 --shout)
etcli_example_run(greet.bundled greet "Hello, Ada\\." -nAda)
etcli_example_run(greet.help greet "Usage: greet \\[OPTIONS\\]" --help)
etcli_example_run(greet.unknown greet "greet: error: unrecognized option '--nmae'" --nmae Ada)
etcli_example_run(greet.bad_number greet "--times needs a whole number" --times many)

etcli_example_run(files.copy files "copy: to=out force=true verbosity=2 color=true\n  source: a.txt\n  source: b.txt" copy -vv --to out -f a.txt b.txt)
etcli_example_run(files.alias files "copy: to=out force=true verbosity=0 color=false" cp --no-color --to=out --overwrite a.txt)
etcli_example_run(files.list files "list: sort=size format=json verbosity=0 color=true\n  include: \\*.md\n  include: \\*.txt" ls --include *.md -i *.txt --sort size --json)
# Command words and options interleave: `-v` may stand before `copy`.
etcli_example_run(files.option_first files "copy: to=out force=false verbosity=1 color=true\n  source: a.txt" -v copy --to out a.txt)
etcli_example_run(files.option_last files "copy: to=out force=true verbosity=0 color=true\n  source: a.txt" copy a.txt --to out --force)
etcli_example_run(files.help files "Usage: files list \\[OPTIONS\\]" list --help)
etcli_example_run(files.required files "error: missing required option" copy a.txt)
etcli_example_run(files.exclusive files "error:.*format" list --json --text)
etcli_example_run(files.choice files "error: unrecognized choice value 'date'; did you mean 'name'\\?" list --sort date)

etcli_example_run(derived.copy derived "would copy notes.txt -> backup/notes.txt \\(verbose=false\\)" --dry-run notes.txt backup/notes.txt)
etcli_example_run(derived.help derived "--dry-run" --help)
etcli_example_run(derived.missing derived "error: missing required argument <destination>" notes.txt)

etcli_example_run(notes.add notes "added: buy milk #home #errand\n$" add "buy milk" --tag home -t errand)
etcli_example_run(notes.remind notes "added: call Ada\n  remind in 5400s\n  attached ada.txt\n$" add "call Ada" --remind 90m --attach ada.txt)
etcli_example_run(notes.remind_short notes "remind in 0s" add "ping" --remind 500ms)
etcli_example_run(notes.bad_duration notes "error: invalid value for '--remind'" add "call Ada" --remind 5x)
etcli_example_run(notes.rejected_number notes "error: invalid value '5000': must be at most 999" remove 5000)
etcli_example_run(notes.add_help notes "--attach <FILE>[ ]+Attach a file" add --help)
etcli_example_run(notes.add_verbose notes "added: buy milk \\(verbose\\)" -v add "buy milk")
etcli_example_run(notes.remove notes "removed note 2" remove 2)
etcli_example_run(notes.failure notes "error: no_such_note: no note has that number" remove 7)
etcli_example_run(notes.parse_error notes "error: unrecognized option '--bogus'" --bogus)
etcli_example_run(notes.invalid_value notes "error: invalid value for 'number'" remove many)
etcli_example_run(notes.version notes "notes 1\\.0\\.0" --version)
etcli_example_run(notes.about notes "notes 1\\.0\\.0" about)
etcli_example_run(notes.help notes "Usage: notes \\[OPTIONS\\] <command>" --help)
etcli_example_run(notes.list notes "Usage: notes list \\[OPTIONS\\]" list)
etcli_example_run(notes.deprecated notes "warning: '--legacy' is deprecated; use --verbose; removed in 2\\.0" --legacy remove 1)
etcli_example_run(notes.deprecated_command notes "warning: 'delete' is deprecated; use remove" delete 2)
etcli_example_run(notes.hidden_command notes "Usage: notes debug \\[OPTIONS\\]" debug)
etcli_example_run(notes.suggestion notes "error: unrecognized command 'lst'; did you mean 'list'\\?" lst)
etcli_example_run(notes.environment notes "added: send report #work" add "send report")
set_tests_properties(example.notes.environment PROPERTIES ENVIRONMENT "NOTES_TAG=work")

etcli_example_run(pack.complete pack "^main\nmaster\nfeature/completion\nrelease/1\\.0\n$" __complete --branch ma)
etcli_example_run(pack.complete_unknown pack "^$" __complete --nope x)
etcli_example_run(pack.checkout pack "on branch main" checkout --branch main)
# The hidden command writes the artifacts into a directory under the build tree.
etcli_example_run(pack.generate pack "wrote share/man/man1/pack\\.1\nwrote share/man/man1/pack-checkout\\.1\nwrote share/bash-completion/completions/pack\\.bash\nwrote share/zsh/site-functions/_pack\nwrote share/fish/vendor_completions\\.d/pack\\.fish\nwrote share/doc/schemas/pack\\.schema\\.json\n$" generate --to pack-out)
set_tests_properties(example.pack.generate PROPERTIES WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}")
# A hidden command is left out of help.
etcli_example_run(pack.help pack "Usage: pack \\[OPTIONS\\] <command>" --help)
