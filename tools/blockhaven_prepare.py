#!/usr/bin/env python3
"""blockhaven_prepare -- stage assets from the player's own Minecraft copy.

M6 asset-prepare step, mirroring Horizon's `horizon-prepare` model:
this codebase ships **no** Mojang files. At runtime the game needs
textures/models/sounds that only exist inside a legally obtained
Minecraft: Java Edition installation, so this tool locates that
installation, hash-verifies every asset object against the launcher
asset index, and copies them into a local cache directory. The game
then loads assets only from the cache.

    python3 tools/blockhaven_prepare.py \
        --minecraft-dir ~/.minecraft --out .cache/blockhaven-assets

Layout expected (standard launcher): <minecraft-dir>/assets/indexes/
<version>.json and <minecraft-dir>/assets/objects/<aa>/<sha1>. The
index is chosen by --index <name> or, if omitted, the most recently
modified *.json in assets/indexes/. No network access, ever.
Exit 1 (with the offending object named) on any missing/corrupt file.
Writes <out>/manifest.json describing exactly what was staged.
"""
import argparse
import hashlib
import json
import shutil
import sys
import time
from pathlib import Path


def fail(msg):
    print(f"blockhaven_prepare: error: {msg}", file=sys.stderr)
    sys.exit(1)


def hash_file(path):
    h = hashlib.sha1()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--minecraft-dir", required=True,
                    help="launcher directory containing assets/ (e.g. ~/.minecraft)")
    ap.add_argument("--out", required=True, help="cache directory to stage into")
    ap.add_argument("--index", default=None,
                    help="asset index name (default: newest in assets/indexes/)")
    args = ap.parse_args()

    mc = Path(args.minecraft_dir)
    objects_dir = mc / "assets" / "objects"
    indexes_dir = mc / "assets" / "indexes"
    if not objects_dir.is_dir():
        fail(f"no asset objects at {objects_dir} -- is --minecraft-dir a "
             "Minecraft launcher directory?")
    if args.index:
        index_path = indexes_dir / args.index
    else:
        candidates = sorted(indexes_dir.glob("*.json"),
                            key=lambda p: p.stat().st_mtime, reverse=True)
        if not candidates:
            fail(f"no asset indexes in {indexes_dir}")
        index_path = candidates[0]
    if not index_path.is_file():
        fail(f"asset index not found: {index_path}")

    index = json.loads(index_path.read_text())
    objects = index.get("objects")
    if not isinstance(objects, dict):
        fail(f"{index_path} has no 'objects' map")

    out = Path(args.out)
    staged = out / "assets" / "objects"
    staged.mkdir(parents=True, exist_ok=True)

    manifest_objects = {}
    total_bytes = 0
    for name in sorted(objects):
        meta = objects[name]
        want_hash = meta.get("hash")
        size = meta.get("size")
        if not want_hash:
            fail(f"index entry {name!r} has no hash")
        src = objects_dir / want_hash[:2] / want_hash
        if not src.is_file():
            fail(f"missing asset object for {name!r}: {src} "
                 "(run the official launcher once to download assets)")
        got_hash = hash_file(src)
        if got_hash != want_hash:
            fail(f"hash mismatch for {name!r}: index says {want_hash}, "
                 f"file hashes to {got_hash} ({src})")
        if size is not None and src.stat().st_size != size:
            fail(f"size mismatch for {name!r}: index says {size}, "
                 f"file is {src.stat().st_size}")
        dst = staged / want_hash[:2] / want_hash
        dst.parent.mkdir(parents=True, exist_ok=True)
        if not dst.exists():
            shutil.copyfile(src, dst)
        manifest_objects[name] = {"hash": want_hash, "size": src.stat().st_size}
        total_bytes += src.stat().st_size

    manifest = {
        "tool": "blockhaven_prepare",
        "prepared_at": int(time.time()),
        "minecraft_dir": str(mc),
        "source_index": index_path.name,
        "objects": manifest_objects,
        "count": len(manifest_objects),
        "bytes": total_bytes,
    }
    (out / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")
    print(f"blockhaven_prepare: staged {len(manifest_objects)} objects "
          f"({total_bytes} bytes) from {index_path.name} -> {staged}")


if __name__ == "__main__":
    main()
