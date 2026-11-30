"""
Post-build PlatformIO script for MYNOVA-SmartPower v2.2 (True 3-Partition Immortal Boot).
Emits:
  1. Unified 3-partition Factory merged binary:
       0x000000  custom GPIO4-hold DIO bootloader (from rescue/)
       0x008000  3-partition table (partitions.bin)
       0x00e000  boot_app0.bin (ota_seq=1 -> boots app0 directly on first boot)
       0x010000  immutable factory Rescue firmware (from rescue/)
       0x150000  main Arduino application firmware (app0 / ota_0)
     -> .pio/build/<env>/mynova_v2_<env>_factory.bin
  2. Cleanly named OTA firmware binary (app0/app1 slot image only)
     -> .pio/build/<env>/mynova_v2_<env>_ota.bin
"""

import os
import shutil
import struct
import subprocess
import sys
import zlib

Import("env")

ESP_IMAGE_MAGIC = 0xE9
ESP_APP_DESC_MAGIC = 0xABCD5432
ESP32S3_CHIP_ID = 9
FLASH_MODE_DIO = 0x02
BOOTLOADER_MAX_SIZE = 0x8000
PARTITION_TABLE_OFFSET = 0x8000
PARTITION_TABLE_MAX_SIZE = 0x1000
PARTITION_MAGIC = 0x50AA
APP_DESC_OFFSET = 32  # sizeof(esp_image_header_t)=24 + sizeof(esp_image_segment_header_t)=8
BOOTLOADER_FACTORY_RESET_MARKER = b"Detect a condition of the factory reset"

ENV_MAP = {
    "esp32s3_8mb": {
        "rescue_env": "esp32s3_rescue_8mb",
        "flash_size": "8MB",
        "spi_size_nibble": 3,
        "expected_app0_size": 0x350000,
    },
    "esp32s3_16mb": {
        "rescue_env": "esp32s3_rescue_16mb",
        "flash_size": "16MB",
        "spi_size_nibble": 4,
        "expected_app0_size": 0x750000,
    },
}

TYPE_NAME_MAP = {
    "app": 0x00,
    "data": 0x01,
}

SUBTYPE_NAME_MAP = {
    "factory": 0x00,
    "ota_0": 0x10,
    "ota_1": 0x11,
    "ota": 0x00,
    "nvs": 0x02,
    "coredump": 0x03,
}


def _fail(env, msg):
    print(f"[merge_bin] ERROR: {msg}")
    env.Exit(1)


def _parse_size(token):
    s = token.strip()
    if s.lower().startswith("0x"):
        return int(s, 16)
    if s[-1:].upper() == "K":
        return int(s[:-1], 0) * 1024
    if s[-1:].upper() == "M":
        return int(s[:-1], 0) * 1024 * 1024
    return int(s, 0)


def _parse_partitions_csv(csv_path):
    entries = {}
    with open(csv_path, "r", encoding="utf-8") as fh:
        for raw_line in fh:
            line = raw_line.strip()
            if not line or line.startswith("#"):
                continue
            parts = [p.strip() for p in line.split(",")]
            if len(parts) < 5:
                continue
            name, ptype, subtype, offset_s, size_s = parts[:5]
            entries[name] = {
                "name": name,
                "type": ptype.lower(),
                "subtype": subtype.lower(),
                "offset": _parse_size(offset_s),
                "size": _parse_size(size_s),
            }
    return entries


def _parse_partitions_bin(bin_data):
    entries = {}
    for pos in range(0, len(bin_data), 32):
        rec = bin_data[pos : pos + 32]
        if len(rec) < 32:
            break
        magic = struct.unpack_from("<H", rec, 0)[0]
        if magic == 0xEBEB or magic == 0xFFFF:
            break
        if magic != PARTITION_MAGIC:
            raise ValueError(f"unexpected partition record magic 0x{magic:04X} at +0x{pos:X}")
        ptype, subtype, offset, size = struct.unpack_from("<BBII", rec, 2)
        name = rec[12:28].split(b"\x00", 1)[0].decode("ascii", errors="replace")
        entries[name] = {
            "name": name,
            "type_id": ptype,
            "subtype_id": subtype,
            "offset": offset,
            "size": size,
        }
    return entries


