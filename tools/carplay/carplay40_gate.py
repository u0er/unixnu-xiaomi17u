#!/usr/bin/env python3
"""carplay40_gate.py -- lane40 host-attach timing + D2-D5 gate.

Lane39 put the pre-arm *process* before the boot but still paid process-start and
usbip-listing costs only after 05ac appeared. Lane40 moves the whole host path
resident before `fastboot boot`: the agent loads libusb, resolves usbip, checks
vhci/TCP 3240 and starts the export poll before the device leaves Android. The
moment 05ac:12a8 is exported it attaches, opens and sends SET_CONFIGURATION in
the same process.

This gate answers two independent questions and refuses to blur them:

  timing  prewarm started before boot, device seen, attach completed and
          SET_CONFIGURATION acknowledged inside the 20 s hard budget
  D2-D5   carplay33_strict.py's evidence-backed verdict (not log lines)

Timing verdicts:
  ARMED_IN_BUDGET          prewarm before boot + attach < 20 s + config < 20 s
  PREWARM_NOT_BEFORE_BOOT  the agent did not start before boot, so this boot
                           cannot prove the pre-boot property
  NO_DEVICE                no 05ac export inside the wait window
  ATTACH_FAILED            usbip attach returned non-zero
  ATTACH_LATE              attach completed at/after 20 s after the boot epoch
  SETCONFIG_LATE           SET_CONFIGURATION at/after 20 s
  NOT_ARMED                raw 00/09 rejected or GET_CONFIGURATION != 1
  PREARM_MISSING           no prearm.json / host-timeline.json in the run
  UNSUPPORTED_TIMELINE_SCHEMA
                           (schema_guard=True only) the producer document is
                           not readable as a lane40 timeline: lane39 t_* keys
                           only, a non-object payload, lane39 schema with
                           lane40 keys, or an unusable key set; exit 2
  MIXED_TIMELINE_KEYS      (schema_guard=True only) lane39 and lane40
                           timestamp keys conflict in one document (a lane39
                           key whose lane40 counterpart is absent or holds a
                           different value); exit 2

Mixed-read note (2026-12-06, lane-carplay-r2)
---------------------------------------------
The two producer families share scalar key names (attach_rc, armed,
raw_setconfig_rc, config_value, capture_rc) but disagree on every timestamp
key: carplay40_prearm.py writes seen_wall/attach_done_wall/setconfig_wall,
carplay39_prearm.sh and the carplay45_attach.py chain write t_seen_wall/
t_attached_wall/t_setconfig_wall.  On the only real prearm run
(lane-carplay46 run-20261129T133855, schema carplay39-prearm/1) this gate
therefore consumed the shared scalars, found no lane40 timestamps and printed
"armed: true" + "NO_DEVICE" -- a false claim that no 05ac export was seen,
from a document that records the device seen at +7.802 s.

The CLI (main) passes schema_guard=True so the run-directory gate refuses
such documents instead of misreading them.  The default schema_guard=False
preserves judge_timeline byte-for-byte for cp_gate_contract_v4.py, whose raw
timing read delegates here (v4:588) and whose raw FAIL_NO_DEVICE on lane39
documents is the accepted schema-mismatch evidence in the v6/v7/v8 suites
(re-baselining those six assertions belongs to the contract change-set, not
to this shadow-gate fix).  Authoritative lane39 judgement lives in
cp_gate_contract_v6/v7/v8 (ARMED_IN_BUDGET_LEGACY, preproof_basis=start_only).

Design targets (not pass/fail): seen < 3 s, attach < 5 s, setconfig < 6 s.

Usage:
  python -B tools/carplay/carplay40_gate.py RUNDIR [--json OUT] [--selftest]
  python -B tools/carplay/carplay40_gate.py RUNDIR --combine   # + D2-D5

Exit: 0 ARMED_IN_BUDGET (+ PASS with --combine), 2 timing fail
      (including the schema_guard refusals UNSUPPORTED_TIMELINE_SCHEMA and
      MIXED_TIMELINE_KEYS), 4 D2-D5 fail (with --combine), 3 missing input.
"""
import argparse
import json
import os
import sys

