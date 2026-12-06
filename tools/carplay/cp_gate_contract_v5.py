#!/usr/bin/env python3
"""cp_gate_contract_v5.py -- producer-aware composition contract for the
carplay40 runner (timing judge + typed D2-D5 + contract identity gate).

v4 closed the *encoding* fail-opens of the consumer (duplicate keys, non-finite
numbers, Unicode sidecars, reply shape).  v5 closes the *binding* fail-opens:

  producer schema  The only real on-disk run (lane45/46, schema
                   ``carplay39-prearm/1``) writes ``t_seen_wall`` /
                   ``t_start_wall`` / ``t_attached_wall`` / ``t_setconfig_wall``.
                   carplay40_gate.py and v4 read only ``seen_wall`` /
                   ``prewarm_start_wall`` / ``attach_done_wall`` /
                   ``setconfig_wall``, so a run whose host path completed at
                   +7.8 / +10.3 / +10.7 s is judged ``NO_DEVICE``.  v5 consumes
                   both producer schemas explicitly, rejects alias conflicts,
                   and never infers one key from another.

  proof strength  ``carplay39-prearm/1`` has no ``prewarm_ready_wall``: it can
                   prove "agent started before boot", not "agent was ready
                   before boot".  v5 reports that as
                   ``ARMED_IN_BUDGET_LEGACY`` (exit 13), never as the lane40
                   ``ARMED_IN_BUDGET`` / ``PASS``.

  typed verdict   ``armed`` must be JSON true, ``raw_setconfig_rc`` and
                   ``config_value`` must be JSON ints, ``strict_pass`` and
                   D2..D5 must be JSON booleans.  ``"armed": "false"``,
                   ``"strict_pass": "false"`` and ``raw_setconfig_rc: false``
                   are INCONCLUSIVE, not PASS.

  identity        ``--require`` runs a contract's ``--identity``, pins its
                   file sha, and refuses unknown schemas.  v5 itself refuses to
                   run unless the v4 dependency matches its pinned sha, so a
                   change-set that edits one file cannot silently feed v5.

Verdicts (timing): ARMED_IN_BUDGET, ARMED_IN_BUDGET_LEGACY, PREARM_NOT_BEFORE_BOOT,
NO_DEVICE, ATTACH_FAILED, ATTACH_LATE, NOT_ARMED, SETCONFIG_LATE,
PREARM_MISSING, INCONCLUSIVE.  Exit: 0 (full-budget pass), 13 (in budget but
schema cannot prove ready-before-boot), 2 (timing fail), 3 (missing input),
4 (D2-D5 fail), 12 (evidence unreadable / ambiguous / identity mismatch).
"""

import argparse
import hashlib
import importlib.util
import json
import os
import subprocess
import sys

SCHEMA = 'carplay-gate-contract/5'
BUDGET_S = 20.0
TARGETS = {'seen_s': 3.0, 'attach_s': 5.0, 'setconfig_s': 6.0}
D6_UNUSED = None

HERE = os.path.dirname(os.path.abspath(__file__))
DEFAULT_V4 = os.path.join(HERE, 'cp_gate_contract_v4.py')
#: v4 is a *pinned dependency*: its strict loader decides which artifacts are
#: readable.  Editing v4 without updating this pin makes v5 refuse to judge.
DEP_V4_SHA = 'e121ef85c3f75087623a2bc1302b15777bb86a96e36716b982999f1d47bc1dc6'
ACCEPTED_CONTRACTS = ('carplay-gate-contract/4', 'carplay-gate-contract/5')

VERDICT_EXIT = {
    'PASS': 0,
    'ARMED_IN_BUDGET': 0,
    'ARMED_IN_BUDGET_LEGACY': 13,
    'PREARM_MISSING': 3,
    'D2_D5_FAIL': 4,
    'INCONCLUSIVE': 12,
}
TIMING_FAIL = 2

