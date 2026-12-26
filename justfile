# Build/flash recipes for the fork's boards (esp32-s3-n16r8-inmp441,
# esp32-s3-zero-inmp441). Pick the unit with `just target=kitchen-s3 ...`;
# target names match tio profiles in ~/.config/tio/config.
#
# sdkconfig.local
# ---------------
# `just flash-clean` deletes the generated sdkconfig and regenerates it
# from the board defaults, so any hand-added CONFIG_ lines vanish.
# Settings that must survive a clean build go in sdkconfig.local at the
# repo root instead: clean-config copies it in as the seed sdkconfig
# before building. The file is not tracked by git (personal values such
# as host names live there); sdkconfig.local.example shows the shape.
#
# For a board with a MAX98357A speaker these three are required, and
# each one fails silently when missing:
#
#   CONFIG_HOMEHUB_VOICE_SPEAKER=y
#       Without it the amp's DIN floats and noise comes out when the
#       wake-word runner starts.
#   CONFIG_HOMEHUB_ESP32_S3_N16R8_BEEP_SPEAKER=y
#       Beep through the speaker instead of a piezo buzzer.
#   CONFIG_HOMEHUB_ESP32_S3_N16R8_PIEZO_GPIO=9
#       piezo_reaction.c is compiled out entirely when this is -1,
#       which also disables speaker beeps. Any unused GPIO >= 0 works
#       when no piezo is wired.
#
# Optional local TTS readout:
#
#   CONFIG_HOMEHUB_TTS_URL="http://your-host:50022/tts"
#   CONFIG_HOMEHUB_TTS_REPLY=y

target := "dev-s3"
board := if target == "zero" {
    "esp32-s3-zero-inmp441"
} else if target =~ "^(dev-s3|kitchen-s3)$" {
    "esp32-s3-n16r8-inmp441"
} else {
    error("unknown target: " + target)
}

idf := `ghq root` + "/github.com/espressif/esp-idf"
version := `cat esp32/version.txt` + "+g" + `git rev-parse --short HEAD`

default:
    @just --list

version:
    @echo {{version}}

# Local-only sdkconfig values (TTS URL, speaker beep, ...) live in
# sdkconfig.local at the repo root, kept out of GitHub and managed
# by chezmoi. clean-config seeds the fresh sdkconfig with them, so
# flash-clean keeps them without hand-editing after regeneration.
local-config := "sdkconfig.local"

clean-config:
    #!/usr/bin/env fish
    mkdir -p esp32/build-{{board}}
    if test -f {{local-config}}
        cp {{local-config}} esp32/build-{{board}}/sdkconfig
        echo "seeded sdkconfig from {{local-config}}"
    else
        rm -f esp32/build-{{board}}/sdkconfig
        echo "no {{local-config}}; sdkconfig will regenerate from defaults"
    end

build:
    #!/usr/bin/env fish
    source {{idf}}/export.fish
    cd esp32
    tools/board.sh {{board}} build

rebuild: clean-config build

monitor:
    tio {{target}}

flash:
    #!/usr/bin/env fish
    source {{idf}}/export.fish

    set port (awk -v sec="[{{target}}]" \
        '$0 == sec {f=1; next} /^\[/ {f=0} f && /^device[ \t]*=/ {sub(/^[^=]*=[ \t]*/, ""); print; exit}' \
        ~/.config/tio/config)
    if test -z "$port"
        echo "no device for profile: {{target}}" >&2
        exit 2
    end

    cd esp32
    tools/board.sh {{board}} flash $port; or exit $status
    tio {{target}}

flash-clean: clean-config flash

tests:
    pytest esp32/tests/test_voice_board_selection.py -q
