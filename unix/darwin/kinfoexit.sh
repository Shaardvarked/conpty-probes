#!/bin/sh
# kinfoexit.sh KINFOEXIT HELDEXIT PORTEXEC: kinfoexit alone and under seven sandboxes, each with 30 children that kill themselves and
# with one that heldexit holds in its exit for 2 s. The eight run at once.
K=$1 H=$2 P=$3
D='(version 1)(allow default)'
T=$(mktemp -d)
n=0
while IFS= read -r rule; do
    n=$((n + 1))
    {
        echo "##### sandbox: ${rule:-none}"
        for what in "30 children of 64 MB that kill themselves after 2 ms" "one held in its exit for 2 s"; do
            echo "## $what"
            set -- "$K" 4
            rounds=30
            case $what in one*) set -- "$K" 8 "$H" 2; rounds=1 ;; esac
            [ -z "$rule" ] || set -- /usr/bin/sandbox-exec -p "$D$rule" "$@"
            case $what in one*) set -- "$P" clear "$@" ;; esac
            ROUNDS=$rounds MB=64 KILL_AFTER=2 "$@" 2>&1
        done
    } > "$T/$n" &
done <<RULES

(deny signal (target children))
(deny process-info-pidinfo (target children))
(deny signal (target children))(deny process-info-pidinfo (target children))
(deny process-info* (target children))
(deny process-info*)
(deny sysctl-read)
(deny sysctl*)(deny process-info*)
RULES
wait
sw_vers
uname -m
for i in 1 2 3 4 5 6 7 8; do cat "$T/$i"; done
rm -r "$T"