#: Producer schemas that may write prearm.json.  Unknown values are refused
#: instead of being coerced to the lane40 shape.
PRODUCER_SCHEMAS = {
    'carplay40-prearm/1': 'lane40',
    'carplay39-prearm/1': 'lane39',
}
#: canonical lane40 key -> lane39 alias.  Both are wall-clock values in the
#: same clock domain as boot_epoch/boot_cmd_start.
ALIASES = {
    'prewarm_start_wall': 't_start_wall',
    'prewarm_ready_wall': 't_ready_wall',
    'seen_wall': 't_seen_wall',
    'attach_start_wall': 't_attach_start_wall',
    'attach_done_wall': 't_attached_wall',
    't_open_wall': 't_open_wall',
    'setconfig_wall': 't_setconfig_wall',
    't_claim0_wall': 't_claim0_wall',
    't_readers_wall': 't_readers_wall',
}
TIMESTAMP_FIELDS = tuple(ALIASES)
INT_FIELDS = ('attach_rc', 'raw_setconfig_rc', 'config_value')
STRICT_FIELDS = ('D1', 'D2', 'D3', 'D4', 'D5')


class _V4Missing(Exception):
    pass


_V4_CACHE = {}


def sha256(b):
    return hashlib.sha256(b).hexdigest()


def load_v4(path=None):
    """Import the pinned v4 module; raise _V4Missing on any mismatch."""
    path = path or os.environ.get('CP_V5_CONTRACT_V4') or DEFAULT_V4
    if path in _V4_CACHE:
        return _V4_CACHE[path]
    try:
        with open(path, 'rb') as f:
            raw = f.read()
    except OSError as exc:
        raise _V4Missing('DEP_V4_UNREADABLE_%s' % type(exc).__name__)
    digest = sha256(raw)
    if digest != DEP_V4_SHA:
        raise _V4Missing('DEP_V4_SHA_MISMATCH_%s' % digest[:12])
    spec = importlib.util.spec_from_file_location('cp_gate_contract_v4_pinned', path)
    mod = importlib.util.module_from_spec(spec)
    try:
        spec.loader.exec_module(mod)
    except Exception as exc:  # noqa: BLE001 - dependency must fail closed
        raise _V4Missing('DEP_V4_IMPORT_%s' % type(exc).__name__)
    _V4_CACHE[path] = mod
    return mod


def parse_json_text_state(text):
    """Strict parse of in-memory JSON (contract identity stdout)."""
    v4 = load_v4()
    try:
        obj = json.loads(text, object_pairs_hook=v4._pairs_no_dup,
                         parse_float=v4._finite_float,
                         parse_constant=v4._reject_constant)
    except v4._DuplicateKey as exc:
        return 'ambiguous', None, 'duplicate_key:%s' % exc
    except v4._NonFinite as exc:
        return 'ambiguous', None, 'non_finite:%s' % exc
    except (ValueError, UnicodeError, RecursionError) as exc:
        return 'unreadable', None, type(exc).__name__
    return 'ok', obj, None


def read_float_state(path):
    """('absent', None) | ('bad', detail) | ('ok', finite float)."""
    try:
        with open(path, 'r', encoding='utf-8') as f:
            text = f.read().strip()
    except FileNotFoundError:
        return 'absent', None
    except (OSError, UnicodeError) as exc:
        return 'bad', type(exc).__name__
    try:
        value = float(text)
    except ValueError:
        return 'bad', 'not_float'
    if value != value or value in (float('inf'), float('-inf')):
        return 'bad', 'non_finite'
    return 'ok', value


def find_timeline(rundir):
    for name in ('prearm.json', 'host-timeline.json'):
        p = os.path.join(rundir, name)
        if os.path.isfile(p):
            return p
    return None


