# fish completion for ddcci-probe

function __ddcci_probe_buses
    for n in /dev/i2c-*
        test -e $n; and string replace /dev/i2c- '' $n
    end
end

function __ddcci_probe_connectors
    for d in /sys/class/drm/card*-*
        test -e $d/status; and string replace -r '^card[0-9]+-' '' (basename $d)
    end
end

complete -c ddcci-probe -f
complete -c ddcci-probe -l bus -x -a '(__ddcci_probe_buses)' -d 'Use /dev/i2c-N'
complete -c ddcci-probe -l connector -x -a '(__ddcci_probe_connectors)' -d 'DRM connector name'
complete -c ddcci-probe -l get -x -a 'brightness contrast 0x10 0x12 0x13 0x6B' -d 'Read a feature'
complete -c ddcci-probe -l set -x -a 'brightness contrast 0x10 0x12 0x13 0x6B' -d 'Write a feature: NAME VALUE'
complete -c ddcci-probe -l save -d 'Send Save Current Settings after the writes'
complete -c ddcci-probe -l caps -d 'Print the raw capabilities string'
complete -c ddcci-probe -l sleep-scale -x -a '0.5 1 2 4' -d 'Wait multiplier, 0.1 to 8'
complete -c ddcci-probe -s h -l help -d 'Show help'
complete -c ddcci-probe -l version -d 'Show version'
