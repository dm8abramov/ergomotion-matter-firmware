#!/bin/sh
set -eu
project_dir=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
python="$project_dir/.venv/bin/python"
if [ ! -x "$python" ]; then python3 -m venv "$project_dir/.venv"; fi
if ! "$python" -c 'import serial; assert serial.VERSION == "3.5"' 2>/dev/null; then
  "$python" -m pip install --disable-pip-version-check -r "$project_dir/requirements.txt"
fi
exec "$python" "$project_dir/tools/usb.py" "$@"