def normalize_timeline(doc, epoch):
    """Canonical lane40 keys from either producer schema, or a refusal.

    Returns (state, canonical, detail) with state in
    ``ok | not_object | unknown_schema | alias_conflict | epoch_conflict``.
    Absent values stay absent: no value is inferred from an offset field.
    """
    if not isinstance(doc, dict):
        return 'not_object', None, type(doc).__name__
    schema = doc.get('schema')
    if schema is not None:
        if not isinstance(schema, str):
            return 'unknown_schema', None, 'schema_%r' % (schema,)
        if schema not in PRODUCER_SCHEMAS:
            return 'unknown_schema', None, schema
    canonical = {}
    conflicts = []
    for key, alias in ALIASES.items():
        a = doc.get(key)
        b = doc.get(alias) if alias != key else None
        if a is not None and b is not None and a != b:
            conflicts.append('%s!=%s' % (key, alias))
            continue
        if a is not None:
            canonical[key] = a
        elif b is not None:
            canonical[key] = b
    if conflicts:
        return 'alias_conflict', None, ','.join(conflicts)
    for key in INT_FIELDS + ('armed',):
        if key in doc:
            canonical[key] = doc[key]
    claims = doc.get('claims')
    if isinstance(claims, dict):
        canonical['claims'] = claims
    for key in ('setconfig_rc', 'capture_rc', 'verdict'):
        if key in doc:
            canonical.setdefault('_producer_' + key, doc[key])
    if epoch is not None:
        probe = doc.get('boot_epoch')
        if probe is not None:
            if type(probe) not in (int, float):
                return 'epoch_conflict', None, 'boot_epoch_%r' % (probe,)
            if abs(float(probe) - epoch) > 1e-3:
                return 'epoch_conflict', None, '%.3f!=%.3f' % (float(probe), epoch)
    return 'ok', canonical, None


def producer_family(doc):
    schema = doc.get('schema') if isinstance(doc, dict) else None
    if isinstance(schema, str) and schema in PRODUCER_SCHEMAS:
        return PRODUCER_SCHEMAS[schema]
    # No schema field: decide by key family, refuse a mixed document.
    lane40 = any(doc.get(k) is not None for k in ('prewarm_start_wall', 'seen_wall',
                                                  'attach_done_wall', 'setconfig_wall'))
    lane39 = any(doc.get(k) is not None for k in ('t_start_wall', 't_seen_wall',
                                                  't_attached_wall', 't_setconfig_wall'))
    if lane40 and lane39:
        return 'mixed'
    if lane40:
        return 'lane40'
    if lane39:
        return 'lane39'
    return 'empty'


