# tool bash completion (auto-generated)
# Source this file or place it in a directory loaded by bash-completion.

_tool() {
    local cur prev path cmds flags values i value_prefix
    cur="${COMP_WORDS[COMP_CWORD]}"
    prev="${COMP_WORDS[COMP_CWORD-1]}"

    path=""
    for (( i=1; i<COMP_CWORD; i++ )); do
        case "${COMP_WORDS[i]}" in
            --level|-l)
                (( i++ ))
                ;;

            --out)
                (( i++ ))
                ;;

            --workdir)
                (( i++ ))
                ;;

            --profile)
                (( i++ ))
                ;;

            --secret)
                (( i++ ))
                ;;

            --count|-c)
                (( i++ ))
                ;;

            --wait)
                (( i++ ))
                ;;

            --mode)
                (( i++ ))
                ;;

            -*) ;;
            *)
                if [[ -z "$path" ]]; then
                    path="${COMP_WORDS[i]}"
                else
                    path="$path ${COMP_WORDS[i]}"
                fi
                ;;
        esac
    done
    case "$path" in
        "")
            case "$cur" in
                --workdir=*)
                    value_prefix="${cur#*=}"
                    COMPREPLY=( $(compgen -d -- "$value_prefix") )
                    COMPREPLY=( "${COMPREPLY[@]/#/${cur%%=*}=}" )
                    return ;;
            esac
            case "$prev" in
                --workdir)
                    COMPREPLY=( $(compgen -d -- "$cur") ); return ;;
            esac
            ;;
        "group")
            case "$cur" in
                --workdir=*)
                    value_prefix="${cur#*=}"
                    COMPREPLY=( $(compgen -d -- "$value_prefix") )
                    COMPREPLY=( "${COMPREPLY[@]/#/${cur%%=*}=}" )
                    return ;;
            esac
            case "$prev" in
                --workdir)
                    COMPREPLY=( $(compgen -d -- "$cur") ); return ;;
            esac
            ;;
        "group run")
            case "$cur" in
                --workdir=*)
                    value_prefix="${cur#*=}"
                    COMPREPLY=( $(compgen -d -- "$value_prefix") )
                    COMPREPLY=( "${COMPREPLY[@]/#/${cur%%=*}=}" )
                    return ;;
                --mode=*)
                    value_prefix="${cur#*=}"
                    COMPREPLY=( $(compgen -W "fast slow" -- "$value_prefix") )
                    COMPREPLY=( "${COMPREPLY[@]/#/${cur%%=*}=}" )
                    return ;;
            esac
            case "$prev" in
                --workdir)
                    COMPREPLY=( $(compgen -d -- "$cur") ); return ;;
                --mode)
                    COMPREPLY=( $(compgen -W "fast slow" -- "$cur") ); return ;;
            esac
            ;;
        "secret")
            case "$cur" in
                --workdir=*)
                    value_prefix="${cur#*=}"
                    COMPREPLY=( $(compgen -d -- "$value_prefix") )
                    COMPREPLY=( "${COMPREPLY[@]/#/${cur%%=*}=}" )
                    return ;;
            esac
            case "$prev" in
                --workdir)
                    COMPREPLY=( $(compgen -d -- "$cur") ); return ;;
            esac
            ;;
        "legacy")
            case "$cur" in
                --workdir=*)
                    value_prefix="${cur#*=}"
                    COMPREPLY=( $(compgen -d -- "$value_prefix") )
                    COMPREPLY=( "${COMPREPLY[@]/#/${cur%%=*}=}" )
                    return ;;
            esac
            case "$prev" in
                --workdir)
                    COMPREPLY=( $(compgen -d -- "$cur") ); return ;;
            esac
            ;;
    esac

    case "$path" in
        "")
            cmds="group secret legacy"
            flags="--global -g --quiet --old --level -l --out --workdir --help -h"
            values=""
            ;;
        "group")
            cmds="run"
            flags="--global -g --quiet --old --level -l --out --workdir --profile --secret --help -h"
            values=""
            ;;
        "group run")
            cmds=""
            flags="--global -g --quiet --old --level -l --out --workdir --profile --secret --count -c --wait --mode --help -h"
            values="alpha beta"
            ;;
        "secret")
            cmds=""
            flags="--global -g --quiet --old --level -l --out --workdir --x --help -h"
            values=""
            ;;
        "legacy")
            cmds=""
            flags="--global -g --quiet --old --level -l --out --workdir --help -h"
            values=""
            ;;
        *)
            cmds=""
            flags=""
            ;;
    esac

    if [[ "$cur" == -* ]]; then
        COMPREPLY=( $(compgen -W "$flags" -- "$cur") )
    else
        if [[ -n "$cmds" ]]; then
            COMPREPLY=( $(compgen -W "$cmds" -- "$cur") )
        else
            COMPREPLY=( $(compgen -W "$values" -- "$cur") )
        fi
    fi
}

complete -F _tool tool
