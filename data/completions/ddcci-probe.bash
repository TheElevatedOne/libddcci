# bash completion for ddcci-probe

_ddcci_probe_connectors() {
    local d n
    for d in /sys/class/drm/card*-*; do
        [[ -e $d/status ]] || continue
        n=${d##*/}
        printf '%s\n' "${n#card*-}"
    done
}

_ddcci_probe() {
    local cur prev prev2
    cur=${COMP_WORDS[COMP_CWORD]}
    prev=${COMP_WORDS[COMP_CWORD-1]}
    prev2=
    (( COMP_CWORD >= 2 )) && prev2=${COMP_WORDS[COMP_CWORD-2]}

    case $prev in
        --bus)
            local n buses=()
            for n in /dev/i2c-*; do
                [[ -e $n ]] && buses+=("${n#/dev/i2c-}")
            done
            COMPREPLY=($(compgen -W "${buses[*]}" -- "$cur"))
            ;;
        --connector)
            COMPREPLY=($(compgen -W "$(_ddcci_probe_connectors)" -- "$cur"))
            ;;
        --get|--set)
            COMPREPLY=($(compgen -W "brightness contrast 0x10 0x12 0x13 0x6B" -- "$cur"))
            ;;
        --sleep-scale)
            COMPREPLY=($(compgen -W "0.5 1 2 4" -- "$cur"))
            ;;
        *)
            if [[ $prev2 == --set ]]; then
                COMPREPLY=()
            else
                COMPREPLY=($(compgen -W "--bus --connector --get --set --save --caps --sleep-scale --help --version" -- "$cur"))
            fi
            ;;
    esac
}

complete -F _ddcci_probe ddcci-probe