def judge_timing(canon, family, epoch, boot_start, budget=BUDGET_S):
    """Timing verdict for one canonicalized timeline.  Never raises."""
    v4 = load_v4()
    out = {
        'schema': SCHEMA, 'kind': 'timing', 'source': None, 'family': family,
        'boot_epoch': epoch, 'boot_cmd_start': boot_start, 'budget_s': budget,
        'targets_s': TARGETS, 'checks': {}, 'offsets': {}, 'reasons': [],
        'warnings': [], 'verdict': None, 'design_target_ok': False,
    }
    if family not in ('lane40', 'lane39'):
        out['verdict'] = 'INCONCLUSIVE'
        out['reasons'].append('TIMELINE_SCHEMA_%s' % str(family).upper())
        return out
    problems = v4.audit_timeline(canon, epoch, boot_start)
    if problems:
        out['verdict'] = 'INCONCLUSIVE'
        out['reasons'].extend(problems)
        return out
    start = canon.get('prewarm_start_wall')
    ready = canon.get('prewarm_ready_wall')
    seen = canon.get('seen_wall')
    attach_start = canon.get('attach_start_wall')
    attach_done = canon.get('attach_done_wall')
    setconfig = canon.get('setconfig_wall')
    attach_rc = canon.get('attach_rc')
    armed = canon.get('armed')
    raw_rc = canon.get('raw_setconfig_rc')
    config_value = canon.get('config_value')

    checks = {'pre_boot': False, 'device_seen': seen is not None, 'attach_ok': False,
              'setconfig_ok': False, 'armed': armed is True and raw_rc == 0 and
              config_value == 1}
    reasons = out['reasons']
    basis = 'start_and_ready' if family == 'lane40' else 'start_only'
    if family == 'lane40':
        pre_boot = (start is not None and ready is not None and
                    start < boot_start and ready < boot_start)
        if start is None or ready is None:
            reasons.append('PREWARM_TIMESTAMPS_MISSING')
    else:
        pre_boot = start is not None and start < boot_start
        if start is None:
            reasons.append('PREWARM_START_MISSING')
        elif ready is not None and ready >= boot_start:
            pre_boot = False
            reasons.append('PREWARM_READY_NOT_BEFORE_BOOT')
    if epoch is not None and start is not None and start >= epoch:
        pre_boot = False
        reasons.append('PREWARM_STARTED_AFTER_BOOT_EPOCH')
    checks['pre_boot'] = bool(pre_boot)
    if attach_rc is not None and attach_rc != 0:
        reasons.append('ATTACH_RC_%s' % attach_rc)
    else:
        checks['attach_ok'] = (attach_done is not None and boot_start is not None and
                               0 <= attach_done - boot_start < budget)
    if armed is not True:
        reasons.append('RAW_SETCONFIG_NOT_ACKNOWLEDGED')
    elif raw_rc != 0:
        reasons.append('RAW_SETCONFIG_RC_%s' % raw_rc)
    elif config_value is None:
        reasons.append('CONFIG_VALUE_MISSING')
    elif config_value != 1:
        reasons.append('CONFIG_VALUE_%s' % config_value)
    elif setconfig is not None and boot_start is not None:
        checks['setconfig_ok'] = 0 <= setconfig - boot_start < budget
    elif setconfig is None:
        reasons.append('SETCONFIG_TIMESTAMP_MISSING')

    def off(t, base):
        return round(t - base, 3) if (t is not None and base is not None) else None

    out['checks'] = checks
    out['offsets'] = {
        'prewarm_start_s': off(start, epoch),
        'prewarm_ready_s': off(ready, epoch),
        'seen_s': off(seen, epoch),
        'attach_start_s': off(attach_start, epoch),
        'attach_done_s': off(attach_done, epoch),
        'open_s': off(canon.get('t_open_wall'), epoch),
        'setconfig_s': off(setconfig, epoch),
        'claim0_s': off(canon.get('t_claim0_wall'), epoch),
        'readers_s': off(canon.get('t_readers_wall'), epoch),
        'attach_from_boot_cmd_s': off(attach_done, boot_start),
        'setconfig_from_boot_cmd_s': off(setconfig, boot_start),
    }
    producer_rc = canon.get('_producer_setconfig_rc')
    if producer_rc not in (None, 0):
        out['warnings'].append('PRODUCER_SETCONFIG_RC_%s' % producer_rc)
    if epoch is None:
        reasons.append('BOOT_EPOCH_MISSING')
    if seen is None:
        verdict = 'NO_DEVICE'
    elif not checks['pre_boot']:
        verdict = 'PREWARM_NOT_BEFORE_BOOT'
    elif attach_rc not in (0, None):
        verdict = 'ATTACH_FAILED'
    elif attach_done is None:
        verdict = 'ATTACH_FAILED'
    elif not checks['attach_ok']:
        verdict = 'ATTACH_LATE'
    elif not checks['armed']:
        verdict = 'NOT_ARMED'
    elif not checks['setconfig_ok']:
        verdict = 'SETCONFIG_LATE'
    elif family == 'lane39':
        verdict = 'ARMED_IN_BUDGET_LEGACY'
    else:
        verdict = 'ARMED_IN_BUDGET'
    out['verdict'] = verdict
    out['preproof_basis'] = basis
    out['design_target_ok'] = bool(
        family == 'lane40' and checks['pre_boot'] and checks['armed'] and
        out['offsets']['seen_s'] is not None and 0 <= out['offsets']['seen_s'] < TARGETS['seen_s'] and
        out['offsets']['attach_from_boot_cmd_s'] is not None and
        0 <= out['offsets']['attach_from_boot_cmd_s'] < TARGETS['attach_s'] and
        out['offsets']['setconfig_from_boot_cmd_s'] is not None and
        0 <= out['offsets']['setconfig_from_boot_cmd_s'] < TARGETS['setconfig_s'])
    if not reasons and verdict in ('ARMED_IN_BUDGET', 'ARMED_IN_BUDGET_LEGACY'):
        reasons.append('HOST_PATH_WITHIN_BUDGET')
    return out


