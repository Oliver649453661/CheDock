"""Build a bounded, checksummed LZMA1 palette animation pack from the 30 licensed WebM clips.

v8.0 crisp pipeline:
- Composite 640x360 VP9 RGBA onto pure black at source resolution before downscaling
  (eliminates straight-alpha fringing).
- Downscale with floating-point Lanczos-3 over the shared 128x148 camera window
  (replaces non-antialiased AFFINE BICUBIC).
- Apply edge-only UnsharpMask to restore crisp 1px anime linework without flat-area grain.
- Quantize each action to an optimal perceptual-weighted k-means RGB565 palette (0 = black),
  apply sub-RGB565-step temporal shimmer damping, crop to the action's active bbox, and
  compress all 120 frames as a continuous 32KB-dict LZMA1 stream (zero JPEG ringing or 4:2:0 blur).
"""
from __future__ import annotations
import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
import lzma
import math
from pathlib import Path
import struct
import time
from urllib.parse import quote
from urllib.request import Request, urlopen
import zlib

import imageio_ffmpeg
import numpy as np
from PIL import Image, ImageDraw, ImageFilter, ImageFont

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / "assets" / "pc2005"
OUT = ROOT / "generated"
WIDTH, HEIGHT, FPS = 128, 148, 12
SCREEN_Y = 12
# All source clips share a 640x360 stage. Do not fit separate prop bounding boxes.
# The standing character is ~132 px tall; source feet y=330 land at screen y=158.
CAMERA_SCALE = 0.48
SOURCE_ANCHOR = (320.0, 330.0)
TARGET_ANCHOR = (64.0, 146.0)
PACK_LIMIT = 0xE60000
MAGIC = b"PETLZMA9"
FORMAT_VERSION = 9
LZMA_DICT_SIZE = 32768
LZMA_LC, LZMA_LP, LZMA_PB = 3, 0, 0
LZMA_PROPS = (LZMA_PB * 5 + LZMA_LP) * 9 + LZMA_LC  # 3
PERCEPTUAL_WEIGHTS_F = np.array([2.0, 4.0, 3.0], dtype=np.float32)
PERCEPTUAL_WEIGHTS_I = np.array([2, 4, 3], dtype=np.int32)


def rgb_to_rgb565(arr: np.ndarray) -> np.ndarray:
    r = (arr[..., 0].astype(np.uint16) & 0xF8) << 8
    g = (arr[..., 1].astype(np.uint16) & 0xFC) << 3
    b = arr[..., 2].astype(np.uint16) >> 3
    return r | g | b


def rgb565_to_rgb888(u16: np.ndarray) -> np.ndarray:
    r = ((u16 >> 11) & 0x1F) * 255 // 31
    g = ((u16 >> 5) & 0x3F) * 255 // 63
    b = (u16 & 0x1F) * 255 // 31
    return np.stack([r, g, b], axis=-1).astype(np.uint8)


def download(action: dict) -> Path:
    entry = action["webm"]
    path = SOURCE / (action["id"] + ".webm")
    if path.exists():
        data = path.read_bytes()
        if hashlib.sha1(b"blob " + str(len(data)).encode() + b"\0" + data).hexdigest() == entry["sha"]:
            return path
    error = None
    for attempt in range(4):
        try:
            url = "https://raw.githubusercontent.com/PC2005-cloud/dsh-pet/main/" + quote(entry["path"])
            with urlopen(Request(url, headers={"User-Agent": "ESP32-personal-pet-import"}), timeout=45) as response:
                data = response.read()
            digest = hashlib.sha1(b"blob " + str(len(data)).encode() + b"\0" + data).hexdigest()
            if digest != entry["sha"]:
                raise ValueError("Upstream asset changed: " + entry["path"])
            path.write_bytes(data)
            return path
        except Exception as exc:
            error = exc
            time.sleep(attempt + 1)
    raise RuntimeError(f"Could not fetch {action['id']}: {error}")


