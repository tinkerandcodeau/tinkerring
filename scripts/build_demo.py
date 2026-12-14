#!/usr/bin/env python3
"""Build the settings page demo for GitHub Pages.

    esphome -s component_source components config tinkerring-esp32c3.yaml > config.yaml
    python3 scripts/build_demo.py config.yaml site/demo

Turns every entity in the firmware config into the state the ring would send to its settings page,
then overlays the sample values in demo/sample.json. The demo page (demo/index.html) then runs the
real web/settings.js against demo/demo.js, a stand-in for the ring. Because the entity list comes
from the config, the demo always matches the firmware it was published with.
"""
import json
import pathlib
import shutil
import sys

import yaml

ROOT = pathlib.Path(__file__).resolve().parent.parent


class Loader(yaml.SafeLoader):
    pass


# ESPHome tags (!lambda, !secret, ...): keep the text, it's never needed here.
Loader.add_multi_constructor("!", lambda loader, suffix, node: loader.construct_scalar(node)
                             if isinstance(node, yaml.ScalarNode) else None)


def entities(cfg):
    out = []
    for domain in ("light", "select", "number", "text", "switch", "button", "sensor", "binary_sensor",
                   "text_sensor", "update"):
        for e in cfg.get(domain) or []:
            name = e.get("name")
            if not name or e.get("internal"):
                continue
            x = {"id": f"{domain}/{name}", "name": name, "domain": domain}
            if domain == "select":
                v = e.get("initial_option") or (e.get("options") or [""])[0]
                x.update(option=e.get("options", []), value=v, state=v)
            elif domain == "number":
                v = e.get("initial_value", e.get("min_value", 0))
                uom = e.get("unit_of_measurement", "")
                x.update(min_value=e.get("min_value", 0), max_value=e.get("max_value", 100), step=e.get("step", 1),
                         uom=uom, value=str(v), state=f"{v} {uom}".strip())
            elif domain == "text":
                v = e.get("initial_value", "")
                secret = str(e.get("mode", "")).lower() == "password"
                x.update(mode=1 if secret else 0, max_length=e.get("max_length", 255),
                         min_length=0, value="" if secret else v, state="********" if secret else v)
            elif domain in ("switch", "binary_sensor"):
                on = "ON" in str(e.get("restore_mode", ""))
                x.update(value=on, state="ON" if on else "OFF")
            elif domain == "light":
                x.update(state="ON", value="ON", brightness=153, effect="TinkerRing")
            elif domain == "update":
                x.update(state="NO UPDATE", value="", current_version="")
            else:
                x.update(value="", state="")
            out.append(x)
    return out


def main(config_path, out_dir):
    cfg = yaml.load(pathlib.Path(config_path).read_text(), Loader=Loader)
    ents = {e["id"]: e for e in entities(cfg)}
    sample = json.loads((ROOT / "demo/sample.json").read_text())
    for eid, values in sample["states"].items():
        if eid in ents:
            ents[eid].update(values)
        else:
            print(f"note: sample value for {eid}, which this firmware doesn't have", file=sys.stderr)
    version = cfg.get("substitutions", {}).get("firmware_version", "")
    for eid in ("text_sensor/Firmware version",):
        if eid in ents:
            ents[eid].update(value=version, state=version)
    if "update/Firmware" in ents:
        ents["update/Firmware"].update(value=version, current_version=version)
    out = pathlib.Path(out_dir)
    out.mkdir(parents=True, exist_ok=True)
    (out / "states.json").write_text(json.dumps({"title": sample.get("title", "TinkerRing"),
                                                 "states": list(ents.values()),
                                                 "status": sample.get("status", {})}, indent=1))
    for f in ("demo/index.html", "demo/demo.js", "web/settings.js"):
        shutil.copy(ROOT / f, out / pathlib.Path(f).name)
    print(f"demo: {len(ents)} entities -> {out}")


if __name__ == "__main__":
    main(*sys.argv[1:3])
