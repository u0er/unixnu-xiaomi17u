#!/usr/bin/env python3
"""P4m candidate: P4c's post-copy pins must be *executed*, not modelled.

Reads the same two artefacts the live gate reads (ci/patch_preflight.sh and
.github/workflows/xnu.yml), parses the staging `sed` program, and applies it with
POSIX `s///` semantics (first occurrence per line unless `g`, `&`/`\\&` expansion
in the replacement). The resulting sha256 must equal the pinned
`post_copy_sha256`; nothing is compared against `str.replace`.

Refuses (exit 2) to model a program it cannot execute literally: a pattern with
active regex metacharacters, a non-`s` command, or an unsupported flag must be
verified with a real sed instead of silently degraded.

Usage: p4m_check.py --root ROOT [--preflight P] [--workflow W] [--patches D] [--verdict F]
"""
import argparse
import hashlib
import pathlib
import re
import sys


def sha(b):
    return hashlib.sha256(b).hexdigest()


def parse_pre(text):
    def one(pat):
        m = re.search(pat, text, re.S)
        if not m:
            raise SystemExit("P4M: missing %r" % pat)
        return m.group(1)
    table = one(r"SCRIPT_PIN_TABLE='(.*?)'\n")
    match = one(r"SCRIPT_RW_MATCH='(.*?)'\n")
    repl = one(r"SCRIPT_RW_REPLACE='(.*?)'\n")
    rows = {}
    for line in table.splitlines():
        if not line.strip():
            continue
        f = line.split("|")
        if len(f) < 5:
            raise SystemExit("P4M: malformed row %r" % line)
        rows[f[0]] = dict(bytes=int(f[1]), sha256=f[2], post=f[3], sites=int(f[4]))
    return match, repl, rows


def unescape(pat):
    out, i = [], 0
    while i < len(pat):
        if pat[i] == "\\" and i + 1 < len(pat):
            out.append(pat[i + 1]); i += 2
        else:
            out.append(pat[i]); i += 1
    return "".join(out)


def has_active_meta(pat):
    """True if the escaped BRE still contains an active metacharacter."""
    i = 0
    while i < len(pat):
        c = pat[i]
        if c == "\\":
            i += 2
            continue
        if c in ".^$*[]":
            return True
        if c == "\\":
            return True
        i += 1
    return False


def parse_program(prog):
    cmds, i, n = [], 0, len(prog)
    while i < n:
        while i < n and prog[i] in " \t;":
            i += 1
        if i >= n:
            break
        if prog[i] != "s":
            raise SystemExit("P4M: non-s command at %d (%r)" % (i, prog[i:i + 12]))
        d = prog[i + 1]; i += 2
        fields, cur = [], []
        while len(fields) < 2:
            if i >= n:
                raise SystemExit("P4M: unterminated s command")
            c = prog[i]
            if c == "\\" and i + 1 < n:
                cur.append(c); cur.append(prog[i + 1]); i += 2
            elif c == d:
                fields.append("".join(cur)); cur = []; i += 1
            else:
                cur.append(c); i += 1
        flags = []
        while i < n and prog[i] not in ";":
            flags.append(prog[i]); i += 1
        flags = "".join(flags).strip()
        if any(f not in "g" for f in flags):
            raise SystemExit("P4M: unsupported flag %r; verify with real sed" % flags)
        if has_active_meta(fields[0]):
            raise SystemExit("P4M: pattern has active regex metacharacters; verify with real sed")
        cmds.append((unescape(fields[0]), unescape(fields[1]), "g" in flags))
    if not cmds:
        raise SystemExit("P4M: empty program")
    return cmds


def expand(match, repl):
    out, i = [], 0
    while i < len(repl):
        c = repl[i]
        if c == "\\" and i + 1 < len(repl):
            n = repl[i + 1]
            out.append("&" if n == "&" else ("\\" if n == "\\" else n)); i += 2
        elif c == "&":
            out.append(match); i += 1
        else:
            out.append(c); i += 1
    return "".join(out)


def run(text, cmds):
    out = []
    for line in text.splitlines(keepends=True):
        for pat, repl, glob in cmds:
            r = expand(pat, repl)
            if glob:
                line = line.replace(pat, r)
            else:
                k = line.find(pat)
                if k >= 0:
                    line = line[:k] + r + line[k + len(pat):]
        out.append(line)
    return "".join(out)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--root", required=True)
    ap.add_argument("--preflight", default="ci/patch_preflight.sh")
    ap.add_argument("--workflow", default=".github/workflows/xnu.yml")
    ap.add_argument("--patches", default="xnu/patches")
    ap.add_argument("--verdict")
    a = ap.parse_args()
    root = pathlib.Path(a.root)
    match, repl, rows = parse_pre((root / a.preflight).read_text(encoding="utf-8"))
    wf = (root / a.workflow).read_text(encoding="utf-8")
    programs = []
    for line in wf.splitlines():
        programs += re.findall(r"sed -i '' '([^']*)' dxb/patches/\*\.sh", line)
    bad = []
    if len(programs) != 1:
        bad.append("expected exactly one staging sed program, got %d" % len(programs))
    cmds = parse_program(programs[0]) if programs else []
    # the one substitution P4c claims to model must be the program's first command
    if cmds:
        p0 = cmds[0]
        if p0[0] != match or p0[1] != repl:
            bad.append("program command 1 (%r -> %r) is not the pinned constant pair" % (p0[0], p0[1]))
        if len(cmds) > 1:
            bad.append("program carries %d commands; P4c models only one" % len(cmds))
    d = root / a.patches
    on_disk = sorted(p.name for p in d.glob("*.sh") if p.is_file())
    for name in on_disk:
        if name not in rows:
            bad.append("unpinned script on disk: %s" % name)
    for name in rows:
        if name not in on_disk:
            bad.append("pinned script missing: %s" % name)
    checked = 0
    for name in on_disk:
        if name not in rows:
            continue
        r = rows[name]
        raw = (d / name).read_bytes()
        text = raw.decode("utf-8")
        if len(raw) != r["bytes"] or sha(raw) != r["sha256"]:
            bad.append("%s repo bytes/sha drift" % name)
            continue
        if text.count(match) != r["sites"]:
            bad.append("%s sites=%d pinned %d" % (name, text.count(match), r["sites"]))
        post = sha(run(text, cmds).encode("utf-8"))
        if post != r["post"]:
            bad.append("%s executed post=%s pinned %s" % (name, post[:16], r["post"][:16]))
        maxline = max((line.count(match) for line in text.splitlines()), default=0)
        glob = any(c[2] for c in cmds)
        if maxline > 1 and not glob:
            bad.append("%s has %d occurrences on one line and the program has no g flag" % (name, maxline))
        checked += 1
    if bad:
        for b in bad:
            print("P4M FAIL " + b)
    else:
        print("P4M OK %d scripts executed through %s; post-copy pins byte-faithful"
              % (checked, programs[0]))
    if a.verdict:
        pathlib.Path(a.verdict).write_bytes(("bad=%d checked=%d\n" % (len(bad), checked)).encode())
    return 0 if not bad else 1


if __name__ == "__main__":
    sys.exit(main())