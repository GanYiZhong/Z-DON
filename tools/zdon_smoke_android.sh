#!/bin/bash
# zdon_smoke_android.sh <apk> <skins folder> <output folder> "<steps>": the published APK on a running emulator with
# its network off (so no account is made on the live server). Steps, in order: a number waits that many seconds,
# "shot" takes a screenshot, anything else is a key of `adb shell input keyevent` (KEYCODE_ left out).
set -u
APK=$1 SKINS=$2 OUT=$3 STEPS=$4
PKG=com.yataidon.app HOME_DIR=/sdcard/YataiDON
mkdir -p "$OUT"
adb shell svc wifi disable
adb shell svc data disable
adb shell settings put global airplane_mode_on 1
adb shell getprop ro.product.cpu.abilist
adb install -r -g "$APK" || exit 1
adb shell appops set --uid $PKG MANAGE_EXTERNAL_STORAGE allow
adb shell input keyevent WAKEUP
adb shell wm dismiss-keyguard
# no system hint over the game, and the screen on its side as a player holds it
adb shell settings put secure immersive_mode_confirmations confirmed
adb shell settings put system accelerometer_rotation 0
adb shell settings put system user_rotation 1
bad=0
for dir in "$SKINS"/*/; do
    skin=$(basename "$dir")
    adb shell mkdir -p "$HOME_DIR/Skins"
    adb push "$dir" "$HOME_DIR/Skins/" | tail -1
done
for dir in "$SKINS"/*/; do
    skin=$(basename "$dir")
    printf '[general]\nskin_updater = false\nlanguage = "en"\n[limits]\ntimer_frozen = true\n[network]\nonline_play = false\nzdon_server_url = "http://127.0.0.1:9"\n[paths]\ntja_path = [ "Songs" ]\nskin = "%s"\n' \
        "$skin" > config.toml
    adb push config.toml "$HOME_DIR/config.toml" > /dev/null
    adb logcat -c
    adb shell am start -W -n $PKG/.SplashActivity
    n=0
    mkdir -p "$OUT/$skin"
    for step in $STEPS; do
        case $step in
            [0-9]*) sleep "$step" ;;
            shot) n=$((n + 1)); adb exec-out screencap -p > "$OUT/$skin/$n.png" ;;
            *) adb shell input keyevent "$step" ;;
        esac
    done
    pid=$(adb shell pidof $PKG)
    adb logcat -d > "$OUT/$skin/logcat.txt"
    adb pull "$HOME_DIR/latest.log" "$OUT/$skin/latest.log" > /dev/null
    echo "$skin: $([ -n "$pid" ] && echo "still running" || echo DIED), $n screenshots, $(grep -ciE '\[(error|critical)\]' "$OUT/$skin/latest.log") errors"
    if [ -z "$pid" ] || grep -q "Fatal signal" "$OUT/$skin/logcat.txt"; then
        bad=$((bad + 1))
        grep -A40 -E "Fatal signal|FATAL EXCEPTION" "$OUT/$skin/logcat.txt" | head -60
    fi
    adb shell am force-stop $PKG
done
echo "$bad bad runs"
[ $bad -eq 0 ]
