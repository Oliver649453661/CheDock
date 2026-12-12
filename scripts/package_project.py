"""Create a local source/offline-assets bundle. Never contacts GitHub or flashes a board.

Only an explicit file list is exported. secrets.h and compiled firmware are excluded;
the sole allowed .bin is the checked animation-data pack. Uses the standard library.
"""
from __future__ import annotations
import argparse
import hashlib
import json
import lzma
from pathlib import Path, PurePosixPath
import re
import struct
import zipfile
import zlib

ROOT = Path(__file__).resolve().parents[1]
PROJECT = "CheDock"
VERSION = "v1.0.1"
BASE_FILES = (
    "README.md", "CheDock_Architecture_Guide.md", "LICENSE", ".gitignore", ".gitattributes", "ASSET_LICENSE.txt",
    "actions.json", "partitions.csv", "requirements-assets.txt", "secrets.example.h",
    "src/core/event_bus.h", "src/core/lzma_stream.h",
    "src/pet/pet_assets.h", "src/pet/pet_display.h", "src/pet/pet_hud.h",
    "src/pet/pet_render.h", "src/pet/pet_balance.h", "src/pet/pet_engine.h",
    "src/bridge/ncm_device_win11.c", "src/bridge/ncm_device_win11.h",
    "src/bridge/ncm_netif.cpp", "src/bridge/ncm_recovery.h",
    "src/bridge/bridge_state.h", "src/bridge/bridge_net.h", "src/bridge/usb_print_bridge.h",
    "src/bridge/bridge_raw.h", "src/bridge/bridge_spool.h", "src/bridge/bridge_ipp.h",
    "src/bridge/bridge_relay.h", "src/bridge/bridge_web.h", "src/bridge/printer_discovery.h",
    "CheDock.ino", "build.ps1",
    "scripts/build_pet_assets.py", "scripts/package_project.py", "scripts/verify_device.ps1",
    "scripts/bench_bridge.ps1", "scripts/BridgeBench.cs", "scripts/setup_windows_printer_port.ps1",
    "scripts/update_app.ps1", "scripts/bridge_http.ps1", "scripts/verify_bridge_streams.ps1",
    "scripts/verify_windows_queue.ps1", "tests/ncm_recovery.cpp",
    "generated/pet-assets.bin", "generated/asset-report.json",
    "docs/images/action-contact-sheet.png",
    "docs/validation/device-validation-v9_0.json", "docs/validation/bridge-benchmark-v9_0.json",
    "docs/validation/bridge-streams.json", "docs/validation/usb-recovery.json", "docs/validation/usb-throughput.json",
)


def sha256(data):
    return hashlib.sha256(data).hexdigest()