def _validate_partition_table(env, csv_path, partitions_bin_path, expected_app0_size):
    if not os.path.exists(csv_path):
        _fail(env, f"partition CSV not found: {csv_path}")
    if not os.path.exists(partitions_bin_path):
        _fail(env, f"partitions.bin not found: {partitions_bin_path}")

    csv_parts = _parse_partitions_csv(csv_path)
    required = {
        "nvs": ("data", "nvs", 0x9000, 0x5000),
        "otadata": ("data", "ota", 0xE000, 0x2000),
        "factory": ("app", "factory", 0x10000, 0x140000),
        "app0": ("app", "ota_0", 0x150000, expected_app0_size),
        "app1": ("app", "ota_1", 0x150000 + expected_app0_size, expected_app0_size),
    }
    for name, (exp_type, exp_sub, exp_off, exp_sz) in required.items():
        if name not in csv_parts:
            _fail(env, f"partition '{name}' missing from {csv_path}")
        p = csv_parts[name]
        if (p["type"], p["subtype"], p["offset"], p["size"]) != (exp_type, exp_sub, exp_off, exp_sz):
            _fail(
                env,
                f"partition '{name}' mismatch in {csv_path}: "
                f"got ({p['type']}, {p['subtype']}, 0x{p['offset']:X}, 0x{p['size']:X}), "
                f"expected ({exp_type}, {exp_sub}, 0x{exp_off:X}, 0x{exp_sz:X})",
            )

    with open(partitions_bin_path, "rb") as fh:
        pbin = fh.read()
    if len(pbin) == 0 or len(pbin) > PARTITION_TABLE_MAX_SIZE:
        _fail(env, f"partitions.bin invalid size: {len(pbin)} B (max {PARTITION_TABLE_MAX_SIZE} B)")
    try:
        bin_parts = _parse_partitions_bin(pbin)
    except ValueError as exc:
        _fail(env, f"partitions.bin parse error: {exc}")

    for name, csv_p in csv_parts.items():
        if name not in bin_parts:
            _fail(env, f"partition '{name}' present in CSV but missing in partitions.bin")
        bp = bin_parts[name]
        exp_tid = TYPE_NAME_MAP.get(csv_p["type"])
        exp_sid = SUBTYPE_NAME_MAP.get(csv_p["subtype"])
        if bp["offset"] != csv_p["offset"] or bp["size"] != csv_p["size"]:
            _fail(
                env,
                f"partitions.bin offset/size mismatch for '{name}': "
                f"bin=(0x{bp['offset']:X}, 0x{bp['size']:X}) vs csv=(0x{csv_p['offset']:X}, 0x{csv_p['size']:X})",
            )
        if exp_tid is not None and bp["type_id"] != exp_tid:
            _fail(env, f"partitions.bin type mismatch for '{name}': 0x{bp['type_id']:02X} != 0x{exp_tid:02X}")
        if exp_sid is not None and bp["subtype_id"] != exp_sid:
            _fail(env, f"partitions.bin subtype mismatch for '{name}': 0x{bp['subtype_id']:02X} != 0x{exp_sid:02X}")

    return csv_parts, pbin


def _validate_bootloader_bytes(env, label, data, expected_spi_size):
    if len(data) < 24 or len(data) > BOOTLOADER_MAX_SIZE:
        _fail(env, f"{label}: invalid size {len(data)} B (must be 24..{BOOTLOADER_MAX_SIZE} B)")
    magic, _, mode, size_freq = struct.unpack_from("<BBBB", data, 0)
    spi_size = (size_freq >> 4) & 0x0F
    chip_id = struct.unpack_from("<H", data, 12)[0]
    if magic != ESP_IMAGE_MAGIC:
        _fail(env, f"{label}: bad image magic 0x{magic:02X} (expected 0xE9)")
    if mode != FLASH_MODE_DIO:
        _fail(env, f"{label}: flash mode 0x{mode:02X} is not DIO (expected 0x02)")
    if spi_size != expected_spi_size:
        _fail(env, f"{label}: spi_size nibble {spi_size} != expected {expected_spi_size}")
    if chip_id != ESP32S3_CHIP_ID:
        _fail(env, f"{label}: chip_id {chip_id} != ESP32-S3 ({ESP32S3_CHIP_ID})")
    if BOOTLOADER_FACTORY_RESET_MARKER not in data:
        _fail(env, f"{label}: missing custom GPIO4 factory-reset marker string")


