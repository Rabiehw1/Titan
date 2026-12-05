#!/usr/bin/env python3
"""Write SHA256SUMS and manifest.json for a Titan release.

Usage: titan-manifest.py DIR REPO TAG VERSION COMMIT

DIR holds the release files. The manifest lists the launcher-facing assets
with their versioned download URLs, sizes and SHA-256 hashes, in the format
Arcadia reads (README.md, "Launching, logs and releases").
"""
import datetime
import hashlib
import json
import sys
from pathlib import Path

out, repo, tag, version, commit = sys.argv[1:6]
out = Path(out)
base = f"https://github.com/{repo}/releases/download/{tag}"


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


files = sorted(p for p in out.iterdir()
               if p.is_file() and p.name not in ("SHA256SUMS", "manifest.json"))
hashes = {p.name: sha256(p) for p in files}

(out / "SHA256SUMS").write_text(
    "".join(f"{hashes[p.name]}  {p.name}\n" for p in files))


def asset(name):
    p = out / name
    if not p.exists():
        sys.exit(f"missing release file: {name}")
    return {
        "name": name,
        "url": f"{base}/{name}",
        "size": p.stat().st_size,
        "sha256": hashes[name],
    }


manifest = {
    "schema": 1,
    "name": "Titan",
    "console": "saturn",
    "version": version,
    "tag": tag,
    "commit": commit,
    "published": datetime.datetime.now(datetime.timezone.utc)
                         .strftime("%Y-%m-%dT%H:%M:%SZ"),
    "release_url": f"https://github.com/{repo}/releases/tag/{tag}",
    "assets": {
        "windows-x86_64": asset(f"titan-{version}-windows-x86_64.zip"),
        "windows-x86_64-avx2": asset(f"titan-{version}-windows-x86_64-avx2.zip"),
    },
}
(out / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")
print(json.dumps(manifest, indent=2))
