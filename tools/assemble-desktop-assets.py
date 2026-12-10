#!/usr/bin/env python3
"""Monta a pasta de assets do astra_desktop com o layout do APK.

Espelha as regras de cópia de android/app/build.gradle.kts para o que o
renderer lê: atlas da interface (ui/), mapa cozido dirt_road/, ocean/ e
material_preview/. Confere os SHA-256 de samples/*/manifest.json, como o
Gradle, para que o desktop meça exatamente o mesmo conteúdo do aparelho.

Os arquivos cozidos estão no Git LFS. Se só houver ponteiros, rode antes:
    git lfs pull --include="samples/**,assets/astra-visual/ui/**"

Uso:
    python tools/assemble-desktop-assets.py --out build/desktop-assets

Com --bc7-cook <astra_texture_cook>, coze também o `<nome>-bc7.aetex` de cada
textura (a partir do mestre ASTC em resolução cheia), para que GPUs sem ASTC
(Windows) não codifiquem nada na primeira abertura:
    python tools/assemble-desktop-assets.py --bc7-cook build/astra_texture_cook.exe
"""

from __future__ import annotations

import argparse
import hashlib
import json
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
LFS_POINTER = b"version https://git-lfs.github.com/spec/v1"


def sha256(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1 << 16), b""):
            digest.update(block)
    return digest.hexdigest()


def is_lfs_pointer(path: Path) -> bool:
    with path.open("rb") as stream:
        return stream.read(len(LFS_POINTER)) == LFS_POINTER


def copy_tree(source: Path, target: Path, patterns: list[str]) -> list[Path]:
    target.mkdir(parents=True, exist_ok=True)
    copied: list[Path] = []
    for pattern in patterns:
        for item in sorted(source.glob(pattern)):
            if item.is_file():
                destination = target / item.name
                if not destination.exists() or destination.stat().st_size != item.stat().st_size \
                        or destination.stat().st_mtime < item.stat().st_mtime:
                    shutil.copy2(item, destination)
                copied.append(destination)
    return copied


def check_manifest(sample: Path, target: Path) -> list[str]:
    manifest = json.loads((sample / "manifest.json").read_text(encoding="utf-8"))
    problems = []
    for name, expected in manifest.get("outputs", {}).items():
        asset = target / name
        if not asset.is_file():
            problems.append(f"{target.name}/{name}: ausente")
        elif is_lfs_pointer(asset):
            problems.append(f"{target.name}/{name}: ponteiro LFS (rode git lfs pull)")
        elif sha256(asset) != expected:
            problems.append(f"{target.name}/{name}: SHA-256 diferente do manifest")
    return problems


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--out", type=Path, default=ROOT / "build" / "desktop-assets")
    parser.add_argument("--scenes", default="dirt_road,ocean,material_preview",
                        help="cenas a copiar, separadas por vírgula")
    parser.add_argument("--bc7-cook", type=Path, default=None,
                        help="executável astra_texture_cook; coze o BC7 das cenas copiadas")
    args = parser.parse_args()
    out: Path = args.out.resolve()
    problems: list[str] = []

    ui = copy_tree(ROOT / "assets/astra-visual/ui", out / "ui", ["*.aeuf", "*.aeui", "gui-inter.ttf"])
    problems += [f"ui/{p.name}: ponteiro LFS (rode git lfs pull)" for p in ui if is_lfs_pointer(p)]

    samples = {"dirt_road": "dirt-road", "ocean": "ocean", "material_preview": "material-preview"}
    for scene in filter(None, args.scenes.split(",")):
        sample = ROOT / "samples" / samples[scene]
        patterns = ["*.aetex"] if scene == "material_preview" else ["*.aetex", "*.aemap", "*.aeenv"]
        copy_tree(sample / "Imported", out / scene, patterns)
        if scene != "material_preview":
            copy_tree(sample, out / scene, ["manifest.json", "LICENSE.txt"])
        problems += check_manifest(sample, out / scene)

    if problems:
        print("Assets incompletos:", file=sys.stderr)
        for problem in problems[:40]:
            print("  " + problem, file=sys.stderr)
        if len(problems) > 40:
            print(f"  ... e mais {len(problems) - 40}", file=sys.stderr)
        return 1
    if args.bc7_cook:
        for scene in filter(None, args.scenes.split(",")):
            if subprocess.run([str(args.bc7_cook), str(out / scene)]).returncode != 0:
                print(f"BC7: cozimento de {scene} recusou texturas (ver acima)", file=sys.stderr)
                return 1
    print(f"Assets do desktop prontos em {out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