def _validate_boot_app0_bytes(env, label, data, max_size):
    if len(data) < 32 or len(data) > max_size:
        _fail(env, f"{label}: invalid size {len(data)} B (must be 32..{max_size} B)")
    ota_seq = struct.unpack_from("<I", data, 0)[0]
    stored_crc = struct.unpack_from("<I", data, 28)[0]
    calc_crc = zlib.crc32(data[:4], 0xFFFFFFFF) & 0xFFFFFFFF
    if ota_seq != 1:
        _fail(env, f"{label}: ota_seq={ota_seq} (expected 1 so fresh flash boots app0 @ 0x150000)")
    if stored_crc != calc_crc:
        _fail(env, f"{label}: CRC mismatch 0x{stored_crc:08X} != 0x{calc_crc:08X}")


def _validate_app_bytes(env, label, data, expected_spi_size, max_size):
    if len(data) < APP_DESC_OFFSET + 4:
        _fail(env, f"{label}: image too small ({len(data)} B)")
    if len(data) > max_size:
        _fail(env, f"{label}: image size {len(data)} B exceeds slot size 0x{max_size:X} ({max_size} B)")
    magic, _, _, size_freq = struct.unpack_from("<BBBB", data, 0)
    spi_size = (size_freq >> 4) & 0x0F
    chip_id = struct.unpack_from("<H", data, 12)[0]
    app_magic = struct.unpack_from("<I", data, APP_DESC_OFFSET)[0]
    if magic != ESP_IMAGE_MAGIC:
        _fail(env, f"{label}: bad image magic 0x{magic:02X} (expected 0xE9)")
    if chip_id != ESP32S3_CHIP_ID:
        _fail(env, f"{label}: chip_id {chip_id} != ESP32-S3 ({ESP32S3_CHIP_ID})")
    if spi_size != expected_spi_size:
        _fail(env, f"{label}: spi_size nibble {spi_size} != expected {expected_spi_size}")
    if app_magic != ESP_APP_DESC_MAGIC:
        _fail(env, f"{label}: missing esp_app_desc magic 0x{app_magic:08X} (expected 0xABCD5432)")


def _ensure_rescue_binaries(env, project_dir, rescue_env):
    rescue_dir = os.path.join(project_dir, "rescue")
    if not os.path.isdir(rescue_dir):
        _fail(env, f"rescue subproject directory not found: {rescue_dir}")

    rescue_build_dir = os.path.join(rescue_dir, ".pio", "build", rescue_env)
    rescue_bootloader = os.path.join(rescue_build_dir, "bootloader.bin")
    rescue_firmware = os.path.join(rescue_build_dir, "firmware.bin")

    if not (os.path.exists(rescue_bootloader) and os.path.exists(rescue_firmware)):
        print(f"[merge_bin] Rescue binaries missing for {rescue_env}; building rescue/ subproject...")
        try:
            subprocess.run(
                [sys.executable, "-m", "platformio", "run", "-d", rescue_dir, "-e", rescue_env],
                check=True,
            )
        except subprocess.CalledProcessError as exc:
            _fail(env, f"automatic rescue build failed (exit {exc.returncode}) for {rescue_env}")

    if not os.path.exists(rescue_bootloader):
        _fail(env, f"rescue bootloader missing after build: {rescue_bootloader}")
    if not os.path.exists(rescue_firmware):
        _fail(env, f"rescue firmware missing after build: {rescue_firmware}")

    return rescue_bootloader, rescue_firmware


