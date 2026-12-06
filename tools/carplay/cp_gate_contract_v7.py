#!/usr/bin/env python3
"""cp_gate_contract_v7.py -- composite verdict: v4 protocol ladder + v5 binding.

Why this file exists
--------------------
v5 (``cp_gate_contract_v5.py``) repaired the producer/consumer binding and the
typed strict view, but it is **not a superset of v4**: ``judge_timing_dir`` and
``judge_strict`` never read ``prearm_rc.txt``, ``capture_rc`` or
``d6-device-frame.json``, and its strict view ignores the producer's
``verdict`` field.  Wiring v5 alone into the runner would therefore silently
drop four independent checks (PRC, capture_rc, D6/protocol, strict verdict).

This contract keeps v5 as the *binding normalizer* and delegates the hardware
ladder to v4:

  1. v5 reads the producer document (lane40 and lane39 schemas), refuses NaN /
     duplicate keys / alias conflicts, and types the D2-D5 flags.
  2. If v5's timing is a real failure or PREARM_MISSING, that is the verdict.
  3. Otherwise v4.judge() is called with v5's canonical timing (mapped to the
     lane40 "ARMED_IN_BUDGET" shape) and v5's typed strict view.  v4 then
     applies PRC, capture sidecar, D2-D5 and D6.
  4. A lane39 run that reaches PROTOCOL_PASS is downgraded to
     ``ARMED_IN_BUDGET_LEGACY`` / 13: its pre-boot proof is start-only.

v7 adds the missing anti-laundering check
-----------------------------------------
The v6 composite fed v5's canonical timing to v4 for **every** document.  A
document that declares ``schema`` ``carplay40-prearm/1`` but writes only the
lane39 alias keys (``t_seen_wall`` ...) was silently remapped by v5 into the
lane40 shape, so v4 saw a complete lane40 timeline and returned
``PROTOCOL_PASS`` even though v4's own reader returns ``FAIL_NO_DEVICE`` for
the same directory.  That is a composite-only PASS path: v6 promotes a
document the native protocol ladder refuses.

v7 therefore records v4's *unmapped* result and refuses to issue PASS for a
lane40-schema document whose raw v4 timing is not ``ARMED_IN_BUDGET``.  The
lane39 downgrade path is unchanged: v4's raw ``FAIL_NO_DEVICE`` there is the
expected schema mismatch, not a contradiction.

A composite PASS therefore requires *both* v4 PROTOCOL_PASS (device frame
present) and v5 PASS (typed strict + binding), **and** for a lane40 document
that v4's native reader independently agrees the timeline is
``ARMED_IN_BUDGET``.  Every other combination stays non-zero.

Exit vocabulary (also the runner's band source):
    0  PASS                        (v4 PROTOCOL_PASS + v5 PASS)
   10  WIRE_PASS                   (no device-direction frame)
   11  TRIAL_READY                 (strict input absent; defensive, normally
                                    unreachable because v5 maps absence to 4)
   13  ARMED_IN_BUDGET_LEGACY      (lane39 producer document)
    4  D2_D5_FAIL
    3  PREARM_MISSING
    2  TRIAL_PREREQ_FAIL / timing failure
   12  INCONCLUSIVE / contract mismatch

Never raises on bad input: every malformed artifact becomes INCONCLUSIVE/12.

``--require`` and ``--identity`` are the runner's pre-boot binding points.
"""

import argparse
import hashlib
import importlib.util
import json
import os
import subprocess
import sys

SCHEMA = 'carplay-gate-contract/7'
HERE = os.path.dirname(os.path.abspath(__file__))
DEFAULT_V4 = os.path.join(HERE, 'cp_gate_contract_v4.py')
DEFAULT_V5 = os.path.join(HERE, 'cp_gate_contract_v5.py')