def validate_assets(files, catalog):
    pack = files["generated/pet-assets.bin"]
    report = json.loads(files["generated/asset-report.json"])
    (magic, version, width, height, action_count, frame_count, length, crc,
     dict_size, lzma_props, palette_max, _flags, _) = struct.unpack("<8s11I12s", pack[:64])
    if (magic, version, width, height, action_count, frame_count) != (b"PETLZMA9", 9, 128, 148, 30, 3600):
        raise ValueError("Unexpected animation-pack format/dimensions/counts")
    if length != len(pack) or len(pack) > 0xE60000 or (zlib.crc32(pack[64:]) & 0xFFFFFFFF) != crc:
        raise ValueError("Animation-pack length or CRC mismatch")
    if sha256(pack) != report["pack_sha256"]:
        raise ValueError("Animation pack does not match asset-report.json")
    header = files["src/pet/pet_assets.h"].decode("utf-8")
    frames = re.findall(r"\{(\d+),\s*0x([0-9A-F]+)u\}", header)
    if len(frames) != frame_count:
        raise ValueError("Frame-index count does not match the asset pack")
    actions = re.findall(
        r'\{"([a-z0-9_]+)",\s*"[^"]*",\s*(\d+)u,\s*(\d+)u,\s*(\d+)u,\s*0x([0-9A-F]+)u,\s*(\d+),\s*(\d+),\s*(\d+)u,\s*(\d+),\s*(\d+),\s*(\d+),\s*(\d+),\s*(\d+)\}',
        header,
    )
    if len(actions) != action_count:
        raise ValueError("Action-index count does not match the asset pack")
    val_filters = [{"id": lzma.FILTER_LZMA1, "dict_size": dict_size, "lc": lzma_props % 9, "lp": (lzma_props // 9) % 5, "pb": lzma_props // 45}]
    for (_aid, pal_off, st_off, st_len, st_crc, first_f, fcount, _dur, pcount, _x, _y, cw, ch) in actions:
        pal_off, st_off, st_len = int(pal_off), int(st_off), int(st_len)
        first_f, fcount, pcount, cw, ch = int(first_f), int(fcount), int(pcount), int(cw), int(ch)
        if pal_off < 64 or pal_off + pcount * 2 != st_off or st_off + st_len > len(pack):
            raise ValueError("Invalid action boundary")
        comp = pack[st_off:st_off + st_len]
        if (zlib.crc32(comp) & 0xFFFFFFFF) != int(st_crc, 16):
            raise ValueError("Action stream CRC failed")
        raw = lzma.decompress(comp, format=lzma.FORMAT_RAW, filters=val_filters)
        fbytes = cw * ch
        if len(raw) != fbytes * fcount:
            raise ValueError("Decompressed frame length mismatch")
        for k in range(fcount):
            delay, expected_crc = frames[first_f + k]
            if int(delay) <= 0 or (zlib.crc32(raw[k * fbytes:(k + 1) * fbytes]) & 0xFFFFFFFF) != int(expected_crc, 16):
                raise ValueError("Frame reconstruction/CRC failed")
    if [entry["id"] for entry in catalog["actions"]] != [row[0] for row in actions]:
        raise ValueError("Action catalog and firmware index disagree")
    source_count = 0
    for action in catalog["actions"]:
        data = files.get(f"assets/pc2005/{action['id']}.webm")
        if data is None:
            continue
        source_count += 1
        digest = hashlib.sha1(b"blob " + str(len(data)).encode() + b"\0" + data).hexdigest()
        if digest != action["webm"]["sha"]:
            raise ValueError("Source asset hash mismatch: " + action["id"])
    if source_count not in (0, action_count):
        raise ValueError("Partial WebM cache. Rebuild the source set or package from a clean checkout.")
    proof = json.loads(files["docs/validation/device-validation-v9_0.json"].decode("utf-8-sig"))
    if (proof["result"] != "PASS" or proof["asset_pack_sha256"] != report["pack_sha256"]
            or proof["actions"] != action_count or proof["rendered_frames"] != frame_count):
        raise ValueError("Device-validation record belongs to a different asset pack")
    bench = json.loads(files["docs/validation/bridge-benchmark-v9_0.json"].decode("utf-8-sig"))
    if bench["result"] != "PASS" or bench.get("failures"):
        raise ValueError("Bridge-benchmark validation record did not pass")
    streams = json.loads(files["docs/validation/bridge-streams.json"])
    recovery = json.loads(files["docs/validation/usb-recovery.json"])
    throughput = json.loads(files["docs/validation/usb-throughput.json"])
    if streams["result"] != "PASS" or not streams["restored"] or set(streams["cases"].values()) != {"PASS"}:
        raise ValueError("USB stream test or printer restoration failed")
    if not streams.get("build_id") or len({streams["build_id"], proof.get("build_id"),
                                          bench["preflight"]["build_id"], recovery["build_id"],
                                          throughput["build_id"]}) != 1:
        raise ValueError("USB validation records belong to different builds")
    if proof["dma_windows_completed"] < proof["dma_windows_minimum"] or proof["dma_splits_completed"] < proof["dma_splits_minimum"]:
        raise ValueError("Incomplete display DMA validation")
    return dict(actions=action_count, frames=frame_count, original_webm_files=source_count,
                pack_sha256=report["pack_sha256"], codec="PETLZMA9", palette_colors=palette_max,
                frame_checksums="PASS", source_checksums="PASS" if source_count else "NOT_INCLUDED", device_record="PASS",
                bridge_record=bench["result"], stream_record=streams["result"],
                separate_stress_result=recovery["stress"]["overall_result"],
                recovery_record="docs/validation/usb-recovery.json")


def scan_credentials(files, reference):
    known = []
    if reference and reference.exists():
        # Credentials are compared only in memory; never printed or included in a manifest.
        content = reference.read_text(encoding="utf-8-sig")
        for match in re.finditer(r'^\s*#define\s+(\w+)\s+("(?:[^"\\]|\\.)*")', content, re.M):
            name, quoted = match.groups()
            try:
                value = json.loads(quoted)
            except json.JSONDecodeError:
                value = quoted[1:-1]
            if value and not value.startswith("YOUR_"):
                # Short SSIDs can collide with binary data; compare their quoted form.
                known.append((name, (value if len(value) >= 6 else quoted).encode("utf-8")))
    patterns = (
        re.compile(rb"sk-[A-Za-z0-9_-]{20,}"),
        re.compile(rb"gh[pousr]_[A-Za-z0-9]{20,}"),
        re.compile(rb"-----BEGIN (?:RSA |EC |OPENSSH )?PRIVATE KEY-----"),
    )
    for name, data in files.items():
        parts = PurePosixPath(name).parts
        if ".." in parts or name.startswith("/") or ".build" in parts or PurePosixPath(name).name == "secrets.h":
            raise ValueError("Forbidden package path: " + name)
        if PurePosixPath(name).suffix in (".elf", ".map", ".o", ".pyc"):
            raise ValueError("Compiled/debug file must not be packaged: " + name)
        if name.endswith(".bin") and name != "generated/pet-assets.bin":
            raise ValueError("Firmware binary must not be packaged: " + name)
        for symbol, needle in known:
            if needle in data:
                raise ValueError(f"Local credential ({symbol}) found in package file: {name}")
        if any(pattern.search(data) for pattern in patterns):
            raise ValueError("Credential-like content found in package file: " + name)
    return dict(result="PASS", known_credential_symbols_checked=sorted(n for n, _ in known),
                private_configuration_included=False, compiled_firmware_included=False)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, default=ROOT / "dist" / f"{PROJECT}-{VERSION}.zip")
    parser.add_argument("--export-dir", type=Path, help="Also create a clean local project folder; destination must not exist")
    parser.add_argument("--secrets-reference", type=Path, default=ROOT / "secrets.h", help="Optional local file for in-memory leak checks; never copied")
    args = parser.parse_args()
    output = args.output.resolve()
    if output.exists() or output.with_suffix(output.suffix + ".sha256").exists():
        raise ValueError("Archive/checksum already exists; choose a new output name")
    export = args.export_dir.resolve() if args.export_dir else None
    if export and export.exists():
        raise ValueError("Export destination already exists; choose a new folder")

    catalog = json.loads((ROOT / "actions.json").read_text(encoding="utf-8"))
    paths = list(BASE_FILES)
    for action in catalog["actions"]:
        if not re.fullmatch(r"[a-z0-9_]+", action["id"]):
            raise ValueError("Unsafe action ID")
        # A Git checkout includes the complete animation pack; raw source clips
        # are optional and are never fetched while packaging.
        clip = f"assets/pc2005/{action['id']}.webm"
        if (ROOT / clip).is_file():
            paths.append(clip)
    files = {name: (ROOT / name).read_bytes() for name in paths}
    assets = validate_assets(files, catalog)
    security = scan_credentials(files, args.secrets_reference)
    manifest = dict(project=PROJECT, version=VERSION, scope="local source and offline assets; no GitHub operations",
                    file_count=len(files), uncompressed_bytes=sum(map(len, files.values())),
                    validation=assets, credential_scan=security,
                    files=[dict(path=name, bytes=len(data), sha256=sha256(data)) for name, data in sorted(files.items())])
    files["PACKAGE_MANIFEST.json"] = json.dumps(manifest, ensure_ascii=False, indent=2).encode("utf-8")
    if export:
        export.mkdir(parents=True)
        for name, data in files.items():
            destination = (export / name).resolve()
            if not destination.is_relative_to(export):
                raise ValueError("Export path escaped destination")
            destination.parent.mkdir(parents=True, exist_ok=True)
            destination.write_bytes(data)
    output.parent.mkdir(parents=True, exist_ok=True)
    with zipfile.ZipFile(output, "w", zipfile.ZIP_DEFLATED, compresslevel=6) as archive:
        for name, data in sorted(files.items()):
            archive.writestr(f"{PROJECT}/{name}", data)
    with zipfile.ZipFile(output) as archive:
        if archive.testzip() is not None or len(archive.namelist()) != len(files):
            raise ValueError("ZIP integrity verification failed")
        for name, original in files.items():
            if sha256(archive.read(f"{PROJECT}/{name}")) != sha256(original):
                raise ValueError("ZIP readback mismatch: " + name)
    checksum = sha256(output.read_bytes())
    output.with_suffix(output.suffix + ".sha256").write_text(f"{checksum}  {output.name}\n", encoding="ascii")
    print(json.dumps(dict(result="PASS", archive=str(output), export_dir=str(export) if export else None,
                          file_count=len(files), archive_bytes=output.stat().st_size, sha256=checksum,
                          assets=assets, credential_scan=security), ensure_ascii=False, indent=2))


if __name__ == "__main__":
    main()