BUDGET_S = 20.0
TARGETS = {'seen_s': 3.0, 'attach_s': 5.0, 'setconfig_s': 6.0}
SCHEMA = 'carplay40-gate/1'

# Producer key families.  Shared scalars (attach_rc, armed, raw_setconfig_rc,
# config_value, capture_rc) are deliberately not listed: they cannot identify
# a family, which is exactly how the mixed-read happened.
LANE40_ONLY_KEYS = ('prewarm_start_wall', 'prewarm_ready_wall', 'seen_wall',
                    'attach_done_wall', 'setconfig_wall')
LANE39_ONLY_KEYS = ('t_start_wall', 't_seen_wall', 't_attached_wall',
                    't_setconfig_wall')
LANE39_TO_LANE40 = {'t_start_wall': 'prewarm_start_wall',
                    't_seen_wall': 'seen_wall',
                    't_attached_wall': 'attach_done_wall',
                    't_setconfig_wall': 'setconfig_wall'}
LANE39_SCHEMA = 'carplay39-prearm/1'


def load_json(path):
    try:
        with open(path, 'r', encoding='utf-8') as f:
            return json.load(f)
    except (OSError, ValueError):
        return None


def read_float(path):
    try:
        with open(path, 'r', encoding='utf-8') as f:
            return float(f.read().strip())
    except (OSError, ValueError):
        return None


def load_timeline(run, explicit=None):
    for p in ([explicit] if explicit else []) + [
            os.path.join(run, 'prearm.json'),
            os.path.join(run, 'host-timeline.json')]:
        if p and os.path.isfile(p):
            d = load_json(p)
            if d:
                d['_path'] = p
                return d
    return None


def _num(v):
    return float(v) if isinstance(v, (int, float)) else None


def _offset(t, epoch):
    t = _num(t)
    return round(t - epoch, 3) if (t is not None and epoch is not None) else None