#: Both dependencies are pinned by bytes.  v5 itself pins v4, so a modified v4
#: already makes v5 refuse; pinning it here too keeps the composite's identity
#: honest when it is copied without v5's neighbour.
DEP_V4_SHA = '76446f5756a9e6ac5ffc85d18e01f6f0cff810da693b92a947fbd3f4c55a97e8'
DEP_V5_SHA = 'e29f992ac66fac85ba065341a84ec06214f7abd784723c583060c018ed39efbf'
ACCEPTED_CONTRACTS = ('carplay-gate-contract/4', 'carplay-gate-contract/5',
                      'carplay-gate-contract/6', 'carplay-gate-contract/7')

VERDICT_EXIT = {
    'PASS': 0,
    'WIRE_PASS': 10,
    'TRIAL_READY': 11,
    'TRIAL_PREREQ_FAIL': 2,
    'D2_D5_FAIL': 4,
    'PREARM_MISSING': 3,
    'ARMED_IN_BUDGET_LEGACY': 13,
    'INCONCLUSIVE': 12,
    'TIMING_FAIL': 2,
}
VOCABULARY = frozenset(VERDICT_EXIT)

_V4 = None
_V5 = None


class ContractError(Exception):
    """A dependency is missing or its bytes do not match the pin."""


def sha256(b):
    return hashlib.sha256(b).hexdigest()


def _load_module(path, expected, label):
    try:
        with open(path, 'rb') as f:
            raw = f.read()
    except OSError as exc:
        raise ContractError('CONTRACT_%s_UNREADABLE_%s' % (label, type(exc).__name__))
    digest = sha256(raw)
    if digest != expected:
        raise ContractError('CONTRACT_%s_SHA_MISMATCH_%s' % (label, digest[:12]))
    spec = importlib.util.spec_from_file_location('cp_contract_%s' % label.lower(), path)
    if spec is None or spec.loader is None:
        raise ContractError('CONTRACT_%s_IMPORT_FAILED' % label)
    mod = importlib.util.module_from_spec(spec)
    try:
        spec.loader.exec_module(mod)
    except Exception as exc:  # pragma: no cover - defensive, pinned bytes
        raise ContractError('CONTRACT_%s_IMPORT_%s' % (label, type(exc).__name__))
    return mod


def load_v4(path=None):
    global _V4
    if _V4 is None or path is not None:
        _V4 = _load_module(path or DEFAULT_V4, DEP_V4_SHA, 'V4')
    return _V4


def load_v5(path=None):
    global _V5
    if _V5 is None or path is not None:
        _V5 = _load_module(path or DEFAULT_V5, DEP_V5_SHA, 'V5')
    return _V5


def _finish(out, verdict, reasons=None, warnings=None):
    out['verdict'] = verdict
    out['exit'] = VERDICT_EXIT.get(verdict, 12)
    if reasons:
        for r in reasons:
            if r and r not in out['reasons']:
                out['reasons'].append(r)
    if warnings:
        for w in warnings:
            if w and w not in out['warnings']:
                out['warnings'].append(w)
    return out


def _strict_arg(strict):
    """Translate v5's typed strict view into the dict v4.judge() consumes.

    ``absent`` becomes ``{}`` so v4 reaches D2_D5_FAIL rather than TRIAL_READY:
    v5's contract treats an absent strict input as "D2-D5 not proven", and the
    composite must not be weaker than v5.
    """
    if strict.get('state') == 'absent':
        return {}
    return {
        'strict_pass': strict.get('strict_pass'),
        'verdict': strict.get('verdict'),
        'D1': strict.get('D1'),
        'D2': strict.get('D2'),
        'D3': strict.get('D3'),
        'D4': strict.get('D4'),
        'D5': strict.get('D5'),
    }


