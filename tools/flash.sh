#!/bin/sh
set -eu
project_dir=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
if [ "$#" -ne 1 ]; then echo "Usage: $0 /dev/cu.usbmodem... (DIN disconnected)" >&2; exit 2; fi
case "$1" in /dev/cu.usbmodem*) ;; *) echo "Укажите порт ESP32-C6 /dev/cu.usbmodem..." >&2; exit 2;; esac
out="$project_dir/build/firmware-matter"
for image in ergomotion_matter.ino.bin ergomotion_matter.ino.bootloader.bin ergomotion_matter.ino.partitions.bin boot_app0.bin; do
  if [ ! -s "$out/$image" ]; then echo "Сначала выполните ./tools/build.sh" >&2; exit 1; fi
done
python3 "$project_dir/tools/bootstrap.py"
"$project_dir/tools/usb.sh" flash-led --port "$1"
python3 "$project_dir/tools/matter_nvs.py" "$1"
exec "$project_dir/tools/arduino.sh" upload \
  --fqbn 'esp32:esp32:esp32c6:CDCOnBoot=cdc,FlashSize=8M,PartitionScheme=matter_8MB' \
  --port "$1" --input-file "$out/ergomotion_matter.ino.bin"