def judge_timing_dir(rundir):
    """Load, canonicalize and judge the run's timeline.  Never raises."""
    v4 = load_v4()
    path = find_timeline(rundir)
    out = {'schema': SCHEMA, 'kind': 'timing', 'source': path, 'family': None,
           'verdict': None, 'reasons': [], 'warnings': [], 'checks': {},
           'offsets': {}, 'budget_s': BUDGET_S, 'targets_s': TARGETS}
    epoch_state, epoch = read_float_state(os.path.join(rundir, 'boot_epoch.txt'))
    start_state, boot_start = read_float_state(os.path.join(rundir, 'boot_cmd_start.txt'))
    if path is None:
        out['verdict'] = 'PREARM_MISSING'
        out['reasons'].append('NO_PREARM_TIMELINE')
        return out
    state, doc, detail = v4.load_json_state(path)
    if state == 'absent':
        out['verdict'] = 'PREARM_MISSING'
        out['reasons'].append('NO_PREARM_TIMELINE')
        return out
    if state in ('unreadable', 'ambiguous'):
        out['verdict'] = 'INCONCLUSIVE'
        out['reasons'].append('TIMELINE_JSON_%s_%s' % (state.upper(), detail))
        return out
    for label, st in (('BOOT_EPOCH', epoch_state), ('BOOT_CMD_START', start_state)):
        if st == 'bad':
            out['verdict'] = 'INCONCLUSIVE'
            out['reasons'].append('%s_%s' % (label, 'UNREADABLE'))
            return out
        if st == 'absent':
            out['verdict'] = 'INCONCLUSIVE'
            out['reasons'].append('%s_MISSING' % label)
            return out
    norm_state, canon, norm_detail = normalize_timeline(doc, epoch)
    if norm_state != 'ok':
        out['verdict'] = 'INCONCLUSIVE'
        out['reasons'].append('TIMELINE_%s_%s' % (norm_state.upper(), norm_detail))
        return out
    family = producer_family(doc)
    out['family'] = family
    judged = judge_timing(canon, family, epoch, boot_start)
    judged['source'] = path
    return judged


def judge_strict(rundir):
    """Typed D2-D5 view.  ``ok`` means a genuine verdict, not merely present."""
    v4 = load_v4()
    path = os.path.join(rundir, 'd2-d5-strict.json')
    state, doc, detail = v4.load_json_state(path)
    out = {'present': state == 'ok', 'state': state, 'd2_d5': False,
           'strict_pass': None, 'verdict': None, 'reasons': [], 'source': path}
    if state == 'absent':
        out['reasons'].append('D2_D5_STRICT_MISSING')
        return out
    if state in ('unreadable', 'ambiguous'):
        out['state'] = 'invalid'
        out['reasons'].append('D2_D5_JSON_%s_%s' % (state.upper(), detail))
        return out
    if not isinstance(doc, dict):
        out['state'] = 'invalid'
        out['reasons'].append('D2_D5_JSON_NOT_OBJECT')
        return out
    if 'strict_pass' not in doc:
        out['state'] = 'invalid'
        out['reasons'].append('D2_D5_STRICT_PASS_MISSING')
        return out
    bad = [k for k in ('strict_pass',) + STRICT_FIELDS
           if k in doc and type(doc.get(k)) is not bool]
    if bad:
        out['state'] = 'invalid'
        out['reasons'].append('D2_D5_TYPED_FIELD_%s' % ','.join(bad))
        return out
    if 'verdict' in doc and not isinstance(doc.get('verdict'), str):
        out['state'] = 'invalid'
        out['reasons'].append('D2_D5_VERDICT_NOT_STRING')
        return out
    for k in STRICT_FIELDS:
        out[k] = doc.get(k) is True
    out['strict_pass'] = doc['strict_pass'] is True
    out['verdict'] = doc.get('verdict')
    out['d2_d5'] = bool(out['strict_pass'] and all(out[k] for k in ('D2', 'D3', 'D4', 'D5')))
    if not out['d2_d5']:
        out['reasons'].append('D2_D5_NOT_PASS')
    return out