def judge(rundir):
    """Composite verdict.  Never raises; malformed input -> INCONCLUSIVE/12."""
    out = {'schema': SCHEMA, 'kind': 'verdict',
           'rundir': os.path.abspath(rundir), 'components': {}, 'checks': {},
           'reasons': [], 'warnings': [], 'verdict': None, 'exit': None}
    try:
        return _judge(rundir, out)
    except ContractError as exc:
        return _finish(out, 'INCONCLUSIVE', [str(exc)])
    except Exception as exc:  # a malformed artifact must never crash the runner
        return _finish(out, 'INCONCLUSIVE',
                       ['COMPOSITE_EXCEPTION_%s' % type(exc).__name__])


def _judge(rundir, out):
    v4 = load_v4()
    v5 = load_v5()

    timing = v5.judge_timing_dir(rundir)
    strict = v5.judge_strict(rundir)
    out['components']['v5_timing'] = {
        'schema': timing.get('schema'), 'verdict': timing.get('verdict'),
        'family': timing.get('family'), 'reasons': timing.get('reasons', []),
        'warnings': timing.get('warnings', []),
        'preproof_basis': timing.get('preproof_basis'),
        'offsets': timing.get('offsets', {}),
    }
    out['components']['v5_strict'] = {
        'present': strict.get('present'), 'state': strict.get('state'),
        'd2_d5': strict.get('d2_d5'), 'verdict': strict.get('verdict'),
        'reasons': strict.get('reasons', []),
    }
    out['family'] = timing.get('family')
    out['checks']['v5_timing_ok'] = timing.get('verdict') in (
        'ARMED_IN_BUDGET', 'ARMED_IN_BUDGET_LEGACY')
    out['checks']['v5_strict_ok'] = bool(strict.get('d2_d5'))

    tv = timing.get('verdict')
    if tv == 'PREARM_MISSING':
        return _finish(out, 'PREARM_MISSING',
                       ['V5_TIMING_PREARM_MISSING'] + list(timing.get('reasons', [])))
    if tv == 'INCONCLUSIVE':
        return _finish(out, 'INCONCLUSIVE',
                       ['V5_TIMING_INCONCLUSIVE'] + list(timing.get('reasons', [])),
                       timing.get('warnings'))
    if tv not in ('ARMED_IN_BUDGET', 'ARMED_IN_BUDGET_LEGACY'):
        return _finish(out, 'TIMING_FAIL', ['V5_TIMING_%s' % tv])

    st = strict.get('state')
    if st in ('invalid', 'unreadable', 'ambiguous'):
        return _finish(out, 'INCONCLUSIVE',
                       ['V5_STRICT_%s' % str(st).upper()] + list(strict.get('reasons', [])))

    v4out = v4.judge(rundir, timing={'verdict': 'ARMED_IN_BUDGET'},
                     strict=_strict_arg(strict))
    # The unmapped v4 call is evidence, not a second vote: on a lane39 run it
    # says FAIL_NO_DEVICE (schema mismatch) even though the mapped call can
    # reach PROTOCOL_PASS.  Recording both makes the downgrade auditable.
    try:
        raw = v4.judge(rundir)
        out['components']['v4_raw'] = {
            'verdict': raw.get('verdict'), 'exit': raw.get('exit'),
            'timing_verdict': raw.get('timing_verdict'),
            'checks': raw.get('checks'),
            'reasons': list(raw.get('reasons', []))[:4]}
    except Exception as exc:  # pragma: no cover - v4.judge is non-raising
        raw = {'error': type(exc).__name__}
        out['components']['v4_raw'] = raw
    out['components']['v4'] = {
        'verdict': v4out.get('verdict'), 'exit': v4out.get('exit'),
        'checks': v4out.get('checks'), 'reasons': v4out.get('reasons', []),
        'timing_verdict': v4out.get('timing_verdict'),
        'strict_verdict': v4out.get('strict_verdict'),
        'd6': v4out.get('d6'),
    }
    out['checks']['v4_protocol_pass'] = v4out.get('verdict') == 'PROTOCOL_PASS'
    out['checks']['d2_d5'] = bool(v4out.get('checks', {}).get('d2_d5'))
    out['warnings'].extend(timing.get('warnings', []))

    # v7: a lane40 document must also agree with v4's *native* reader.  v5's
    # canonicalizer accepts lane39 aliases; for a document that declares the
    # lane40 schema, that remap can turn v4's FAIL_NO_DEVICE into a mapped
    # PASS.  lane39 is exempt because its raw FAIL_NO_DEVICE is the schema
    # mismatch the legacy downgrade already records.
    raw_timing = raw.get('timing_verdict') if isinstance(raw, dict) else None
    out['checks']['v4_raw_timing_ok'] = raw_timing == 'ARMED_IN_BUDGET'
    if timing.get('family') == 'lane40' and raw_timing != 'ARMED_IN_BUDGET':
        return _finish(out, 'INCONCLUSIVE',
                       ['V4_RAW_TIMING_%s' % raw_timing,
                        'V5_CANONICAL_TIMING_%s' % tv])

    verdict = v4out.get('verdict')
    if verdict == 'INCONCLUSIVE':
        return _finish(out, 'INCONCLUSIVE', list(v4out.get('reasons', [])))
    if verdict == 'PROTOCOL_PASS':
        if tv == 'ARMED_IN_BUDGET_LEGACY':
            return _finish(out, 'ARMED_IN_BUDGET_LEGACY',
                           ['V5_LEGACY_PREPROOF', 'V4_PROTOCOL_PASS'],
                           ['PRODUCER_PREPROOF_BASIS_%s' % timing.get('preproof_basis')])
        return _finish(out, 'PASS', ['V4_PROTOCOL_PASS', 'V5_BINDING_PASS'])
    if verdict == 'WIRE_PASS':
        return _finish(out, 'WIRE_PASS', list(v4out.get('reasons', [])))
    if verdict == 'TRIAL_READY':
        return _finish(out, 'TRIAL_READY', list(v4out.get('reasons', [])))
    if verdict == 'TRIAL_PREREQ_FAIL':
        return _finish(out, 'TRIAL_PREREQ_FAIL', list(v4out.get('reasons', [])))
    if verdict == 'D2_D5_FAIL':
        return _finish(out, 'D2_D5_FAIL', list(v4out.get('reasons', [])))
    if isinstance(verdict, str) and verdict.startswith('FAIL'):
        return _finish(out, 'TIMING_FAIL', ['V4_%s' % verdict])
    return _finish(out, 'INCONCLUSIVE',
                   ['V4_UNKNOWN_VERDICT_%r' % verdict])


