#!/usr/bin/env python3
"""browser_check.py - load the viewer in headless Chrome and report what it measured.

Runs against a live relay (default http://127.0.0.1:8080). The viewer is opened
with ?measure so it also decodes the visual timestamp in every rendered frame;
with jrt-synth as the source (same host, same wall clock) that is a true
pixel-to-pixel number for synth -> encoder -> push -> relay -> browser decode
-> canvas draw. Prints the viewer's own snapshot as JSON and saves a screenshot.

    python3 scripts/browser_check.py --url http://127.0.0.1:8080 --secs 15
Requires: pip install playwright (and a Chrome/Chromium with H.264 support).
"""
import argparse
import json
import shutil
import sys

from playwright.sync_api import sync_playwright


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--url", default="http://127.0.0.1:8080")
    ap.add_argument("--secs", type=float, default=15)
    ap.add_argument("--mode", default="webcodecs", help="webcodecs, mse, ll-hls, dash or webrtc")
    ap.add_argument("--screenshot", default="viewer.png")
    ap.add_argument("--chrome", default=shutil.which("google-chrome") or shutil.which("chromium") or "")
    a = ap.parse_args()
    with sync_playwright() as p:
        kw = {"headless": True, "args": ["--autoplay-policy=no-user-gesture-required"]}
        if a.chrome:
            kw["executable_path"] = a.chrome
        b = p.chromium.launch(**kw)
        page = b.new_page(viewport={"width": 1280, "height": 760})
        errors = []
        page.on("console", lambda m: errors.append(m.text) if m.type in ("error", "warning") else None)
        page.goto(a.url + "/?measure&mode=" + a.mode)
        page.wait_for_timeout(int(a.secs * 1000))
        snap = page.evaluate("window.__jrt.snapshot()")
        page.screenshot(path=a.screenshot)
        b.close()
    snap["console"] = errors[:10]
    print(json.dumps(snap, indent=2, default=str))
    ok = snap.get("frames", 0) > 0 and snap.get("decodeErrors", 1) == 0
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