def combine(timing, strict):
    out = {'schema': SCHEMA, 'kind': 'combined', 'timing': timing,
           'd2_d5': strict, 'verdict': None, 'exit': None}
    tv = timing.get('verdict')
    invalid = tv == 'INCONCLUSIVE' or strict.get('state') == 'invalid'
    if invalid:
        out['verdict'], out['exit'] = 'INCONCLUSIVE', VERDICT_EXIT['INCONCLUSIVE']
        return out
    if tv == 'PREARM_MISSING':
        out['verdict'], out['exit'] = 'PREARM_MISSING', VERDICT_EXIT['PREARM_MISSING']
        return out
    if tv in ('ARMED_IN_BUDGET', 'ARMED_IN_BUDGET_LEGACY'):
        if not strict.get('d2_d5'):
            out['verdict'], out['exit'] = 'D2_D5_FAIL', VERDICT_EXIT['D2_D5_FAIL']
        elif tv == 'ARMED_IN_BUDGET':
            out['verdict'], out['exit'] = 'PASS', 0
        else:
            out['verdict'] = 'ARMED_IN_BUDGET_LEGACY'
            out['exit'] = VERDICT_EXIT['ARMED_IN_BUDGET_LEGACY']
        return out
    out['verdict'], out['exit'] = tv, TIMING_FAIL
    return out


def judge(rundir, combine_flag=False):
    try:
        timing = judge_timing_dir(rundir)
        out = combine(timing, judge_strict(rundir)) if combine_flag else timing
    except _V4Missing as exc:
        out = {'schema': SCHEMA, 'kind': 'verdict', 'rundir': os.path.abspath(rundir),
               'verdict': 'INCONCLUSIVE', 'exit': 12, 'reasons': [str(exc)]}
    if 'exit' not in out:
        out['exit'] = VERDICT_EXIT.get(out['verdict'], TIMING_FAIL)
    return out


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
    state, obj, detail = parse_json_text_state(p.stdout)
    if state != 'ok' or not isinstance(obj, dict):
        return 'CONTRACT_IDENTITY_%s_%s' % (state.upper(), detail), None
    if obj.get('schema') not in ACCEPTED_CONTRACTS:
        return 'CONTRACT_SCHEMA_%s' % obj.get('schema'), None
    if obj.get('sha256') != digest:
        return 'CONTRACT_SELF_SHA_MISMATCH', None
    return None, {'schema': obj['schema'], 'sha256': digest, 'file': os.path.abspath(path)}


def identity():
    with open(os.path.abspath(__file__), 'rb') as f:
        own = sha256(f.read())
    info = {'schema': SCHEMA, 'sha256': own, 'dep_v4_pinned': DEP_V4_SHA,
            'accepted_contracts': list(ACCEPTED_CONTRACTS),
            'verdict_exit': VERDICT_EXIT}
    try:
        load_v4()
        info['dep_v4_ok'] = True
    except _V4Missing as exc:
        info['dep_v4_ok'] = False
        info['dep_v4_error'] = str(exc)
    return info