def check_contract(path, expect_sha=None):
    """Run a contract's --identity and bind it to its file bytes."""
    try:
        with open(path, 'rb') as f:
            raw = f.read()
    except OSError as exc:
        return 'CONTRACT_UNREADABLE_%s' % type(exc).__name__, None
    digest = sha256(raw)
    if expect_sha and digest != expect_sha.lower():
        return 'CONTRACT_SHA_MISMATCH_%s' % digest[:12], None
    try:
        p = subprocess.run([sys.executable, '-B', path, '--identity'],
                           capture_output=True, text=True, timeout=120)
    except (OSError, subprocess.SubprocessError) as exc:
        return 'CONTRACT_IDENTITY_SPAWN_%s' % type(exc).__name__, None
    if p.returncode != 0:
        return 'CONTRACT_IDENTITY_RC_%d' % p.returncode, None
    try:
        obj = json.loads(p.stdout)
    except ValueError as exc:
        return 'CONTRACT_IDENTITY_JSON_%s' % type(exc).__name__, None
    if not isinstance(obj, dict):
        return 'CONTRACT_IDENTITY_NOT_OBJECT', None
    if obj.get('schema') not in ACCEPTED_CONTRACTS:
        return 'CONTRACT_SCHEMA_%s' % obj.get('schema'), None
    if obj.get('sha256') != digest:
        return 'CONTRACT_SELF_SHA_MISMATCH', None
    return None, {'schema': obj['schema'], 'sha256': digest,
                  'file': os.path.abspath(path)}


