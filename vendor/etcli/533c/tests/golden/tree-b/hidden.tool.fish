# tool fish completion (auto-generated)

function __fish_tool_path
    set -l cmd (commandline -opc)
    set -l path
    set -l first 1
    set -l skip_next 0
    for word in $cmd[2..]
        if test $skip_next -eq 1
            set skip_next 0
            continue
        end
        switch $word
            case '--level' '-l'
                set skip_next 1
                continue

            case '--out'
                set skip_next 1
                continue

            case '--workdir'
                set skip_next 1
                continue

            case '--profile'
                set skip_next 1
                continue

            case '--secret'
                set skip_next 1
                continue

            case '--count' '-c'
                set skip_next 1
                continue

            case '--wait'
                set skip_next 1
                continue

            case '--mode'
                set skip_next 1
                continue

            case '-*'
                continue
        end
        if test $first -eq 1
            set path $word
            set first 0
        else
            set path "$path $word"
        end
    end
    test "$path" = "$argv[1]"
end

complete -c tool -n '__fish_tool_path ""' -f -a 'group' -d 'Parent command'
complete -c tool -n '__fish_tool_path ""' -f -a 'secret' -d 'Hidden command'
complete -c tool -n '__fish_tool_path ""' -f -a 'legacy' -d 'Old command'
complete -c tool -n '__fish_tool_path ""' -f -l 'global' -s g -d 'Global flag'
complete -c tool -n '__fish_tool_path ""' -f -l 'quiet' -d 'Hidden flag'
complete -c tool -n '__fish_tool_path ""' -f -l 'old' -d 'Legacy flag'
complete -c tool -n '__fish_tool_path ""' -f -l 'level' -s l -d 'Verbosity level'
complete -c tool -n '__fish_tool_path ""' -f -l 'out' -d 'Write to C:\\tmp "quoted"	and tabbed'
complete -c tool -n '__fish_tool_path ""' -l 'workdir' -a '(__fish_complete_directories)' -d 'Working directory'
complete -c tool -n '__fish_tool_path "group"' -f -a 'run' -d 'Leaf command'
complete -c tool -n '__fish_tool_path "group"' -f -l 'profile' -d 'Profile name'
complete -c tool -n '__fish_tool_path "group"' -f -l 'secret' -d 'Hidden here'
complete -c tool -n '__fish_tool_path "group run"' -f -l 'count' -s c -d 'Run count'
complete -c tool -n '__fish_tool_path "group run"' -f -l 'wait' -d 'Wait'
complete -c tool -n '__fish_tool_path "group run"' -f -l 'mode' -a 'fast slow' -d 'Mode'
complete -c tool -n '__fish_tool_path "group run"' -f -a 'alpha beta'
complete -c tool -n '__fish_tool_path "secret"' -f -l 'x' -d 'x'
