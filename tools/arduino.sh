#!/bin/sh
set -eu
project_dir=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
export ARDUINO_DIRECTORIES_DATA="$project_dir/.tools/data"
export ARDUINO_DIRECTORIES_DOWNLOADS="$project_dir/.tools/downloads"
export ARDUINO_DIRECTORIES_USER="$project_dir/.tools/user"
export ARDUINO_BOARD_MANAGER_ADDITIONAL_URLS='https://espressif.github.io/arduino-esp32/package_esp32_index.json'
export ARDUINO_UPDATER_ENABLE_NOTIFICATION=false
exec "$project_dir/.tools/bin/arduino-cli" "$@"