def judge_timeline(timeline, epoch, boot_start, budget=BUDGET_S,
                   schema_guard=False):
    """Pure timing judge. No device, no clock; every input is explicit.

    schema_guard=True refuses documents that are not readable as a lane40
    timeline instead of silently consuming whatever shared scalars they
    carry.  The default False keeps the historical behaviour, including the
    raw NO_DEVICE on lane39 documents that cp_gate_contract_v4's native read
    relies on as its schema-mismatch evidence.
    """
    reasons = []
    checks = {'pre_boot': False, 'device_seen': False, 'attach_ok': False,
              'setconfig_ok': False, 'armed': False}
    out = {'schema': SCHEMA, 'kind': 'timing', 'source': None,
           'boot_epoch': epoch, 'boot_cmd_start': boot_start,
           'budget_s': budget, 'targets_s': TARGETS, 'checks': checks,
           'offsets': {}, 'reasons': reasons, 'verdict': None}
    if not timeline:
        out['verdict'] = 'PREARM_MISSING'
        reasons.append('NO_PREARM_TIMELINE')
        return out
    if schema_guard and not isinstance(timeline, dict):
        out['verdict'] = 'UNSUPPORTED_TIMELINE_SCHEMA'
        reasons.append('TIMELINE_NOT_OBJECT_%s' % type(timeline).__name__)
        return out
    out['source'] = timeline.get('_path')
    if schema_guard:
        # Mixed-read guard: identify the document's key family before reading
        # any value.  Duplicate spellings with exactly equal values are the
        # tolerance cp_gate_contract_v7/v8 accept; anything else that mixes
        # families is refused rather than partially consumed.
        declared = timeline.get('schema')
        p40 = [k for k in LANE40_ONLY_KEYS if k in timeline]
        p39 = [k for k in LANE39_ONLY_KEYS if k in timeline]
        if p39 and p40:
            conflicts = []
            for k39 in p39:
                canon = LANE39_TO_LANE40[k39]
                if canon not in timeline or \
                        _num(timeline[canon]) != _num(timeline[k39]):
                    conflicts.append('%s_vs_%s' % (k39, canon))
            if conflicts:
                out['verdict'] = 'MIXED_TIMELINE_KEYS'
                reasons.append('MIXED_KEY_' + '_and_'.join(conflicts))
                return out
        elif p39:
            out['verdict'] = 'UNSUPPORTED_TIMELINE_SCHEMA'
            if declared:
                reasons.append('SCHEMA_%s' % declared)
            reasons.append('LANE39_KEYS_' + '_'.join(p39))
            reasons.append('LANE40_GATE_READS_LANE40_KEYS_ONLY')
            return out
        elif not p40:
            out['verdict'] = 'UNSUPPORTED_TIMELINE_SCHEMA'
            if declared:
                reasons.append('SCHEMA_%s' % declared)
            reasons.append('NO_LANE40_TIMELINE_KEYS')
            return out
        elif declared == LANE39_SCHEMA:
            out['verdict'] = 'UNSUPPORTED_TIMELINE_SCHEMA'
            reasons.append('SCHEMA_%s' % declared)
            reasons.append('SCHEMA_KEY_FAMILY_MISMATCH')
            return out
    started = _num(timeline.get('prewarm_start_wall'))
    ready = _num(timeline.get('prewarm_ready_wall'))
    seen = _num(timeline.get('seen_wall'))
    attach_done = _num(timeline.get('attach_done_wall'))
    attach_rc = timeline.get('attach_rc')
    armed = bool(timeline.get('armed'))
    raw_rc = timeline.get('raw_setconfig_rc')
    config_value = timeline.get('config_value')
    attach_offset = _offset(attach_done, epoch)
    config_offset = _offset(timeline.get('setconfig_wall'), epoch)
    # Lane40 hard budget is measured from boot_cmd_start: the epoch is written
    # only after `fastboot boot` returns (~1.9 s later), so epoch-relative
    # numbers understate how far the host is into the boot.
    cmd_attach = _offset(attach_done, boot_start) if boot_start is not None else None
    cmd_cfg = _offset(timeline.get('setconfig_wall'), boot_start) if boot_start is not None else None
    out['offsets'] = {
        'prewarm_start_s': _offset(started, epoch),
        'prewarm_ready_s': _offset(ready, epoch),
        'seen_s': _offset(seen, epoch),
        'attach_done_s': attach_offset,
        'attach_from_boot_cmd_s': cmd_attach,
        'open_s': _offset(timeline.get('t_open_wall'), epoch),
        'setconfig_s': config_offset,
        'setconfig_from_boot_cmd_s': cmd_cfg,
        'claim0_s': _offset(timeline.get('t_claim0_wall'), epoch),
        'readers_s': _offset(timeline.get('t_readers_wall'), epoch),
    }
    if started is None or ready is None:
        reasons.append('PREWARM_TIMESTAMPS_MISSING')
    elif boot_start is not None and not (started < boot_start and ready < boot_start):
        reasons.append('PREWARM_NOT_BEFORE_BOOT_CMD')
    elif boot_start is None:
        reasons.append('BOOT_CMD_START_MISSING')
    else:
        checks['pre_boot'] = True
    if epoch is not None and started is not None and started >= epoch:
        checks['pre_boot'] = False
        reasons.append('PREWARM_STARTED_AFTER_BOOT_EPOCH')
    if seen is not None:
        checks['device_seen'] = True
    if attach_rc is not None and attach_rc != 0:
        reasons.append('ATTACH_RC_%s' % attach_rc)
    elif attach_done is not None:
        checks['attach_ok'] = bool(cmd_attach is not None and
                                   0 <= cmd_attach < budget)
    if not armed:
        reasons.append('RAW_SETCONFIG_NOT_ACKNOWLEDGED')
    elif config_value not in (1, None):
        reasons.append('CONFIG_VALUE_%s' % config_value)
    elif cmd_cfg is not None:
        checks['setconfig_ok'] = 0 <= cmd_cfg < budget
    checks['armed'] = bool(armed and raw_rc == 0 and config_value == 1)

    if not timeline:
        verdict = 'PREARM_MISSING'
    elif seen is None:
        verdict = 'NO_DEVICE'
    elif not checks['pre_boot']:
        verdict = 'PREWARM_NOT_BEFORE_BOOT'
    elif attach_rc not in (0, None):
        verdict = 'ATTACH_FAILED'
    elif attach_offset is None:
        verdict = 'ATTACH_FAILED'
    elif not checks['attach_ok']:
        verdict = 'ATTACH_LATE'
    elif not checks['armed']:
        verdict = 'NOT_ARMED'
    elif not checks['setconfig_ok']:
        verdict = 'SETCONFIG_LATE'
    else:
        verdict = 'ARMED_IN_BUDGET'
    out['verdict'] = verdict
    out['design_target_ok'] = bool(
        checks['pre_boot'] and checks['armed'] and
        out['offsets']['seen_s'] is not None and 0 <= out['offsets']['seen_s'] < TARGETS['seen_s'] and
        cmd_attach is not None and 0 <= cmd_attach < TARGETS['attach_s'] and
        cmd_cfg is not None and 0 <= cmd_cfg < TARGETS['setconfig_s'])
    if not reasons and verdict == 'ARMED_IN_BUDGET':
        reasons.append('HOST_PATH_WITHIN_BUDGET')
    return out