def identity():
    with open(os.path.abspath(__file__), 'rb') as f:
        own = sha256(f.read())
    info = {'schema': SCHEMA, 'sha256': own,
            'dep_v4_pinned': DEP_V4_SHA, 'dep_v5_pinned': DEP_V5_SHA,
            'accepted_contracts': list(ACCEPTED_CONTRACTS),
            'verdict_exit': VERDICT_EXIT}
    for label, loader in (('v4', load_v4), ('v5', load_v5)):
        try:
            loader()
            info['dep_%s_ok' % label] = True
        except ContractError as exc:
            info['dep_%s_ok' % label] = False
            info['dep_%s_error' % label] = str(exc)
    return info


def _write_json(path, out):
    text = json.dumps(out, indent=1, allow_nan=False)
    with open(path, 'w', encoding='utf-8') as f:
        f.write(text + '\n')


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('rundir', nargs='?')
    ap.add_argument('--combine', action='store_true',
                    help='accepted for CLI compatibility; the composite is always combined')
    ap.add_argument('--json', default=None)
    ap.add_argument('--identity', action='store_true')
    ap.add_argument('--require', default=None, metavar='CONTRACT_PY')
    ap.add_argument('--expect-sha', default=None)
    ap.add_argument('--selftest', action='store_true')
    a = ap.parse_args()
    if a.identity:
        print(json.dumps(identity(), sort_keys=True))
        return 0
    if a.require:
        err, info = check_contract(a.require, a.expect_sha)
        print(json.dumps({'ok': err is None, 'error': err, 'contract': info},
                         sort_keys=True))
        return 0 if err is None else 12
    if a.selftest:
        return selftest()
    if not a.rundir or not os.path.isdir(a.rundir):
        print('usage: cp_gate_contract_v6.py RUNDIR [--json OUT]', file=sys.stderr)
        return 12
    out = judge(a.rundir)
    try:
        text = json.dumps(out, indent=1, allow_nan=False)
    except ValueError:
        out = {'schema': SCHEMA, 'kind': 'verdict', 'verdict': 'INCONCLUSIVE',
               'exit': 12, 'reasons': ['OUTPUT_NON_FINITE']}
        text = json.dumps(out, indent=1, allow_nan=False)
    print(text)
    if a.json:
        _write_json(a.json, out)
    return int(out['exit'])


def _selftest_fixture(root, name, prearm, strict=True, d6=True, prc='0',
                      capture=0):
    v4 = load_v4()
    d = os.path.join(root, name)
    os.makedirs(d, exist_ok=True)
    prearm = dict(prearm)
    prearm['capture_rc'] = capture
    with open(os.path.join(d, 'prearm.json'), 'w', encoding='utf-8') as f:
        json.dump(prearm, f)
    if strict is True:
        strict = {'strict_pass': True, 'verdict': 'PASS', 'D1': True, 'D2': True,
                  'D3': True, 'D4': True, 'D5': True}
    if strict is not None:
        with open(os.path.join(d, 'd2-d5-strict.json'), 'w', encoding='utf-8') as f:
            json.dump(strict, f)
    with open(os.path.join(d, 'boot_epoch.txt'), 'w', encoding='utf-8') as f:
        f.write('1010')
    with open(os.path.join(d, 'boot_cmd_start.txt'), 'w', encoding='utf-8') as f:
        f.write('1009.0')
    with open(os.path.join(d, 'prearm_rc.txt'), 'w', encoding='utf-8') as f:
        f.write(str(prc))
    if d6:
        frame = v4._make_frame(b'\x40\x40\x00\x06\x1d\x01', seq=7, control=0,
                               ack=99, session=10)
        stream = v4.DETECT + frame
        with open(os.path.join(d, 'ep81.bin'), 'wb') as f:
            f.write(stream)
        with open(os.path.join(d, 'OUT.bin'), 'wb') as f:
            f.write(stream)
        with open(os.path.join(d, 'reply.bin'), 'wb') as f:
            f.write(bytes.fromhex(v4.REPLY_HEX))
        claim = {'schema': v4.D6_SCHEMA, 'direction': 'device_to_host',
                 'artifact': 'ep81.bin', 'offset': len(v4.DETECT),
                 'bytes_hex': frame.hex(),
                 'after_host_reply_sha256': v4.sha256(bytes.fromhex(v4.REPLY_HEX))}
        with open(os.path.join(d, 'd6-device-frame.json'), 'w', encoding='utf-8') as f:
            json.dump(claim, f)
    return d


