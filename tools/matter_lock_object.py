"""Instrument just the pinned CHIP platform object. Leave the installed SDK intact."""
import json
from pathlib import Path
import subprocess
import sys


def sdk_tools():
    root = Path(__file__).resolve().parents[1]
    tools = root / ".tools/data/packages/esp32/tools"
    versions = {t["name"]: t["version"] for t in json.loads(
        (root / "tools/toolchain.json").read_text())["esp32"]["tools"]}
    prefix = tools / "esp-rv32" / versions["esp-rv32"] / "bin/riscv32-esp-elf-"
    archive = tools / "esp32c6-libs" / versions["esp32c6-libs"] / "lib/libespressif__esp_matter.a"
    return prefix, archive


def prepare(output):
    prefix, archive = sdk_tools()
    with output.open("wb") as obj:
        subprocess.run([f"{prefix}ar", "p", archive, "PlatformManagerImpl.cpp.obj"], stdout=obj, check=True)

    # No other semaphore takes may identify themselves as the Matter mutex.
    relocations = subprocess.check_output([f"{prefix}objdump", "-r", output], text=True)
    section = ""
    takes, gives = set(), set()
    for line in relocations.splitlines():
        if line.startswith("RELOCATION RECORDS FOR"):
            section = line
        if "FOR [.text." in section and line.endswith("  xQueueSemaphoreTake"):
            takes.add(section.rsplit("EE", 1)[-1].removesuffix("]:"))
        if "FOR [.text." in section and line.endswith("  xQueueGenericSend"):
            gives.add(section.rsplit("EE", 1)[-1].removesuffix("]:"))
    if takes != {"14_LockChipStackEv", "17_TryLockChipStackEv"} or "16_UnlockChipStackEv" not in gives:
        raise RuntimeError("Unexpected CHIP mutex implementation in pinned SDK")
    subprocess.run([f"{prefix}objcopy", "--redefine-sym", "xQueueSemaphoreTake=ergoMatterTake",
                    "--redefine-sym", "xQueueGenericSend=ergoMatterSend", output], check=True)


def verify(elf):
    # Check the linked binary, including dispatch inside the same SDK object.
    prefix, _ = sdk_tools()
    base = "_ZN4chip11DeviceLayer8Internal35GenericPlatformManagerImpl_FreeRTOSINS0_19PlatformManagerImplEE"
    lock = base + "14_LockChipStackEv"
    unlock = base + "16_UnlockChipStackEv"
    targets = {lock: ["ergoMatterTake"], base + "17_TryLockChipStackEv": ["ergoMatterTake"],
               unlock: ["ergoMatterSend"], base + "13_RunEventLoopEv": [lock, unlock],
               "__wrap_xTaskCreatePinnedToCore": ["xTaskCreatePinnedToCore"],
               "__wrap_xTaskCreateStaticPinnedToCore": ["xTaskCreateStaticPinnedToCore"],
               "_ZN4chip11DeviceLayer8Internal10ESP32Utils14StartWiFiLayerEv": ["__wrap_esp_wifi_start"],
               "__wrap_esp_wifi_start": ["esp_wifi_set_mode", "esp_wifi_start"]}
    for symbol, expected in targets.items():
        code = subprocess.check_output([f"{prefix}objdump", "-d", f"--disassemble={symbol}", elf], text=True)
        if any(f"<{target}>" not in code for target in expected):
            raise RuntimeError(f"Missing expected call in {symbol}")


if __name__ == "__main__":
    if sys.argv[1] == "--verify":
        verify(Path(sys.argv[2]))
    else:
        prepare(Path(sys.argv[1]))
