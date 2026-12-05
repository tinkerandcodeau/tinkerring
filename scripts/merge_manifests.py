#!/usr/bin/env python3
"""Merge per-chip ESP Web Tools manifests into one installer manifest.

Usage: merge_manifests.py site/firmware > site/firmware/manifest.json

Each firmware/<name>/manifest.json (from esphome/build-action with complete-manifest)
stays in place for OTA. The merged file lists every chip's build so the web installer
picks the right one, with part paths rewritten relative to firmware/.
"""

import json
import sys
from pathlib import Path


def main(root: Path) -> None:
    merged = None
    for sub in sorted(p for p in root.iterdir() if p.is_dir()):
        mf = sub / "manifest.json"
        if not mf.exists():
            continue
        data = json.loads(mf.read_text())
        if merged is None:
            merged = {k: v for k, v in data.items() if k != "builds"}
            merged["builds"] = []
        for build in data.get("builds", []):
            for part in build.get("parts", []):
                if not part["path"].startswith(("/", "http")):
                    part["path"] = f"{sub.name}/{part['path']}"
            if "ota" in build and not build["ota"]["path"].startswith(("/", "http")):
                build["ota"]["path"] = f"{sub.name}/{build['ota']['path']}"
            merged["builds"].append(build)
    if merged is None:
        sys.exit("no manifests found")
    merged["name"] = "TinkerRing"
    merged["new_install_prompt_erase"] = True
    merged["new_install_improv_wait_time"] = 15
    json.dump(merged, sys.stdout, indent=2)


if __name__ == "__main__":
    main(Path(sys.argv[1]))