def decode_clip(path: Path, sharpen_percent: int, sharpen_threshold: int):
    reader = imageio_ffmpeg.read_frames(
        str(path), pix_fmt="rgba", bits_per_pixel=32,
        input_params=["-c:v", "libvpx-vp9"],
        output_params=["-vf", f"fps={FPS}", "-threads", "1"],
    )
    meta = next(reader)
    if tuple(meta["size"]) != (640, 360):
        raise ValueError("Source stage must be 640x360 for the shared camera")

    left = SOURCE_ANCHOR[0] - TARGET_ANCHOR[0] / CAMERA_SCALE
    top = SOURCE_ANCHOR[1] - TARGET_ANCHOR[1] / CAMERA_SCALE
    right = left + WIDTH / CAMERA_SCALE
    bottom = top + HEIGHT / CAMERA_SCALE
    box = (left, top, right, bottom)
    black_bg = Image.new("RGBA", meta["size"], (0, 0, 0, 255))
    sharpen = (
        ImageFilter.UnsharpMask(radius=0.75, percent=sharpen_percent, threshold=sharpen_threshold)
        if sharpen_percent > 0 else None
    )

    output, boxes = [], []
    has_transparent = False
    for data in reader:
        frame = Image.frombytes("RGBA", meta["size"], data)
        alpha = frame.getchannel("A")
        if alpha.getextrema() != (255, 255):
            has_transparent = True
        b = alpha.point(lambda a: 255 if a >= 8 else 0).getbbox()
        if b:
            boxes.append(b)
        comp = Image.alpha_composite(black_bg, frame).convert("RGB")
        resized = comp.resize((WIDTH, HEIGHT), resample=Image.Resampling.LANCZOS, box=box)
        if sharpen is not None:
            resized = resized.filter(sharpen)
        output.append(resized)

    if not output or not boxes:
        raise ValueError(f"Empty/transparent clip: {path.name}")
    if not has_transparent:
        raise ValueError(f"Alpha was lost while decoding {path.name}")
    duration = round(meta["duration"] * 1000)
    if abs(len(output) / FPS * 1000 - duration) > 100:
        raise ValueError(f"Truncated clip: {path.name}, {len(output)} frames, {duration} ms")

    union = [min(b[0] for b in boxes), min(b[1] for b in boxes),
             max(b[2] for b in boxes), max(b[3] for b in boxes)]
    delays = [round((i + 1) * duration / len(output)) - round(i * duration / len(output))
              for i in range(len(output))]
    return output, delays, dict(
        source_size=meta["size"],
        source_fps=meta["fps"],
        source_content_bounds=union,
        camera_scale=CAMERA_SCALE,
        source_anchor=list(SOURCE_ANCHOR),
        target_anchor=list(TARGET_ANCHOR),
        source_window=[left, top, right, bottom],
        duration_ms=duration,
        frames=len(output),
    )


def build_refined_palette(frames: list[Image.Image], gt16_list: list[np.ndarray],
                          palette_size: int, kmeans_iters: int = 4) -> np.ndarray:
    fg_colors = palette_size - 1  # index 0 reserved for pure black (0x0000)
    sample_imgs = frames[::2]
    strip = Image.new("RGB", (WIDTH * len(sample_imgs), HEIGHT))
    for i, im in enumerate(sample_imgs):
        strip.paste(im, (i * WIDTH, 0))
    quant = strip.quantize(colors=fg_colors, method=Image.Quantize.FASTOCTREE, dither=Image.Dither.NONE)
    pal_raw = quant.getpalette()[: fg_colors * 3]
    centroids = np.array(pal_raw, dtype=np.float32).reshape(-1, 3)

    if kmeans_iters > 0:
        all_px = np.concatenate([g.ravel() for g in gt16_list])
        all_px = all_px[all_px != 0]
        uniq, counts = np.unique(all_px, return_counts=True)
        pts = rgb565_to_rgb888(uniq).astype(np.float32)
        weights = counts.astype(np.float32)
        for _ in range(kmeans_iters):
            assign = np.empty(len(pts), dtype=np.int32)
            for s in range(0, len(pts), 2048):
                diff = pts[s:s + 2048, None, :] - centroids[None, :, :]
                assign[s:s + 2048] = (diff * diff * PERCEPTUAL_WEIGHTS_F).sum(axis=2).argmin(axis=1)
            for k in range(len(centroids)):
                mask = assign == k
                if mask.any():
                    wk = weights[mask]
                    centroids[k] = (pts[mask] * wk[:, None]).sum(axis=0) / wk.sum()

    pal_rgb = np.clip(np.round(centroids), 0, 255).astype(np.uint8)
    luma = 0.299 * pal_rgb[:, 0] + 0.587 * pal_rgb[:, 1] + 0.114 * pal_rgb[:, 2]
    pal_rgb = pal_rgb[np.argsort(luma)]
    pal_rgb = np.vstack([np.zeros((1, 3), dtype=np.uint8), pal_rgb])
    return rgb_to_rgb565(pal_rgb)


