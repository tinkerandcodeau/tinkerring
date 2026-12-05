#!/usr/bin/env python3
"""Write the per-chip manifest read by both ESP Web Tools and ESPHome's http_request update.

Usage: write_manifest.py <dir> <board> <chip family> <version> > <dir>/manifest.json

Paths are relative to the manifest, so the device fetches the binary from the same
host and folder as the manifest (no redirects, short URLs).
"""

import hashlib
import json
import os
import sys
from pathlib import Path


def main(folder: Path, board: str, chip: str, version: str) -> None:
    ota = folder / f"{board}-{version}.ota.bin"
    factory = folder / f"{board}-{version}.factory.bin"
    manifest = {
        "name": "TinkerRing",
        "version": version,
        "home_assistant_domain": "esphome",
        "new_install_prompt_erase": True,
        "builds": [
            {
                "chipFamily": chip,
                "ota": {
                    "path": ota.name,
                    "md5": hashlib.md5(ota.read_bytes()).hexdigest(),
                    "summary": os.environ.get("SUMMARY") or f"TinkerRing {version}",
                    "release_url": os.environ.get("RELEASE_URL", ""),
                },
                "parts": [{"path": factory.name, "offset": 0}],
            }
        ],
    }
    json.dump(manifest, sys.stdout, indent=2)


if __name__ == "__main__":
    main(Path(sys.argv[1]), *sys.argv[2:5])
