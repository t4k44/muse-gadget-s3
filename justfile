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