def _write_json(path, out):
    text = json.dumps(out, indent=1, allow_nan=False)
    with open(path, 'w', encoding='utf-8') as f:
        f.write(text + '\n')


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('rundir', nargs='?')
    ap.add_argument('--combine', action='store_true')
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
        print(json.dumps({'ok': err is None, 'error': err, 'contract': info}, sort_keys=True))
        return 0 if err is None else 12
    if a.selftest:
        return selftest()
    if not a.rundir or not os.path.isdir(a.rundir):
        print('usage: cp_gate_contract_v5.py RUNDIR [--combine] [--json OUT]',
              file=sys.stderr)
        return 12
    out = judge(a.rundir, a.combine)
    try:
        text = json.dumps(out, indent=1, allow_nan=False)
    except ValueError:
        out = {'schema': SCHEMA, 'kind': out.get('kind'), 'verdict': 'INCONCLUSIVE',
               'exit': 12, 'reasons': ['OUTPUT_NON_FINITE']}
        text = json.dumps(out, indent=1, allow_nan=False)
    print(text)
    if a.json:
        _write_json(a.json, out)
    return int(out['exit'])


def selftest():
    import tempfile
    root = tempfile.mkdtemp(prefix='cp-v5-selftest-')
    base = {
        'schema': 'carplay40-prearm/1',
        'prewarm_start_wall': 940.0, 'prewarm_ready_wall': 950.0,
        'seen_wall': 1011.2, 'attach_start_wall': 1011.25,
        'attach_done_wall': 1011.6, 'attach_rc': 0,
        't_open_wall': 1011.8, 'setconfig_wall': 1011.9,
        't_claim0_wall': 1012.0, 't_readers_wall': 1012.1,
        'armed': True, 'raw_setconfig_rc': 0, 'config_value': 1,
    }
    ok_strict = {'strict_pass': True, 'verdict': 'PASS', 'D1': True, 'D2': True,
                 'D3': True, 'D4': True, 'D5': True}

    def mk(doc, strict=ok_strict, epoch='1010', start='1009.0'):
        d = tempfile.mkdtemp(dir=root)
        with open(os.path.join(d, 'prearm.json'), 'w', encoding='utf-8') as f:
            json.dump(doc, f)
        if strict is not None:
            with open(os.path.join(d, 'd2-d5-strict.json'), 'w', encoding='utf-8') as f:
                json.dump(strict, f)
        for name, val in (('boot_epoch.txt', epoch), ('boot_cmd_start.txt', start)):
            if val is not None:
                with open(os.path.join(d, name), 'w', encoding='utf-8') as f:
                    f.write(val)
        return d

    v = judge(mk(base), True)
    assert v['verdict'] == 'PASS' and v['exit'] == 0, v
    legacy = {'schema': 'carplay39-prearm/1', 't_start_wall': 940.0,
              't_seen_wall': 1011.2, 't_attached_wall': 1011.6,
              't_setconfig_wall': 1011.9, 'armed': True,
              'raw_setconfig_rc': 0, 'config_value': 1}
    v = judge(mk(legacy), True)
    assert v['verdict'] == 'ARMED_IN_BUDGET_LEGACY' and v['exit'] == 13, v
    v = judge(mk(dict(base, seen_wall=float('nan'))), False)
    assert v['verdict'] == 'INCONCLUSIVE', v
    v = judge(mk(dict(base, **{'armed': 'false'})), False)
    assert v['verdict'] == 'INCONCLUSIVE', v
    v = judge(mk(base, {'strict_pass': 'false', 'D2': 'yes', 'D3': 'yes',
                        'D4': 'yes', 'D5': 'yes'}), True)
    assert v['verdict'] == 'INCONCLUSIVE', v
    print('selftest OK: PASS / LEGACY 13 / NaN 12 / "armed":"false" 12 / '
          '"strict_pass":"false" 12')
    print('selftest OK: 5 fixtures')
    return 0


if __name__ == '__main__':
    sys.exit(main())