def encode_action(index: int, action: dict, path: Path,
                  palette_size: int, sharpen_percent: int, sharpen_threshold: int,
                  deadband_sq: int, kmeans_iters: int) -> dict:
    frames, delays, meta = decode_clip(path, sharpen_percent, sharpen_threshold)
    gt16_list = [rgb_to_rgb565(np.asarray(f)) for f in frames]
    pal565 = build_refined_palette(frames, gt16_list, palette_size, kmeans_iters=kmeans_iters)
    pal888 = rgb565_to_rgb888(pal565).astype(np.int32)

    nz = np.zeros((HEIGHT, WIDTH), dtype=bool)
    for g in gt16_list:
        nz |= (g != 0)
    ys = np.where(nz.any(axis=1))[0]
    xs = np.where(nz.any(axis=0))[0]
    x0, x1 = int(xs[0]), int(xs[-1]) + 1
    y0, y1 = int(ys[0]), int(ys[-1]) + 1
    crop_w, crop_h = x1 - x0, y1 - y0

    raw_chunks = []
    frame_crcs = []
    maes, fg_maes, psnrs = [], [], []
    prev_idx = None
    mid_thumbnail = None

    for n, gt16 in enumerate(gt16_list):
        uniq, inv = np.unique(gt16.ravel(), return_inverse=True)
        uniq888 = rgb565_to_rgb888(uniq).astype(np.int32)
        diff = uniq888[:, None, :] - pal888[None, :, :]
        nearest = (diff * diff * PERCEPTUAL_WEIGHTS_I).sum(axis=2).argmin(axis=1).astype(np.uint8)
        nearest[uniq == 0] = 0
        idx_map = nearest[inv].reshape(HEIGHT, WIDTH)

        if deadband_sq > 0 and prev_idx is not None:
            gt888 = rgb565_to_rgb888(gt16).astype(np.int32)
            prev888 = pal888[prev_idx]
            dp = gt888 - prev888
            keep = ((dp * dp).sum(axis=2) <= deadband_sq) & ((gt16 == 0) == (prev_idx == 0))
            idx_map = np.where(keep, prev_idx, idx_map)

        prev_idx = idx_map
        crop_bytes = idx_map[y0:y1, x0:x1].tobytes()
        raw_chunks.append(crop_bytes)
        frame_crcs.append(zlib.crc32(crop_bytes) & 0xFFFFFFFF)

        rec16 = pal565[idx_map]
        gt_f = rgb565_to_rgb888(gt16).astype(np.float32)
        rec_f = rgb565_to_rgb888(rec16).astype(np.float32)
        adiff = np.abs(gt_f - rec_f)
        maes.append(float(adiff.mean()))
        fg_mask = (gt16 != 0) | (rec16 != 0)
        fg_maes.append(float(adiff[fg_mask].mean()) if fg_mask.any() else 0.0)
        mse = float(((gt_f - rec_f) ** 2).mean())
        psnrs.append(99.9 if mse == 0.0 else 10.0 * math.log10(255.0 * 255.0 / mse))

        if n == len(gt16_list) // 2:
            mid_thumbnail = Image.fromarray(rgb565_to_rgb888(rec16))

    raw_stream = b"".join(raw_chunks)
    lzma_filters = [{
        "id": lzma.FILTER_LZMA1,
        "dict_size": LZMA_DICT_SIZE,
        "lc": LZMA_LC,
        "lp": LZMA_LP,
        "pb": LZMA_PB,
        "preset": 9,
        "nice_len": 273,
    }]
    compressed = lzma.compress(raw_stream, format=lzma.FORMAT_RAW, filters=lzma_filters)
    pal_bytes = pal565.astype("<u2").tobytes()
    stream_crc = zlib.crc32(compressed) & 0xFFFFFFFF

    return dict(
        index=index,
        action=action,
        meta=meta,
        delays=delays,
        frame_crcs=frame_crcs,
        palette_count=len(pal565),
        pal_bytes=pal_bytes,
        compressed=compressed,
        stream_crc=stream_crc,
        crop=(x0, y0, crop_w, crop_h),
        mean_color_error=float(np.mean(maes)),
        fg_color_error=float(np.mean(fg_maes)),
        psnr_db=float(np.mean(psnrs)),
        thumbnail=mid_thumbnail,
    )


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--colors", type=int, default=120, help="Palette size per action incl. black (max 256)")
    parser.add_argument("--sharpen-percent", type=int, default=35, help="UnsharpMask percent (0 disables)")
    parser.add_argument("--sharpen-threshold", type=int, default=8, help="UnsharpMask edge threshold")
    parser.add_argument("--deadband-sq", type=int, default=120, help="Squared RGB888 temporal shimmer deadband")
    parser.add_argument("--kmeans-iters", type=int, default=4, help="Weighted k-means palette refinement iterations")
    parser.add_argument("--workers", type=int, default=6, help="Parallel worker threads")
    args = parser.parse_args()

    if not (16 <= args.colors <= 256):
        raise ValueError("--colors must be in [16, 256]")

    t0 = time.time()
    manifest = json.loads((ROOT / "actions.json").read_text(encoding="utf-8"))
    actions = manifest["actions"]
    if len(actions) != 30 or actions[0]["id"] != "lion":
        raise ValueError("Expected exactly 30 actions, with lion dance first")

    SOURCE.mkdir(parents=True, exist_ok=True)
    OUT.mkdir(exist_ok=True)
    with ThreadPoolExecutor(max_workers=4) as pool:
        paths = list(pool.map(download, actions))
    print(f"Verified {len(paths)} source WebM files", flush=True)

    def _job(pair):
        idx, (act, p) = pair
        res = encode_action(
            idx, act, p,
            palette_size=args.colors,
            sharpen_percent=args.sharpen_percent,
            sharpen_threshold=args.sharpen_threshold,
            deadband_sq=args.deadband_sq,
            kmeans_iters=args.kmeans_iters,
        )
        x0, y0, cw, ch = res["crop"]
        total_b = len(res["pal_bytes"]) + len(res["compressed"])
        print(
            f"{idx+1:02d}/30 {act['id']:<14} {len(res['delays'])}f {cw:3d}x{ch:3d} "
            f"{total_b:7d}B  FG_MAE={res['fg_color_error']:.2f}  PSNR={res['psnr_db']:.2f}dB",
            flush=True,
        )
        return res

    with ThreadPoolExecutor(max_workers=args.workers) as pool:
        results = list(pool.map(_job, enumerate(zip(actions, paths))))

    pack = bytearray(64)
    frame_records = []
    action_records = []
    report = []
    thumbnails = []

    for res in results:
        act = res["action"]
        x0, y0, cw, ch = res["crop"]
        first_frame = len(frame_records)
        pal_offset = len(pack)
        pack.extend(res["pal_bytes"])
        stream_offset = len(pack)
        pack.extend(res["compressed"])
        stream_len = len(res["compressed"])
        for delay, fcrc in zip(res["delays"], res["frame_crcs"]):
            frame_records.append((delay, fcrc))
        action_records.append((
            act, pal_offset, stream_offset, stream_len, res["stream_crc"],
            first_frame, len(res["delays"]), sum(res["delays"]),
            res["palette_count"], x0, y0, cw, ch,
        ))
        report.append(dict(
            index=res["index"],
            id=act["id"],
            name=act["name"],
            **res["meta"],
            crop_box=[x0, y0, cw, ch],
            palette_count=res["palette_count"],
            packed_bytes=len(res["pal_bytes"]) + stream_len,
            stream_bytes=stream_len,
            mean_color_error=res["mean_color_error"],
            fg_color_error=res["fg_color_error"],
            psnr_db=res["psnr_db"],
            source_sha=act["webm"]["sha"],
        ))
        thumbnails.append((act, res["thumbnail"]))

    if len(pack) > PACK_LIMIT:
        raise ValueError(
            f"Pack {len(pack)} bytes exceeds partition limit {PACK_LIMIT} bytes "
            f"(over by {len(pack) - PACK_LIMIT} B); adjust --colors or --deadband-sq."
        )

    pack_crc = zlib.crc32(pack[64:]) & 0xFFFFFFFF
    flags = (args.sharpen_percent & 0xFFFF) | ((args.deadband_sq & 0xFFFF) << 16)
    pack[:64] = struct.pack(
        "<8s11I12s",
        MAGIC,
        FORMAT_VERSION,
        WIDTH,
        HEIGHT,
        len(actions),
        len(frame_records),
        len(pack),
        pack_crc,
        LZMA_DICT_SIZE,
        LZMA_PROPS,
        args.colors,
        flags,
        bytes(12),
    )

    # Independent full readback validation: decompress all 30 LZMA1 streams and check all 3,600 frame CRCs.
    val_filters = [{
        "id": lzma.FILTER_LZMA1,
        "dict_size": LZMA_DICT_SIZE,
        "lc": LZMA_LC,
        "lp": LZMA_LP,
        "pb": LZMA_PB,
    }]
    for (_, pal_off, st_off, st_len, st_crc, first_f, fcount, _, pcount, x0, y0, cw, ch) in action_records:
        assert 64 <= pal_off and pal_off + pcount * 2 == st_off and st_off + st_len <= len(pack)
        comp_slice = bytes(pack[st_off:st_off + st_len])
        assert (zlib.crc32(comp_slice) & 0xFFFFFFFF) == st_crc
        decompressed = lzma.decompress(comp_slice, format=lzma.FORMAT_RAW, filters=val_filters)
        frame_bytes = cw * ch
        assert len(decompressed) == frame_bytes * fcount
        for k in range(fcount):
            delay, expected_crc = frame_records[first_f + k]
            assert delay > 0
            chunk = decompressed[k * frame_bytes:(k + 1) * frame_bytes]
            assert (zlib.crc32(chunk) & 0xFFFFFFFF) == expected_crc
            assert max(chunk) < pcount

    header = [
        "// Generated by scripts/build_pet_assets.py. Do not edit.",
        "#pragma once",
        "#include <stdint.h>",
        "struct PetFrame { uint16_t delayMs; uint32_t crc32; };",
        "struct PetAction {",
        "  const char* id; const char* name;",
        "  uint32_t paletteOffset; uint32_t streamOffset; uint32_t streamLength; uint32_t streamCrc32;",
        "  uint16_t firstFrame; uint16_t frameCount; uint32_t durationMs;",
        "  uint16_t paletteCount; uint8_t x; uint8_t y; uint8_t w; uint8_t h;",
        "};",
        f"constexpr uint16_t PET_ACTION_COUNT = {len(actions)};",
        f"constexpr uint16_t PET_FRAME_COUNT = {len(frame_records)};",
        f"constexpr uint32_t PET_PACK_BYTES = {len(pack)};",
        f"constexpr uint32_t PET_PACK_CRC32 = 0x{pack_crc:08X}u;",
        f"constexpr uint32_t PET_LZMA_DICT_SIZE = {LZMA_DICT_SIZE}u;",
        f"constexpr uint32_t PET_LZMA_PROPS = {LZMA_PROPS}u;",
        f"constexpr uint16_t PET_MAX_PALETTE = {args.colors};",
        f"constexpr uint16_t PET_FRAME_WIDTH = {WIDTH}, PET_FRAME_HEIGHT = {HEIGHT};",
        "const PetFrame petFrames[] = {",
    ]
    header += [f"  {{{d}, 0x{c:08X}u}}," for d, c in frame_records]
    header += ["};", "const PetAction petActions[] = {"]
    for (act, pal_off, st_off, st_len, st_crc, first_f, fcount, dur, pcount, x0, y0, cw, ch) in action_records:
        header.append(
            f'  {{"{act["id"]}", "{act["name"]}", {pal_off}u, {st_off}u, {st_len}u, 0x{st_crc:08X}u, '
            f'{first_f}, {fcount}, {dur}u, {pcount}, {x0}, {y0}, {cw}, {ch}}},'
        )
    header += ["};", ""]
    (ROOT / "src" / "pet" / "pet_assets.h").write_text("\n".join(header), encoding="utf-8")
    (OUT / "pet-assets.bin").write_bytes(pack)

    avg_psnr = float(np.mean([r["psnr_db"] for r in report]))
    avg_fg_mae = float(np.mean([r["fg_color_error"] for r in report]))
    avg_mae = float(np.mean([r["mean_color_error"] for r in report]))
    summary = dict(
        version=FORMAT_VERSION,
        revision="8.0-crisp-lzma-palette",
        repository=manifest["repository"],
        source_tree_sha=manifest["source_tree_sha"],
        actions=report,
        action_count=len(actions),
        frame_count=len(frame_records),
        fps=FPS,
        width=WIDTH,
        height=HEIGHT,
        screen_y=SCREEN_Y,
        codec="PETLZMA9",
        palette_colors=args.colors,
        sharpen_percent=args.sharpen_percent,
        sharpen_threshold=args.sharpen_threshold,
        deadband_sq=args.deadband_sq,
        lzma_dict_size=LZMA_DICT_SIZE,
        lzma_props=LZMA_PROPS,
        camera_scale=CAMERA_SCALE,
        source_anchor=list(SOURCE_ANCHOR),
        target_anchor=list(TARGET_ANCHOR),
        pack_bytes=len(pack),
        pack_limit=PACK_LIMIT,
        pack_crc32=f"{pack_crc:08x}",
        pack_sha256=hashlib.sha256(pack).hexdigest(),
        avg_mean_color_error=avg_mae,
        avg_fg_color_error=avg_fg_mae,
        avg_psnr_db=avg_psnr,
        validation="all 30 LZMA1 streams decompressed; all 3600 frame CRCs, bounds, palettes and durations verified",
    )
    (OUT / "asset-report.json").write_text(json.dumps(summary, ensure_ascii=False, indent=2), encoding="utf-8")

    font_path = Path("C:/Windows/Fonts/msyh.ttc")
    font = ImageFont.truetype(str(font_path), 13) if font_path.exists() else ImageFont.load_default()
    sheet = Image.new("RGB", (5 * 160, 6 * 210), "#202028")
    draw = ImageDraw.Draw(sheet)
    for index, (action, frame) in enumerate(thumbnails):
        x, y = index % 5 * 160, index // 5 * 210
        screen = Image.new("RGB", (128, 160))
        screen.paste(frame, (0, SCREEN_Y))
        ImageDraw.Draw(screen).text((4, 3), "33.4", fill="#b8b8c0")
        sheet.paste(screen, (x + 16, y + 4))
        label = f"{index+1:02d} {action['name']}"
        rows, row = [], ""
        for character in label:
            if font.getlength(row + character) > 150:
                rows.append(row)
                row = ""
            row += character
        rows.append(row)
        for line, row in enumerate(rows):
            draw.text((x + 5, y + 166 + line * 17), row, font=font, fill="#eeeeee")
    sheet.save(OUT / "action-contact-sheet.png")
    docs_img = ROOT / "docs" / "images" / "action-contact-sheet.png"
    if docs_img.parent.exists():
        sheet.save(docs_img)

    elapsed = time.time() - t0
    print(
        f"PASS ({elapsed:.1f}s): {len(actions)} actions, {len(frame_records)} frames, "
        f"pack={len(pack)}/{PACK_LIMIT} ({PACK_LIMIT - len(pack)} B free), "
        f"avg FG_MAE={avg_fg_mae:.2f}, avg PSNR={avg_psnr:.2f} dB",
        flush=True,
    )


if __name__ == "__main__":
    main()