def strict_view(run):
    d = load_json(os.path.join(run, 'd2-d5-strict.json'))
    if not d:
        return {'present': False, 'verdict': None, 'D2': None, 'D3': None,
                'D4': None, 'D5': None, 'strict_pass': False}
    return {'present': True, 'verdict': d.get('verdict'),
            'D1': d.get('D1'), 'D2': d.get('D2'), 'D3': d.get('D3'),
            'D4': d.get('D4'), 'D5': d.get('D5'),
            'strict_pass': bool(d.get('strict_pass')),
            'reasons': d.get('reasons', [])}


def combine(timing, strict):
    out = {'schema': SCHEMA, 'kind': 'combined', 'timing': timing,
           'd2_d5': strict, 'verdict': None, 'exit': None}
    d2d5 = bool(strict.get('present') and strict.get('strict_pass') and
                all(strict.get(k) for k in ('D2', 'D3', 'D4', 'D5')))
    timing_ok = timing.get('verdict') == 'ARMED_IN_BUDGET'
    if timing_ok and d2d5:
        out.update(verdict='PASS', exit=0)
    elif timing.get('verdict') == 'PREARM_MISSING':
        out.update(verdict='PREARM_MISSING', exit=3)
    elif not timing_ok:
        out.update(verdict=timing.get('verdict'), exit=2)
    else:
        out.update(verdict='D2_D5_FAIL', exit=4)
    out['d2_d5_pass'] = d2d5
    return out