def merge_factory_bin(source, target, env):
    project_dir = env.subst("$PROJECT_DIR")
    build_dir = env.subst("$BUILD_DIR")
    pioenv = env.subst("$PIOENV")
    firmware_bin = str(target[0])

    if pioenv not in ENV_MAP:
        _fail(env, f"unsupported PlatformIO environment '{pioenv}' (expected one of {sorted(ENV_MAP.keys())})")

    spec = ENV_MAP[pioenv]
    rescue_env = spec["rescue_env"]
    expected_spi_size = spec["spi_size_nibble"]
    expected_app0_size = spec["expected_app0_size"]

    if not os.path.exists(firmware_bin):
        _fail(env, f"main firmware binary not found: {firmware_bin}")

    # 1. Confirm PlatformIO's ESP32_APP_OFFSET resolves to app0 (0x150000)
    raw_app_offset = str(env.subst("$ESP32_APP_OFFSET") or env.get("ESP32_APP_OFFSET", "")).strip()
    try:
        pio_app_offset = int(raw_app_offset, 0)
    except ValueError:
        pio_app_offset = -1
    if pio_app_offset != 0x150000:
        _fail(env, f"PlatformIO ESP32_APP_OFFSET is '{raw_app_offset}', expected 0x150000 (app0)")
    print(f"[merge_bin] Verified PlatformIO ESP32_APP_OFFSET = 0x{pio_app_offset:06X}")

    # 2. Locate partitions.bin and boot_app0.bin from FLASH_EXTRA_IMAGES
    extra_images = env.get("FLASH_EXTRA_IMAGES", [])
    if not extra_images:
        _fail(env, "FLASH_EXTRA_IMAGES is empty; cannot locate partitions.bin and boot_app0.bin")

    partitions_bin = None
    boot_app0_bin = None
    for offset, img_path in extra_images:
        resolved = env.subst(str(img_path))
        try:
            off_int = int(str(offset), 0)
        except ValueError:
            off_int = -1
        base = os.path.basename(resolved).lower()
        if off_int == PARTITION_TABLE_OFFSET or base == "partitions.bin":
            partitions_bin = resolved
        elif off_int == 0xE000 or base == "boot_app0.bin":
            boot_app0_bin = resolved

    if not partitions_bin:
        candidate = os.path.join(build_dir, "partitions.bin")
        if os.path.exists(candidate):
            partitions_bin = candidate
    if not partitions_bin or not os.path.exists(partitions_bin):
        _fail(env, f"partitions.bin not found in FLASH_EXTRA_IMAGES or {build_dir}")
    if not boot_app0_bin or not os.path.exists(boot_app0_bin):
        _fail(env, "boot_app0.bin not found in FLASH_EXTRA_IMAGES")

    # 3. Validate partition table CSV & compiled partitions.bin
    board = env.BoardConfig()
    csv_rel = env.subst("$PARTITIONS_TABLE_CSV") or board.get("build.partitions", "")
    csv_path = csv_rel if os.path.isabs(csv_rel) else os.path.join(project_dir, csv_rel)
    parts, pbin_bytes = _validate_partition_table(env, csv_path, partitions_bin, expected_app0_size)

    otadata_offset = parts["otadata"]["offset"]
    otadata_size = parts["otadata"]["size"]
    factory_offset = parts["factory"]["offset"]
    factory_size = parts["factory"]["size"]
    app0_offset = parts["app0"]["offset"]
    app0_size = parts["app0"]["size"]

    # 4. Ensure rescue/ subproject custom bootloader + factory rescue firmware exist
    rescue_bootloader, rescue_firmware = _ensure_rescue_binaries(env, project_dir, rescue_env)

    # 5. Validate all component images prior to merging
    with open(rescue_bootloader, "rb") as fh:
        bl_bytes = fh.read()
    _validate_bootloader_bytes(env, "rescue bootloader.bin", bl_bytes, expected_spi_size)

    with open(boot_app0_bin, "rb") as fh:
        b0_bytes = fh.read()
    _validate_boot_app0_bytes(env, "boot_app0.bin", b0_bytes, otadata_size)

    with open(rescue_firmware, "rb") as fh:
        rfw_bytes = fh.read()
    _validate_app_bytes(env, "rescue firmware.bin", rfw_bytes, expected_spi_size, factory_size)

    with open(firmware_bin, "rb") as fh:
        mfw_bytes = fh.read()
    _validate_app_bytes(env, "main firmware.bin", mfw_bytes, expected_spi_size, app0_size)

    # 6. Copy OTA binary with descriptive name and verify
    ota_out = os.path.join(build_dir, f"mynova_v2_{pioenv}_ota.bin")
    factory_out = os.path.join(build_dir, f"mynova_v2_{pioenv}_factory.bin")
    shutil.copy2(firmware_bin, ota_out)

    # 7. Assemble unified 3-partition Immortal Boot factory binary via esptool merge_bin
    platform = env.PioPlatform()
    esptool_dir = platform.get_package_dir("tool-esptoolpy")
    esptool_py = os.path.join(esptool_dir, "esptool.py") if esptool_dir else None

    flash_mode = "dio"  # Match custom GPIO4-hold 2nd-stage bootloader (ROM loads in DIO)
    flash_freq = board.get("build.f_flash", "80000000L")
    if str(flash_freq).startswith("80"):
        flash_freq_str = "80m"
    elif str(flash_freq).startswith("40"):
        flash_freq_str = "40m"
    else:
        flash_freq_str = "80m"
    flash_size = board.get("upload.flash_size", spec["flash_size"])
    if flash_size != spec["flash_size"]:
        _fail(env, f"board flash_size '{flash_size}' != expected '{spec['flash_size']}' for {pioenv}")

    python_exe = env.subst("$PYTHONEXE") or sys.executable
    if esptool_py and os.path.exists(esptool_py):
        cmd = [python_exe, esptool_py]
    else:
        cmd = [python_exe, "-m", "esptool"]

    flash_images = [
        "0x0",
        rescue_bootloader,
        hex(PARTITION_TABLE_OFFSET),
        partitions_bin,
        hex(otadata_offset),
        boot_app0_bin,
        hex(factory_offset),
        rescue_firmware,
        hex(app0_offset),
        firmware_bin,
    ]

    cmd.extend([
        "--chip", "esp32s3",
        "merge_bin",
        "-o", factory_out,
        "--flash_mode", flash_mode,
        "--flash_freq", flash_freq_str,
        "--flash_size", flash_size,
    ])
    cmd.extend(flash_images)

    print(
        f"[merge_bin] Generating 3-partition Immortal Boot factory image "
        f"({flash_size}, {flash_mode}@{flash_freq_str}):"
    )
    print(f"[merge_bin]   0x000000 | {os.path.relpath(rescue_bootloader, project_dir)} ({len(bl_bytes)} B)")
    print(f"[merge_bin]   0x008000 | {os.path.relpath(partitions_bin, project_dir)} ({len(pbin_bytes)} B)")
    print(f"[merge_bin]   0x{otadata_offset:06X} | boot_app0.bin ({len(b0_bytes)} B, ota_seq=1)")
    print(f"[merge_bin]   0x{factory_offset:06X} | {os.path.relpath(rescue_firmware, project_dir)} ({len(rfw_bytes)} B)")
    print(f"[merge_bin]   0x{app0_offset:06X} | {os.path.relpath(firmware_bin, project_dir)} ({len(mfw_bytes)} B)")

    result = subprocess.run(cmd, capture_output=True, text=True)
    if result.returncode != 0:
        _fail(env, f"esptool merge_bin failed:\n{result.stdout}\n{result.stderr}")

    # 8. Post-merge verification on the final factory image
    with open(factory_out, "rb") as fh:
        merged = fh.read()

    if len(merged) < app0_offset + len(mfw_bytes):
        _fail(env, f"merged factory image truncated: {len(merged)} B < expected {app0_offset + len(mfw_bytes)} B")

    _validate_bootloader_bytes(env, "merged@0x0", merged[:BOOTLOADER_MAX_SIZE], expected_spi_size)

    if merged[PARTITION_TABLE_OFFSET : PARTITION_TABLE_OFFSET + len(pbin_bytes)] != pbin_bytes:
        _fail(env, "merged@0x8000 partition table bytes do not match partitions.bin")

    _validate_boot_app0_bytes(
        env,
        f"merged@0x{otadata_offset:X}",
        merged[otadata_offset : otadata_offset + otadata_size],
        otadata_size,
    )
    _validate_app_bytes(
        env,
        f"merged@0x{factory_offset:X}(factory)",
        merged[factory_offset : factory_offset + len(rfw_bytes)],
        expected_spi_size,
        factory_size,
    )
    _validate_app_bytes(
        env,
        f"merged@0x{app0_offset:X}(app0)",
        merged[app0_offset : app0_offset + len(mfw_bytes)],
        expected_spi_size,
        app0_size,
    )

    ota_kb = os.path.getsize(ota_out) / 1024.0
    fac_kb = os.path.getsize(factory_out) / 1024.0
    print(f"[merge_bin] OTA binary:     {ota_out} ({ota_kb:.1f} KB)")
    print(f"[merge_bin] Factory binary: {factory_out} ({fac_kb:.1f} KB)")


env.AddPostAction("$BUILD_DIR/${PROGNAME}.bin", merge_factory_bin)
