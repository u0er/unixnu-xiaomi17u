#!/usr/bin/env python3
"""Static IPA contract check for IslandTimer. Pure Python; runs on the Windows host.

Usage:
    python apps/islandtimer/scripts/inspect_ipa.py <ipa> [--json out.json]

Checks the things that silently break Live Activities on iOS 16:
  * NSSupportsLiveActivities in the app plist
  * widget extension embedded at PlugIns/*.appex with the WidgetKit extension point
  * bundle identifiers + version match
  * MinimumOSVersion >= 16.2
  * ActivityKit / WidgetKit linkage evidence in the Mach-O binaries
  * no get-task-allow entitlement bytes in the signature blob
Exit code 0 = all checks pass.
"""
from __future__ import annotations

import argparse
import json
import plistlib
import sys
import zipfile
from pathlib import Path

APP_BUNDLE_ID = "com.nezha.islandtimer"
EXT_BUNDLE_ID = "com.nezha.islandtimer.widget"
EXT_POINT = "com.apple.widgetkit-extension"
MIN_OS = (16, 2)


def version_tuple(text: str) -> tuple[int, ...]:
    parts = []
    for piece in str(text).split("."):
        try:
            parts.append(int(piece))
        except ValueError:
            parts.append(0)
    return tuple(parts)


def check(ipa: Path) -> dict:
    checks: list[dict] = []

    def add(name: str, ok: bool, detail: str, soft: bool = False) -> None:
        status = "PASS" if ok else ("WARN" if soft else "FAIL")
        checks.append({"check": name, "status": status, "detail": detail, "soft": soft})

    if not ipa.is_file():
        add("ipa.exists", False, str(ipa))
        return {"ipa": str(ipa), "checks": checks, "passed": False, "sha256": None}

    import hashlib

    digest = hashlib.sha256(ipa.read_bytes()).hexdigest()
    with zipfile.ZipFile(ipa) as zf:
        names = set(zf.namelist())
        app_plist_path = "Payload/IslandTimer.app/Info.plist"
        appex_plist_path = "Payload/IslandTimer.app/PlugIns/IslandTimerWidget.appex/Info.plist"

        add("app.plist.present", app_plist_path in names, app_plist_path)
        add("appex.plist.present", appex_plist_path in names, appex_plist_path)
        if app_plist_path not in names or appex_plist_path not in names:
            return {"ipa": str(ipa), "checks": checks, "passed": False, "sha256": digest}

        app_plist = plistlib.loads(zf.read(app_plist_path))
        ext_plist = plistlib.loads(zf.read(appex_plist_path))

        add("app.NSSupportsLiveActivities",
            app_plist.get("NSSupportsLiveActivities") is True,
            repr(app_plist.get("NSSupportsLiveActivities")))
        add("app.bundleId",
            app_plist.get("CFBundleIdentifier") == APP_BUNDLE_ID,
            str(app_plist.get("CFBundleIdentifier")))
        add("appex.bundleId",
            ext_plist.get("CFBundleIdentifier") == EXT_BUNDLE_ID,
            str(ext_plist.get("CFBundleIdentifier")))
        add("appex.bundleId.prefix",
            str(ext_plist.get("CFBundleIdentifier", "")).startswith(APP_BUNDLE_ID + "."),
            str(ext_plist.get("CFBundleIdentifier")))
        ext_dict = ext_plist.get("NSExtension") or {}
        add("appex.extensionPoint",
            ext_dict.get("NSExtensionPointIdentifier") == EXT_POINT,
            str(ext_dict.get("NSExtensionPointIdentifier")))
        add("appex.packageType",
            ext_plist.get("CFBundlePackageType") == "XPC!",
            str(ext_plist.get("CFBundlePackageType")))
        add("version.match",
            str(app_plist.get("CFBundleShortVersionString")) == str(ext_plist.get("CFBundleShortVersionString"))
            and str(app_plist.get("CFBundleVersion")) == str(ext_plist.get("CFBundleVersion")),
            f"{app_plist.get('CFBundleShortVersionString')}/{app_plist.get('CFBundleVersion')} vs "
            f"{ext_plist.get('CFBundleShortVersionString')}/{ext_plist.get('CFBundleVersion')}")

        min_os = app_plist.get("MinimumOSVersion") or ext_plist.get("MinimumOSVersion") or "0"
        add("MinimumOSVersion>=16.2", version_tuple(min_os) >= MIN_OS, str(min_os))

        app_bin = "Payload/IslandTimer.app/IslandTimer"
        ext_bin = "Payload/IslandTimer.app/PlugIns/IslandTimerWidget.appex/IslandTimerWidget"
        app_bytes = zf.read(app_bin) if app_bin in names else b""
        ext_bytes = zf.read(ext_bin) if ext_bin in names else b""
        add("app.binary.present", bool(app_bytes), f"{len(app_bytes)} bytes")
        add("appex.binary.present", bool(ext_bytes), f"{len(ext_bytes)} bytes")
        add("app.links.ActivityKit", b"ActivityKit" in app_bytes, "ActivityKit load-command string")
        add("appex.links.WidgetKit", b"WidgetKit" in ext_bytes, "WidgetKit load-command string")
        add("appex.has.DynamicIsland", b"DynamicIsland" in ext_bytes,
            "DynamicIsland reflection string (advisory: SwiftUI metadata layout is not contractual)",
            soft=True)
        add("signature.no.get-task-allow",
            b"get-task-allow" not in app_bytes and b"get-task-allow" not in ext_bytes,
            "entitlement marker absent")

    passed = all(item["status"] in ("PASS", "WARN") for item in checks)
    return {"ipa": str(ipa), "sha256": digest, "checks": checks, "passed": passed}


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("ipa", type=Path)
    parser.add_argument("--json", type=Path, default=None)
    args = parser.parse_args()
    result = check(args.ipa)
    for item in result["checks"]:
        print(f"[{item['status']}] {item['check']}: {item['detail']}")
    hard = [c for c in result["checks"] if not c.get("soft")]
    print(f"RESULT: {'PASS' if result['passed'] else 'FAIL'} "
          f"({sum(1 for c in hard if c['status'] == 'PASS')}/{len(hard)} hard, "
          f"{sum(1 for c in result['checks'] if c.get('soft'))} advisory)")
    if args.json:
        args.json.parent.mkdir(parents=True, exist_ok=True)
        args.json.write_text(json.dumps(result, indent=2), encoding="utf-8")
    return 0 if result["passed"] else 1


if __name__ == "__main__":
    sys.exit(main())