def selftest():
    base = 110.0
    early = {'prewarm_start_wall': 95.0, 'prewarm_ready_wall': 99.0,
             'seen_wall': 111.2, 'attach_start_wall': 111.25,
             'attach_done_wall': 111.6, 'attach_rc': 0,
             't_open_wall': 111.8, 'setconfig_wall': 111.9,
             't_claim0_wall': 112.0, 't_readers_wall': 112.1,
             'armed': True, 'raw_setconfig_rc': 0, 'config_value': 1}
    r = judge_timeline(early, base, 109.0)
    assert r['verdict'] == 'ARMED_IN_BUDGET' and r['design_target_ok'], r
    assert r['offsets']['attach_done_s'] == 1.6, r['offsets']
    print('selftest OK: prewarm 95/99 < boot cmd 109, attach +2.6 s, config +2.9 s -> ARMED_IN_BUDGET')

    late_attach = dict(early, attach_done_wall=base + 20.0)
    r = judge_timeline(late_attach, base, 109.0)
    assert r['verdict'] == 'ATTACH_LATE' and not r['checks']['attach_ok'], r
    print('selftest OK: attach at 20.0 s -> ATTACH_LATE (hard budget is exclusive)')

    late_cfg = dict(early, setconfig_wall=base + 20.5)
    r = judge_timeline(late_cfg, base, 109.0)
    assert r['verdict'] == 'SETCONFIG_LATE', r
    print('selftest OK: SET_CONFIGURATION at 20.5 s -> SETCONFIG_LATE')

    after_boot = dict(early, prewarm_start_wall=110.0, prewarm_ready_wall=111.0)
    r = judge_timeline(after_boot, base, 109.0)
    assert r['verdict'] == 'PREWARM_NOT_BEFORE_BOOT', r
    print('selftest OK: agent started after boot cmd -> PREWARM_NOT_BEFORE_BOOT')

    no_dev = dict(early, seen_wall=None, attach_done_wall=None,
                  attach_rc=None, armed=False, raw_setconfig_rc=None,
                  config_value=None, setconfig_wall=None)
    r = judge_timeline(no_dev, base, 109.0)
    assert r['verdict'] == 'NO_DEVICE', r
    print('selftest OK: no export -> NO_DEVICE')

    bad_arm = dict(early, armed=False, raw_setconfig_rc=-1)
    r = judge_timeline(bad_arm, base, 109.0)
    assert r['verdict'] == 'NOT_ARMED', r
    print('selftest OK: raw 00/09 rejected -> NOT_ARMED')

    r = judge_timeline(None, base, 109.0)
    assert r['verdict'] == 'PREARM_MISSING', r
    print('selftest OK: no timeline -> PREARM_MISSING')

    pass_strict = {'present': True, 'strict_pass': True, 'verdict': 'PASS',
                   'D2': True, 'D3': True, 'D4': True, 'D5': True}
    c = combine(judge_timeline(early, base, 109.0), pass_strict)
    assert c['verdict'] == 'PASS' and c['exit'] == 0, c
    print('selftest OK: timing + strict PASS -> combined PASS')
    fail_strict = dict(pass_strict, strict_pass=False, D3=False, verdict='FAIL')
    c = combine(judge_timeline(early, base, 109.0), fail_strict)
    assert c['verdict'] == 'D2_D5_FAIL' and c['exit'] == 4, c
    print('selftest OK: timing pass but strict FAIL -> D2_D5_FAIL (no timing cover-up)')

    # -- mixed-read regression (2026-12-06, schema_guard=True) -------------
    lane39_doc = {'schema': 'carplay39-prearm/1', 't_start_wall': 101.0,
                  't_seen_wall': 111.802, 't_attached_wall': 114.328,
                  't_setconfig_wall': 114.734, 'attach_rc': 0, 'armed': True,
                  'raw_setconfig_rc': 0, 'config_value': 1, 'capture_rc': 0}
    r = judge_timeline(dict(lane39_doc), base, 109.0, schema_guard=True)
    assert r['verdict'] == 'UNSUPPORTED_TIMELINE_SCHEMA', r
    assert r['reasons'][0] == 'SCHEMA_carplay39-prearm/1', r
    assert 'LANE39_KEYS_t_start_wall_t_seen_wall_t_attached_wall_t_setconfig_wall' in r['reasons'], r
    assert not any(r['checks'].values()), r['checks']
    c = combine(r, pass_strict)
    assert c['verdict'] == 'UNSUPPORTED_TIMELINE_SCHEMA' and c['exit'] == 2, c
    print('selftest OK: lane39 document -> UNSUPPORTED_TIMELINE_SCHEMA (never NO_DEVICE)')

    r = judge_timeline(dict(lane39_doc), base, 109.0)
    assert r['verdict'] == 'NO_DEVICE', r
    print('selftest OK: schema_guard=False keeps v4 raw NO_DEVICE on lane39 docs')

    r = judge_timeline(dict(lane39_doc, schema='carplay40-prearm/1'),
                       base, 109.0, schema_guard=True)
    assert r['verdict'] == 'UNSUPPORTED_TIMELINE_SCHEMA', r
    assert 'SCHEMA_carplay40-prearm/1' in r['reasons'], r
    print('selftest OK: alias-only document declaring lane40 schema -> refused')

    both = dict(early, t_seen_wall=early['seen_wall'],
                t_attached_wall=early['attach_done_wall'],
                t_setconfig_wall=early['setconfig_wall'],
                t_start_wall=early['prewarm_start_wall'])
    r = judge_timeline(both, base, 109.0, schema_guard=True)
    assert r['verdict'] == 'ARMED_IN_BUDGET', r
    print('selftest OK: equal duplicate spellings still judge as lane40')

    r = judge_timeline(dict(early, t_seen_wall=999.0), base, 109.0,
                       schema_guard=True)
    assert r['verdict'] == 'MIXED_TIMELINE_KEYS', r
    assert 'MIXED_KEY_t_seen_wall_vs_seen_wall' in r['reasons'], r
    print('selftest OK: conflicting duplicate spellings -> MIXED_TIMELINE_KEYS')

    no_canon = dict(early)
    del no_canon['seen_wall']
    no_canon['t_seen_wall'] = 111.2
    r = judge_timeline(no_canon, base, 109.0, schema_guard=True)
    assert r['verdict'] == 'MIXED_TIMELINE_KEYS', r
    assert 'MIXED_KEY_t_seen_wall_vs_seen_wall' in r['reasons'], r
    print('selftest OK: alias without canonical counterpart -> MIXED_TIMELINE_KEYS')

    r = judge_timeline(['not', 'a', 'dict'], base, 109.0, schema_guard=True)
    assert r['verdict'] == 'UNSUPPORTED_TIMELINE_SCHEMA', r
    assert r['reasons'] == ['TIMELINE_NOT_OBJECT_list'], r
    print('selftest OK: non-object timeline -> verdict, no traceback')

    r = judge_timeline({'schema': 'carplay39-prearm/1', 'seen_wall': 111.2,
                        'attach_done_wall': 111.6}, base, 109.0,
                       schema_guard=True)
    assert r['verdict'] == 'UNSUPPORTED_TIMELINE_SCHEMA', r
    assert 'SCHEMA_KEY_FAMILY_MISMATCH' in r['reasons'], r
    print('selftest OK: lane39 schema with lane40 keys -> SCHEMA_KEY_FAMILY_MISMATCH')
    print('selftest OK: 17 fixtures')


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('rundir', nargs='?')
    ap.add_argument('--timeline', default=None)
    ap.add_argument('--json', default=None)
    ap.add_argument('--combine', action='store_true',
                    help='also require d2-d5-strict.json PASS')
    ap.add_argument('--selftest', action='store_true')
    a = ap.parse_args()
    if a.selftest:
        selftest()
        return 0
    run = a.rundir
    if not run or not os.path.isdir(run):
        print('usage: carplay40_gate.py RUNDIR [--json OUT] [--combine]',
              file=sys.stderr)
        return 3
    epoch = read_float(os.path.join(run, 'boot_epoch.txt'))
    boot_start = read_float(os.path.join(run, 'boot_cmd_start.txt'))
    timing = judge_timeline(load_timeline(run, a.timeline), epoch, boot_start,
                            schema_guard=True)
    if a.combine:
        out = combine(timing, strict_view(run))
    else:
        out = dict(timing)
    text = json.dumps(out, indent=1)
    print(text)
    if a.json:
        with open(a.json, 'w', encoding='utf-8') as f:
            f.write(text + '\n')
    return int(out.get('exit', 0 if timing['verdict'] == 'ARMED_IN_BUDGET' else
                       2 if timing['verdict'] not in ('PREARM_MISSING',) else 3))


if __name__ == '__main__':
    sys.exit(main())