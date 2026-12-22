#!/bin/bash
# zdon_smoke.sh <folder of the unpacked game> <output folder>: every skin through a few screens (fixed step, no server,
# no account), a screenshot of each and the log. Fails when a run does not end by itself.
# SCREENS: which of them ("song" = one song on auto from the first note to the end of the result screen);
# SONG_STEP: milliseconds of one frame in it.
set -u
OUT=$(mkdir -p "$2" && cd "$2" && pwd)
EXE=$(find "$1" -type f -name YataiDON | head -1)
[ -n "$EXE" ] || { echo "no YataiDON under $1"; exit 1; }
cd "$(dirname "$EXE")" || exit 1
chmod +x YataiDON
ls
SONG=$(find "$PWD/Songs" -name "TRIPLE HELIX.tja" | head -1)
RUN=()
[ "$(uname)" = Linux ] && RUN=(xvfb-run -a -s "-screen 0 1280x720x24")

limit() { # macOS has no timeout(1)
    perl -e 'alarm shift; exec @ARGV or exit 127' "$@"
}

bad=0
for dir in Skins/*/; do
    skin=$(basename "$dir")
    for what in ${SCREENS:-title song_select settings entry game result song}; do
        jump="" args=() frames="60,300" step=5 seconds=1800
        case $what in
            title) ;;
            game) args=("$SONG" 3 --auto) frames="300,1500" ;;
            result) args=("$SONG" 3 --auto) jump="result;1500" frames="1800" ;;
            song)
                args=("$SONG" 3 --auto) step=${SONG_STEP:-16} seconds=5400 frames=""
                for ms in 48000 144000 153600 160000 166400 172800; do
                    frames="$frames${frames:+,}$((ms / step))"
                done
                ;;
            *) jump="$what;10" ;;
        esac
        # its own settings each time: offline, so no account is made on the live server
        printf '[general]\nskin_updater = false\n[network]\nonline_play = false\nzdon_server_url = "http://127.0.0.1:9"\n[paths]\ntja_path = [ "Songs" ]\nskin = "%s"\n[video]\nfullscreen = false\n' \
            "$skin" > config.toml
        shots="$OUT/$skin/$what"
        mkdir -p "$shots"
        YATAIDON_TEST=1 YATAIDON_FIXED_STEP_MS=$step YATAIDON_DUMP_FRAMES="$shots;$frames" YATAIDON_JUMP_SCREEN="$jump" \
            limit $seconds ${RUN[@]+"${RUN[@]}"} ./YataiDON ${args[@]+"${args[@]}"} > "$shots/out.txt" 2>&1
        rc=$?
        cp latest.log "$shots/" 2> /dev/null
        n=$(find "$shots" -name "*.png" | wc -l | tr -d ' ')
        echo "$skin $what: exit $rc, $n screenshots, $(grep -ciE '\[(error|critical)\]' "$shots/latest.log" 2> /dev/null) errors"
        if [ $rc -ne 0 ] || [ "$n" = 0 ]; then
            bad=$((bad + 1))
            tail -15 "$shots/out.txt"
        fi
    done
done
echo "$bad bad runs"
[ $bad -eq 0 ]
