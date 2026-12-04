"""Import the inspected GrokBot preview GIFs and build matching dark-theme assets.

Requires Pillow only when importing artwork; normal firmware builds use the checked-in GIFs.
"""

import argparse
import hashlib
import json
from pathlib import Path
import shutil

from PIL import Image


ROOT = Path(__file__).resolve().parents[1]
DESTINATION = ROOT / "main/boards/espressif/esp-sparkbot/assets/grokbot"
# CSS invert(1) followed by hue-rotate(180deg), also used by the approved preview.
DARK_MATRIX = (
    0.574, -1.430, -0.144, 255,
    -0.426, -0.430, -0.144, 255,
    -0.426, -1.430, 0.856, 255,
)


def dark_gif(source, destination):
    with Image.open(source) as image:
        loop = image.info.get("loop")
        colors = bytes(image.getpalette())
        palette_image = Image.frombytes("RGB", (len(colors) // 3, 1), colors)
        palette = Image.new("P", (1, 1))
        palette.putpalette(palette_image.convert("RGB", DARK_MATRIX).tobytes())
        frames, durations = [], []
        for index in range(image.n_frames):
            image.seek(index)
            frames.append(image.convert("RGB").convert("RGB", DARK_MATRIX).quantize(
                palette=palette, dither=Image.Dither.NONE))
            durations.append(image.info.get("duration", 40))
    options = {} if loop is None else {"loop": loop}
    frames[0].save(destination, save_all=True, append_images=frames[1:], duration=durations,
                   disposal=1, optimize=False, **options)


def inspect(path):
    with Image.open(path) as image:
        width, height = image.size
        duration = 0
        for index in range(image.n_frames):
            image.seek(index)
            image.load()
            duration += image.info.get("duration", 0)
    return {"bytes": path.stat().st_size, "width": width, "height": height,
            "duration_ms": duration, "sha256": hashlib.sha256(path.read_bytes()).hexdigest()}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--input", type=Path, required=True,
                        help="Prepared preview directory containing assets/grokbot/manifest.json")
    args = parser.parse_args()
    preview = args.input.resolve(strict=True)
    manifest = json.loads((preview / "assets/grokbot/manifest.json").read_text(encoding="utf-8"))
    if len(manifest["catalog"]) != 15 or set(manifest["assets"]) != set(manifest["catalog"]) | {"boot"}:
        parser.error("Expected the inspected fifteen actions and one boot sequence")
    DESTINATION.mkdir(parents=True, exist_ok=True)
    result = {"source_overview_sha256": manifest["sourceSha256"], "assets": {}}
    for key, asset in manifest["assets"].items():
        if not key.isascii() or not key.replace("_", "").isalnum():
            parser.error("Invalid asset identifier")
        source = (preview / asset["gif"]).resolve(strict=True)
        if not source.is_relative_to(preview):
            parser.error("Asset points outside the input directory")
        if hashlib.sha256(source.read_bytes()).hexdigest() != asset["gifSha256"]:
            parser.error(f"Asset changed since preview validation: {key}")
        light = DESTINATION / f"{key}.gif"
        dark = DESTINATION / f"dark_{key}.gif"
        shutil.copy2(source, light)
        dark_gif(light, dark)
        result["assets"][light.name] = inspect(light)
        result["assets"][dark.name] = inspect(dark)
        if result["assets"][light.name]["duration_ms"] != result["assets"][dark.name]["duration_ms"]:
            raise ValueError(f"Dark conversion changed the timing: {key}")
    result["total_gif_bytes"] = sum(asset["bytes"] for asset in result["assets"].values())
    (DESTINATION / "manifest.json").write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
    print(json.dumps({"status": "passed", "files": len(result["assets"]),
                      "total_gif_bytes": result["total_gif_bytes"]}))


if __name__ == "__main__":
    main()
