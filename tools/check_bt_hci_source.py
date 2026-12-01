#!/usr/bin/env python3
"""Static gate for the BT HCI probe source (host-only)."""
from pathlib import Path
import re
import sys

# hci6 moved the probe out of the seed and into the chain tail
# (0690-pandora-bt-hci-probe.patch): a seed that carries it fights 0602/0620/...
# and the chain has to be replayed from a drifted baseline. The gate therefore
# takes the file that will actually be compiled -- the post-chain
# bsd/dev/pandora_bt.c -- and asserts the seed is clean of it.
ROOT = Path(__file__).resolve().parents[1]
SEED = ROOT / "xnu/patches/seed3/xnu/bsd/dev/pandora_bt.c"
SRC = Path(sys.argv[1]) if len(sys.argv) > 1 else SEED


def check(s: str):
    checks = []
    checks.append(("bt_hci_read_local_version", "bt_hci_read_local_version[4] = {0x01, 0x01, 0x10, 0x00}" in s))
    checks.append(("bt_hci_read_bd_addr", "bt_hci_read_bd_addr[4] = {0x01, 0x09, 0x10, 0x00}" in s))
    checks.append(("bt_hci_cmd", "bt_hci_cmd(const uint8_t *pkt" in s))
    checks.append(("bt_hci_probe", "bt_hci_probe(void)" in s))
    checks.append(("strict_opcode", "rx[4] != pkt[1] || rx[5] != pkt[2]" in s))
    checks.append(("strict_status", "return status == 0 ? 0 : EIO;" in s))
    checks.append(("probe_after_level20", "if (!err && bt_hci_on) {\n\t\t\t\t\t\t\terr = bt_hci_probe();" in s))
    checks.append(("no_legacy_probe", "bt_try_hci_reset()" not in s.split("bt_hci_probe(void)", 1)[-1].split("Android PeriPatchDLManager")[0]))
    checks.append(("braces", s.count("{") == s.count("}")))
    if SRC != SEED:
        checks.append(("seed_clean", "bt_hci_probe(void)" not in
                       SEED.read_text(encoding="utf-8", errors="replace")))
    return checks


def main():
    s = SRC.read_text(encoding="utf-8", errors="replace")
    checks = check(s)
    fails = [n for n, ok in checks if not ok]
    for n, ok in checks:
        print(("PASS " if ok else "FAIL ") + n)
    print("RESULT %d/%d PASS" % (len(checks) - len(fails), len(checks)))
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
