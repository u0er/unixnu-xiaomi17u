#!/usr/bin/env python3
"""Host-side acceptance for the IslandTimer ActivityKit test app.

This is the part of the acceptance matrix that can run on Windows, with no
Xcode and no device:
  * every source/plist/build file exists and parses
  * the Info.plist Live Activity / WidgetKit contract is present
  * the Swift sources contain the required ActivityKit + DynamicIsland API
    surface, and the widget does not use app-only API
  * deployment target is >= the API floor
  * brace balance is sane
  * the build and IPA inspection scripts are syntactically valid

It does NOT prove compilation or runtime behavior. Those are the macOS build
gate and the device gate in docs/ISLAND_ACTIVITYKIT_2026-12-01.md.

Usage:
    python apps/islandtimer/scripts/accept_static.py [--json out.json]
Exit 0 = every host-side check passed.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import plistlib
import re
import sys
from pathlib import Path

import yaml

ROOT = Path(__file__).resolve().parents[1]
APP = ROOT / "IslandTimer"
WIDGET = ROOT / "IslandTimerWidget"
SHARED = ROOT / "Shared"

SWIFT_APP = ["IslandTimer/IslandTimerApp.swift",
             "IslandTimer/ContentView.swift",
             "IslandTimer/TimerActivityController.swift",
             "IslandTimer/DeviceLog.swift"]
SWIFT_WIDGET = ["IslandTimerWidget/IslandTimerWidgetBundle.swift",
                "IslandTimerWidget/IslandTimerLiveActivity.swift"]
SWIFT_SHARED = ["Shared/TimerAttributes.swift"]
PLISTS = ["IslandTimer/Info.plist", "IslandTimerWidget/Info.plist"]
SCRIPTS = ["scripts/build_unsigned_ipa.sh", "scripts/inspect_ipa.py",
           "scripts/accept_static.py", "ci/islandtimer-macos.yml.in"]


class Report:
    def __init__(self) -> None:
        self.items: list[dict] = []

    def add(self, name: str, ok: bool, detail: str) -> None:
        self.items.append({"check": name, "status": "PASS" if ok else "FAIL", "detail": detail})

    def require(self, name: str, ok: bool, detail: str = "") -> bool:
        self.add(name, ok, detail)
        return ok

    @property
    def passed(self) -> bool:
        return all(item["status"] == "PASS" for item in self.items)


def brace_balance(text: str) -> tuple[int, int, bool]:
    """Return (opens, closes, balanced) ignoring line/block comments and strings."""
    opens = closes = 0
    i, n = 0, len(text)
    in_line = in_block = False
    in_string = False
    escaped = False
    while i < n:
        ch = text[i]
        nxt = text[i + 1] if i + 1 < n else ""
        if in_line:
            if ch == "\n":
                in_line = False
        elif in_block:
            if ch == "*" and nxt == "/":
                in_block = False
                i += 1
        elif in_string:
            if escaped:
                escaped = False
            elif ch == "\\":
                escaped = True
            elif ch == '"':
                in_string = False
        else:
            if ch == "/" and nxt == "/":
                in_line = True
                i += 1
            elif ch == "/" and nxt == "*":
                in_block = True
                i += 1
            elif ch == '"':
                in_string = True
            elif ch == "{":
                opens += 1
            elif ch == "}":
                closes += 1
        i += 1
    return opens, closes, opens == closes


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--json", type=Path, default=ROOT / "artifacts" / "accept_static.json")
    args = parser.parse_args()
    report = Report()

    # 1. inventory
    expected = SWIFT_APP + SWIFT_WIDGET + SWIFT_SHARED + PLISTS + SCRIPTS + ["README.md", "project.yml"]
    missing = [rel for rel in expected if not (ROOT / rel).is_file()]
    report.require("inventory.complete", not missing, f"missing={missing}" if missing else f"{len(expected)} files")

    # 2. plists
    app_plist = ext_plist = None
    try:
        app_plist = plistlib.loads((ROOT / PLISTS[0]).read_bytes())
        report.require("plist.app.parse", True, "binary/xml plist parsed")
    except Exception as exc:  # noqa: BLE001 - report the parser error verbatim
        report.require("plist.app.parse", False, repr(exc))
    try:
        ext_plist = plistlib.loads((ROOT / PLISTS[1]).read_bytes())
        report.require("plist.appex.parse", True, "binary/xml plist parsed")
    except Exception as exc:  # noqa: BLE001
        report.require("plist.appex.parse", False, repr(exc))

    if app_plist:
        report.require("plist.app.NSSupportsLiveActivities",
                       app_plist.get("NSSupportsLiveActivities") is True,
                       repr(app_plist.get("NSSupportsLiveActivities")))
        report.require("plist.app.bundleId.placeholder",
                       app_plist.get("CFBundleIdentifier") == "$(PRODUCT_BUNDLE_IDENTIFIER)",
                       str(app_plist.get("CFBundleIdentifier")))
        report.require("plist.app.packageType", app_plist.get("CFBundlePackageType") == "APPL",
                       str(app_plist.get("CFBundlePackageType")))
    if ext_plist:
        ext = ext_plist.get("NSExtension") or {}
        report.require("plist.appex.extensionPoint",
                       ext.get("NSExtensionPointIdentifier") == "com.apple.widgetkit-extension",
                       str(ext.get("NSExtensionPointIdentifier")))
        report.require("plist.appex.packageType", ext_plist.get("CFBundlePackageType") == "XPC!",
                       str(ext_plist.get("CFBundlePackageType")))

    # 3. project.yml
    project = None
    try:
        project = yaml.safe_load((ROOT / "project.yml").read_text(encoding="utf-8"))
        report.require("project.yaml.parse", True, "project.yml parsed")
    except Exception as exc:  # noqa: BLE001
        report.require("project.yaml.parse", False, repr(exc))

    if isinstance(project, dict):
        targets = project.get("targets") or {}
        app_t = targets.get("IslandTimer") or {}
        ext_t = targets.get("IslandTimerWidget") or {}
        report.require("project.targets", bool(app_t) and bool(ext_t), f"targets={sorted(targets)}")
        report.require("project.app.bundleId",
                       (app_t.get("settings", {}).get("base", {}) or {}).get("PRODUCT_BUNDLE_IDENTIFIER")
                       == "com.nezha.islandtimer",
                       str((app_t.get("settings", {}).get("base", {}) or {}).get("PRODUCT_BUNDLE_IDENTIFIER")))
        report.require("project.appex.bundleId",
                       (ext_t.get("settings", {}).get("base", {}) or {}).get("PRODUCT_BUNDLE_IDENTIFIER")
                       == "com.nezha.islandtimer.widget",
                       str((ext_t.get("settings", {}).get("base", {}) or {}).get("PRODUCT_BUNDLE_IDENTIFIER")))
        report.require("project.appex.apiOnly",
                       (ext_t.get("settings", {}).get("base", {}) or {}).get("APPLICATION_EXTENSION_API_ONLY") is True,
                       "APPLICATION_EXTENSION_API_ONLY")
        embed = app_t.get("dependencies") or []
        report.require("project.embed.appex",
                       any(isinstance(dep, dict) and dep.get("target") == "IslandTimerWidget" and dep.get("embed") is True
                           for dep in embed),
                       str(embed))
        deployment = (project.get("options", {}).get("deploymentTarget", {}) or {}).get("iOS")
        report.require("project.deployment>=16.2",
                       deployment is not None and tuple(int(x) for x in str(deployment).split(".")) >= (16, 2),
                       str(deployment))

    # 4. Swift API surface
    shared_text = (SHARED / "TimerAttributes.swift").read_text(encoding="utf-8")
    app_text = "\n".join((ROOT / rel).read_text(encoding="utf-8") for rel in SWIFT_APP)
    widget_text = "\n".join((ROOT / rel).read_text(encoding="utf-8") for rel in SWIFT_WIDGET)
    controller_text = (APP / "TimerActivityController.swift").read_text(encoding="utf-8")

    api_checks = {
        "swift.shared.attributes": "struct TimerAttributes: ActivityAttributes" in shared_text,
        "swift.shared.contentState": "struct ContentState: Codable, Hashable" in shared_text,
        "swift.shared.45min": "45 * 60" in shared_text,
        "swift.app.request": "Activity<TimerAttributes>.request(" in controller_text,
        "swift.app.activityContent": "ActivityContent(state:" in controller_text,
        "swift.app.pushFree": "pushType: nil" in controller_text,
        "swift.app.update": "activity.update(" in controller_text,
        "swift.app.end": "activity.end(" in controller_text,
        "swift.app.reattach": "Activity<TimerAttributes>.activities.first" in controller_text,
        "swift.app.NSSupportsLiveActivities": app_plist is not None,
        "swift.widget.activityConfiguration": "ActivityConfiguration(for: TimerAttributes.self)" in widget_text,
        "swift.widget.dynamicIsland": "DynamicIsland {" in widget_text,
        "swift.widget.expanded.leading": "DynamicIslandExpandedRegion(.leading)" in widget_text,
        "swift.widget.expanded.trailing": "DynamicIslandExpandedRegion(.trailing)" in widget_text,
        "swift.widget.expanded.bottom": "DynamicIslandExpandedRegion(.bottom)" in widget_text,
        "swift.widget.compactLeading": "compactLeading:" in widget_text,
        "swift.widget.compactTrailing": "compactTrailing:" in widget_text,
        "swift.widget.minimal": "minimal:" in widget_text,
        "swift.widget.systemTimer": "Text(timerInterval:" in widget_text,
        "swift.widget.countsDown": "countsDown: true" in widget_text,
        "swift.widget.no.UIApplication": "UIApplication" not in widget_text,
        "swift.widget.no.remotePush": "registerForRemoteNotifications" not in widget_text,
        "swift.appimport": "import ActivityKit" in app_text,
        "swift.widgetimport": "import ActivityKit" in widget_text and "import WidgetKit" in widget_text,
    }
    for name, ok in api_checks.items():
        report.require(name, ok, "")

    # 5. braces
    for rel in SWIFT_APP + SWIFT_WIDGET + SWIFT_SHARED:
        text = (ROOT / rel).read_text(encoding="utf-8")
        opens, closes, balanced = brace_balance(text)
        report.require(f"braces.{rel}", balanced, f"open={opens} close={closes}")

    # 6. scripts compile
    for rel in ("scripts/inspect_ipa.py", "scripts/accept_static.py"):
        try:
            compile((ROOT / rel).read_text(encoding="utf-8"), rel, "exec")
            report.require(f"python.compile.{rel}", True, "compile()")
        except SyntaxError as exc:
            report.require(f"python.compile.{rel}", False, str(exc))

    build_sh = (ROOT / "scripts/build_unsigned_ipa.sh").read_text(encoding="utf-8")
    for token in ("xcodebuild", "codesign --force --sign -", "PlistBuddy", "inspect_ipa.py", "zip -qry"):
        report.require(f"build.script.{token}", token in build_sh, token)

    # 7. source hashes
    hashes = {}
    for rel in SWIFT_APP + SWIFT_WIDGET + SWIFT_SHARED + PLISTS + ["project.yml"]:
        hashes[rel] = hashlib.sha256((ROOT / rel).read_bytes()).hexdigest()

    result = {
        "root": str(ROOT),
        "passed": report.passed,
        "summary": f"{sum(1 for i in report.items if i['status'] == 'PASS')}/{len(report.items)} PASS",
        "checks": report.items,
        "sha256": hashes,
        "limitations": [
            "No Swift/iOS SDK on this host: compilation is not verified here.",
            "Runtime ActivityKit/WidgetKit behavior requires a device gate.",
            "Static checks cannot prove the SwiftUI view builder type-checks.",
        ],
    }

    for item in report.items:
        print(f"[{item['status']}] {item['check']}: {item['detail']}")
    print(f"RESULT: {'PASS' if report.passed else 'FAIL'} ({result['summary']})")

    args.json.parent.mkdir(parents=True, exist_ok=True)
    args.json.write_text(json.dumps(result, indent=2), encoding="utf-8")
    print(f"JSON: {args.json}")
    return 0 if report.passed else 1


if __name__ == "__main__":
    sys.exit(main())