def selftest():
    import tempfile
    root = tempfile.mkdtemp(prefix='cp-v6-selftest-')
    lane40 = {
        'schema': 'carplay40-prearm/1',
        'prewarm_start_wall': 940.0, 'prewarm_ready_wall': 950.0,
        'seen_wall': 1011.2, 'attach_start_wall': 1011.25,
        'attach_done_wall': 1011.6, 'attach_rc': 0,
        't_open_wall': 1011.8, 'setconfig_wall': 1011.9,
        't_claim0_wall': 1012.0, 't_readers_wall': 1012.1,
        'armed': True, 'raw_setconfig_rc': 0, 'config_value': 1,
        'capture_rc': 0,
    }
    lane39 = {
        'schema': 'carplay39-prearm/1', 't_start_wall': 940.0,
        't_seen_wall': 1011.2, 't_attached_wall': 1011.6,
        't_setconfig_wall': 1011.9, 'attach_rc': 0, 'armed': True,
        'raw_setconfig_rc': 0, 'config_value': 1, 'capture_rc': 0,
    }
    alias_only_lane40 = {
        'schema': 'carplay40-prearm/1',
        'prewarm_start_wall': 940.0, 'prewarm_ready_wall': 950.0,
        't_seen_wall': 1011.2, 't_attach_start_wall': 1011.25,
        't_attached_wall': 1011.6, 'attach_rc': 0,
        't_open_wall': 1011.8, 't_setconfig_wall': 1011.9,
        't_claim0_wall': 1012.0, 't_readers_wall': 1012.1,
        'armed': True, 'raw_setconfig_rc': 0, 'config_value': 1,
        'capture_rc': 0,
    }
    cases = [
        ('pass', lane40, True, True, '0', 0),
        ('no_d6', lane40, True, False, '0', 0),
        ('prc5', lane40, True, True, '5', 0),
        ('capture1', lane40, True, True, '0', 1),
        ('strict_verdict_fail', lane40,
         {'strict_pass': True, 'verdict': 'FAIL', 'D1': True, 'D2': True,
          'D3': True, 'D4': True, 'D5': True}, True, '0', 0),
        ('legacy', lane39, True, True, '0', 0),
        ('legacy_no_d6', lane39, True, False, '0', 0),
        ('missing_strict', lane40, None, True, '0', 0),
        ('alias_only_lane40', alias_only_lane40, True, True, '0', 0),
    ]
    expect = {'pass': 0, 'no_d6': 10, 'prc5': 2, 'capture1': 2,
              'strict_verdict_fail': 4, 'legacy': 13, 'legacy_no_d6': 10,
              'missing_strict': 4, 'alias_only_lane40': 12}
    got = {}
    for name, prearm, strict, d6, prc, cap in cases:
        d = _selftest_fixture(root, name, prearm, strict, d6, prc, cap)
        v = judge(d)
        got[name] = v['exit']
        assert v['exit'] == expect[name], (name, v['verdict'], v['exit'], v['reasons'])
    print('selftest OK: ' + ' '.join('%s=%d' % (k, got[k]) for k in expect))
    print('selftest OK: %d fixtures' % len(expect))
    return 0


if __name__ == '__main__':
    sys.exit(main())