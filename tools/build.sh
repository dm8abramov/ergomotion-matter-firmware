#!/bin/sh
set -eu
project_dir=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
python3 "$project_dir/tools/bootstrap.py"
work=$(mktemp -d "${TMPDIR:-/tmp}/ergomotion-build.XXXXXX")
trap 'rm -rf "$work"' EXIT
trap 'exit 1' HUP INT TERM
# Arduino CLI requires the sketch directory to match the main .ino filename.
cp -R "$project_dir/firmware" "$work/ergomotion_matter"
python3 "$project_dir/tools/matter_lock_object.py" "$work/matter-platform.o"
"$project_dir/tools/arduino.sh" compile --clean --jobs 6 \
  --fqbn 'esp32:esp32:esp32c6:CDCOnBoot=cdc,FlashSize=8M,PartitionScheme=matter_8MB' \
  --build-property "compiler.c.elf.extra_flags=\"$work/matter-platform.o\" -Wl,--wrap=xTaskCreatePinnedToCore,--wrap=xTaskCreateStaticPinnedToCore,--wrap=esp_wifi_start" \
  --build-path "$work/build" "$work/ergomotion_matter"
python3 "$project_dir/tools/matter_lock_object.py" --verify "$work/build/ergomotion_matter.ino.elf"
out="$project_dir/build/firmware-matter"
symbols="$project_dir/build/symbols"
mkdir -p "$out" "$symbols"
elf="$work/build/ergomotion_matter.ino.elf"
elf_hash=$(shasum -a 256 "$elf" | cut -d ' ' -f 1)
image_hash=$(od -An -tx1 -j176 -N32 "$work/build/ergomotion_matter.ino.bin" | tr -d ' \n')
if [ "$elf_hash" != "$image_hash" ]; then
  echo "ELF не соответствует идентификатору в образе" >&2
  exit 1
fi
staged=$(mktemp "$symbols/.elf.XXXXXX")
install -m 600 "$elf" "$staged"
mv -f "$staged" "$symbols/$elf_hash.elf"
for file in flash_args boot_app0.bin ergomotion_matter.ino.bootloader.bin ergomotion_matter.ino.partitions.bin ergomotion_matter.ino.bin; do
  install -m 644 "$work/build/$file" "$out/$file"
done
echo "Образ: $out/ergomotion_matter.ino.bin"
