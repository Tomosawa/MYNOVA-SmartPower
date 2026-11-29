"""
Post-build PlatformIO script for MYNOVA-SmartPower v2.
Emits:
  1. Factory merged binary (bootloader + partitions + boot_app0 + firmware)
     -> .pio/build/<env>/mynova_v2_<env>_factory.bin
  2. Cleanly named OTA firmware binary
     -> .pio/build/<env>/mynova_v2_<env>_ota.bin
"""

import os
import shutil
import subprocess
import sys

Import("env")


def merge_factory_bin(source, target, env):
    build_dir = env.subst("$BUILD_DIR")
    pioenv = env.subst("$PIOENV")
    firmware_bin = str(target[0])

    if not os.path.exists(firmware_bin):
        print(f"[merge_bin] Firmware binary not found: {firmware_bin}")
        return

    ota_out = os.path.join(build_dir, f"mynova_v2_{pioenv}_ota.bin")
    factory_out = os.path.join(build_dir, f"mynova_v2_{pioenv}_factory.bin")

    # Copy OTA binary with descriptive name
    shutil.copy2(firmware_bin, ota_out)

    # Locate esptool.py from PlatformIO package
    platform = env.PioPlatform()
    esptool_dir = platform.get_package_dir("tool-esptoolpy")
    esptool_py = os.path.join(esptool_dir, "esptool.py") if esptool_dir else None

    board = env.BoardConfig()
    flash_mode = env.subst("$BOARD_FLASH_MODE") or board.get("build.flash_mode", "dio")
    flash_freq = board.get("build.f_flash", "80000000L")
    if str(flash_freq).startswith("80"):
        flash_freq_str = "80m"
    elif str(flash_freq).startswith("40"):
        flash_freq_str = "40m"
    else:
        flash_freq_str = "80m"
    flash_size = board.get("upload.flash_size", "8MB")
    app_offset = env.get("ESP32_APP_OFFSET", "0x10000")

    # Build offset/file pairs from PlatformIO's FLASH_EXTRA_IMAGES
    flash_images = []
    for offset, img_path in env.get("FLASH_EXTRA_IMAGES", []):
        resolved = env.subst(str(img_path))
        if os.path.exists(resolved):
            flash_images.extend([str(offset), resolved])
        else:
            print(f"[merge_bin] Warning: extra image missing at {offset}: {resolved}")

    flash_images.extend([str(app_offset), firmware_bin])

    python_exe = env.subst("$PYTHONEXE") or sys.executable
    if esptool_py and os.path.exists(esptool_py):
        cmd = [python_exe, esptool_py]
    else:
        cmd = [python_exe, "-m", "esptool"]

    cmd.extend([
        "--chip", "esp32s3",
        "merge_bin",
        "-o", factory_out,
        "--flash_mode", flash_mode,
        "--flash_freq", flash_freq_str,
        "--flash_size", flash_size,
    ])
    cmd.extend(flash_images)

    print(f"[merge_bin] Generating factory image ({flash_size}, {flash_mode}@{flash_freq_str})...")
    result = subprocess.run(cmd, capture_output=True, text=True)
    if result.returncode != 0:
        print(f"[merge_bin] ERROR: esptool merge_bin failed:\n{result.stdout}\n{result.stderr}")
        env.Exit(1)

    ota_kb = os.path.getsize(ota_out) / 1024.0
    fac_kb = os.path.getsize(factory_out) / 1024.0
    print(f"[merge_bin] OTA binary:     {ota_out} ({ota_kb:.1f} KB)")
    print(f"[merge_bin] Factory binary: {factory_out} ({fac_kb:.1f} KB)")


env.AddPostAction("$BUILD_DIR/${PROGNAME}.bin", merge_factory_bin)
