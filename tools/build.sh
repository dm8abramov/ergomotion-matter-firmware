#!/bin/sh
set -eu
project_dir=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
python3 "$project_dir/tools/bootstrap.py"
work=$(mktemp -d "${TMPDIR:-/tmp}/ergomotion-build.XXXXXX")
trap 'rm -rf "$work"' EXIT
trap 'exit 1' HUP INT TERM
# Arduino CLI requires the sketch directory to match the main .ino filename.
cp -R "$project_dir/firmware" "$work/ergomotion_matter"
"$project_dir/tools/arduino.sh" compile --clean --jobs 6 \
  --fqbn 'esp32:esp32:esp32c6:CDCOnBoot=cdc,FlashSize=8M,PartitionScheme=matter_8MB' \
  --build-path "$work/build" "$work/ergomotion_matter"
out="$project_dir/build/firmware-matter"
mkdir -p "$out"
for file in flash_args boot_app0.bin ergomotion_matter.ino.bootloader.bin ergomotion_matter.ino.partitions.bin ergomotion_matter.ino.bin; do
  install -m 644 "$work/build/$file" "$out/$file"
done
echo "Образ: $out/ergomotion_matter.ino.bin"
