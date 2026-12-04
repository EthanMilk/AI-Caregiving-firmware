"""Import Otto GIFs and invert palettes for the light theme without re-encoding frames."""

import argparse
import hashlib
import json
from pathlib import Path
import re
import shutil


ACTIONS = (
    "neutral", "happy", "laughing", "funny", "sad", "angry", "crying",
    "loving", "embarrassed", "surprised", "shocked", "thinking", "winking",
    "cool", "relaxed", "delicious", "kissy", "confident", "sleepy", "silly", "confused",
)


def inspect_and_invert(source):
    """Preserve GIF frame rectangles, delays, transparency and compressed image data."""
    data = bytearray(source)
    if data[:6] not in (b"GIF87a", b"GIF89a") or len(data) < 13 or not data[10] & 0x80:
        raise ValueError("A GIF with a global palette is required")
    width = int.from_bytes(data[6:8], "little")
    height = int.from_bytes(data[8:10], "little")
    if (width, height) != (240, 240):
        raise ValueError("Otto assets must be 240x240")

    def invert_palette(offset, packed):
        end = offset + 3 * (1 << ((packed & 7) + 1))
        if end > len(data):
            raise ValueError("Truncated GIF palette")
        data[offset:end] = bytes(255 - value for value in data[offset:end])
        return end

    def subblocks(offset):
        blocks = []
        while True:
            if offset >= len(data):
                raise ValueError("Truncated GIF sub-block")
            size = data[offset]
            offset += 1
            if size == 0:
                return offset, b"".join(blocks)
            if offset + size > len(data):
                raise ValueError("Truncated GIF payload")
            blocks.append(bytes(data[offset:offset + size]))
            offset += size

    offset = invert_palette(13, data[10])
    frames = duration = delay = 0
    loop = None
    while offset < len(data):
        marker = data[offset]
        offset += 1
        if marker == 0x3b:
            if not frames or not duration or loop != 0:
                raise ValueError("Otto assets must contain timed, infinitely looping frames")
            return bytes(data), dict(width=width, height=height, frames=frames,
                                     duration_ms=duration, loop=loop)
        if marker == 0x21:
            label = data[offset]
            offset += 1
            offset, payload = subblocks(offset)
            if label == 0xf9:
                if len(payload) != 4:
                    raise ValueError("Invalid GIF control extension")
                delay = int.from_bytes(payload[1:3], "little") * 10
            elif label == 0xff and payload.startswith(b"NETSCAPE2.0\x01"):
                loop = int.from_bytes(payload[12:14], "little")
        elif marker == 0x2c:
            if offset + 9 >= len(data):
                raise ValueError("Truncated GIF image descriptor")
            packed = data[offset + 8]
            offset += 9
            if packed & 0x80:
                offset = invert_palette(offset, packed)
            offset += 1  # LZW minimum code size.
            offset, _ = subblocks(offset)
            frames += 1
            duration += delay
            delay = 0
        else:
            raise ValueError(f"Unexpected GIF marker: {marker:#x}")
    raise ValueError("GIF trailer is missing")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--component-dir", required=True, type=Path)
    parser.add_argument("--output", type=Path, default=Path(__file__).resolve().parents[1] /
                        "main/boards/espressif/esp-sparkbot/assets/otto")
    args = parser.parse_args()
    component = args.component_dir.resolve()
    version = re.search(r'^version:\s*[\'"]?([^\s\'"#]+)',
                        (component / "idf_component.yml").read_text(encoding="utf-8"), re.M)
    actual = {path.stem for path in (component / "gifs").glob("*.gif")}
    if actual != set(ACTIONS) or version is None:
        raise ValueError("Unexpected Otto component contents")
    args.output.mkdir(parents=True, exist_ok=True)
    manifest = {"source": "https://github.com/txp666/otto-emoji-gif-component",
                "component_version": version.group(1), "license": "MIT", "assets": {}}
    for action in ACTIONS:
        original = (component / "gifs" / (action + ".gif")).read_bytes()
        inverted, metadata = inspect_and_invert(original)
        for name, payload in [(action + ".gif", inverted), ("dark_" + action + ".gif", original)]:
            (args.output / name).write_bytes(payload)
            manifest["assets"][name] = dict(metadata, bytes=len(payload),
                sha256=hashlib.sha256(payload).hexdigest(),
                source_sha256=hashlib.sha256(original).hexdigest())
    shutil.copy2(component / "LICENSE", args.output / "LICENSE")
    (args.output / "manifest.json").write_text(json.dumps(manifest, indent=2), encoding="utf-8")
    print(f"Imported {len(manifest['assets'])} Otto GIFs; compressed frames and timing preserved")


if __name__ == "__main__":
    main()
