#!/usr/bin/env python3
"""Regression suite for cp_gate_contract_v7.py (composite v4 + v5 + raw-timing veto).

The central property: the composite must never lose a check that either input
contract performs.  Four cases below are PASS/0 under v5 alone and non-zero
under the composite because v5 does not read PRC, capture_rc, D6 or the strict
``verdict`` field.  v7 adds one more: a lane40-schema document that only has
lane39 alias keys is remapped by v5 into a lane40 shape and becomes PASS under
v6, while v4's own reader says FAIL_NO_DEVICE for the same directory.

Run: python -B tools/carplay/test_cp_gate_contract_v7.py
"""

import json
import os
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

import cp_gate_contract_v7 as M  # noqa: E402

V4_SHA = M.DEP_V4_SHA
V5_SHA = M.DEP_V5_SHA
OK_STRICT = {'strict_pass': True, 'verdict': 'PASS', 'D1': True, 'D2': True,
             'D3': True, 'D4': True, 'D5': True}
LANE40 = {
    'schema': 'carplay40-prearm/1',
    'prewarm_start_wall': 940.0, 'prewarm_ready_wall': 950.0,
    'seen_wall': 1011.2, 'attach_start_wall': 1011.25,
    'attach_done_wall': 1011.6, 'attach_rc': 0,
    't_open_wall': 1011.8, 'setconfig_wall': 1011.9,
    't_claim0_wall': 1012.0, 't_readers_wall': 1012.1,
    'armed': True, 'raw_setconfig_rc': 0, 'config_value': 1,
    'capture_rc': 0,
}
LANE39 = {
    'schema': 'carplay39-prearm/1', 't_start_wall': 940.0,
    't_seen_wall': 1011.2, 't_attached_wall': 1011.6,
    't_setconfig_wall': 1011.9, 'attach_rc': 0, 'armed': True,
    'raw_setconfig_rc': 0, 'config_value': 1, 'capture_rc': 0,
}
#: Declares the lane40 schema but writes only the lane39 alias keys.  v5's
#: canonicalizer fills the lane40 shape; v4's own reader sees no seen_wall.
ALIAS_ONLY_LANE40 = {
    'schema': 'carplay40-prearm/1',
    'prewarm_start_wall': 940.0, 'prewarm_ready_wall': 950.0,
    't_seen_wall': 1011.2, 't_attach_start_wall': 1011.25,
    't_attached_wall': 1011.6, 'attach_rc': 0,
    't_open_wall': 1011.8, 't_setconfig_wall': 1011.9,
    't_claim0_wall': 1012.0, 't_readers_wall': 1012.1,
    'armed': True, 'raw_setconfig_rc': 0, 'config_value': 1,
    'capture_rc': 0,
}


def make_run(root, name, prearm=LANE40, strict=OK_STRICT, d6=True,
             prc='0', raw_prearm=None, capture=None):
    v4 = M.load_v4()
    d = os.path.join(root, name)
    os.makedirs(d, exist_ok=True)
    prearm = dict(prearm)
    if capture is not None:
        prearm['capture_rc'] = capture
    if raw_prearm is not None:
        with open(os.path.join(d, 'prearm.json'), 'w', encoding='utf-8') as f:
            f.write(raw_prearm)
    else:
        with open(os.path.join(d, 'prearm.json'), 'w', encoding='utf-8') as f:
            json.dump(prearm, f)
    if strict is not None:
        with open(os.path.join(d, 'd2-d5-strict.json'), 'w', encoding='utf-8') as f:
            json.dump(strict, f)
    with open(os.path.join(d, 'boot_epoch.txt'), 'w', encoding='utf-8') as f:
        f.write('1010')
    with open(os.path.join(d, 'boot_cmd_start.txt'), 'w', encoding='utf-8') as f:
        f.write('1009.0')
    if prc is not None:
        with open(os.path.join(d, 'prearm_rc.txt'), 'w', encoding='utf-8') as f:
            f.write(prc)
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


class Base(unittest.TestCase):
    def setUp(self):
        self.root = tempfile.mkdtemp(prefix='cp-v6-test-')

    def judge(self, **kw):
        return M.judge(make_run(self.root, kw.pop('name', 'run'), **kw))

    def v5_only(self, rundir):
        return M.load_v5().judge(rundir, True)


class TestNoLostChecks(Base):
    def test_valid_lane40_with_d6_is_pass(self):
        v = self.judge()
        self.assertEqual((v['verdict'], v['exit']), ('PASS', 0))
        self.assertEqual(self.v5_only(v['rundir'])['exit'], 0)
        self.assertEqual(M.load_v4().judge(v['rundir'])['verdict'], 'PROTOCOL_PASS')
        self.assertTrue(v['checks']['v4_raw_timing_ok'])

    def test_no_d6_is_wire_pass_not_v5_pass(self):
        v = self.judge(name='no_d6', d6=False)
        self.assertEqual((v['verdict'], v['exit']), ('WIRE_PASS', 10))
        self.assertEqual(self.v5_only(v['rundir'])['exit'], 0)  # v5 alone loses D6

    def test_prc_five_is_trial_prereq_fail_not_v5_pass(self):
        v = self.judge(name='prc5', prc='5')
        self.assertEqual((v['verdict'], v['exit']), ('TRIAL_PREREQ_FAIL', 2))
        self.assertEqual(self.v5_only(v['rundir'])['exit'], 0)  # v5 ignores PRC
        self.assertIn('PREARM_RC_5', ' '.join(v['components']['v4']['reasons']))

    def test_capture_rc_one_is_trial_prereq_fail_not_v5_pass(self):
        v = self.judge(name='capture1', capture=1)
        self.assertEqual((v['verdict'], v['exit']), ('TRIAL_PREREQ_FAIL', 2))
        self.assertEqual(self.v5_only(v['rundir'])['exit'], 0)  # v5 ignores capture_rc

    def test_strict_verdict_fail_with_true_flags_is_d2d5_fail(self):
        strict = dict(OK_STRICT, verdict='FAIL')
        v = self.judge(name='strict_verdict_fail', strict=strict)
        self.assertEqual((v['verdict'], v['exit']), ('D2_D5_FAIL', 4))
        self.assertEqual(self.v5_only(v['rundir'])['exit'], 0)  # v5 ignores verdict


class TestRawTimingVeto(Base):
    """v7's anti-laundering property: a lane40 schema may not be alias-remapped."""

    def test_lane40_alias_only_is_inconclusive(self):
        v = self.judge(name='alias_only', prearm=ALIAS_ONLY_LANE40)
        self.assertEqual((v['verdict'], v['exit']), ('INCONCLUSIVE', 12))
        self.assertFalse(v['checks']['v4_raw_timing_ok'])
        self.assertEqual(v['components']['v4_raw']['timing_verdict'], 'NO_DEVICE')
        self.assertEqual(v['components']['v4_raw']['verdict'], 'FAIL_NO_DEVICE')
        self.assertIn('V4_RAW_TIMING_NO_DEVICE', v['reasons'])
        self.assertIn('V5_CANONICAL_TIMING_ARMED_IN_BUDGET', v['reasons'])
        # The mapped v4 call *did* reach PROTOCOL_PASS; that is exactly why the
        # raw veto has to exist.
        self.assertTrue(v['components']['v4']['verdict'] == 'PROTOCOL_PASS')

    def test_v6_promoted_the_alias_only_document(self):
        import cp_gate_contract_v6 as V6
        d = make_run(self.root, 'v6_promoted', prearm=ALIAS_ONLY_LANE40)
        old = V6.judge(d)
        new = M.judge(d)
        self.assertEqual((old['verdict'], old['exit']), ('PASS', 0))
        self.assertEqual((new['verdict'], new['exit']), ('INCONCLUSIVE', 12))
        self.assertEqual(M.load_v4().judge(d)['verdict'], 'FAIL_NO_DEVICE')

    def test_alias_only_without_d6_is_still_inconclusive(self):
        v = self.judge(name='alias_only_wire', prearm=ALIAS_ONLY_LANE40, d6=False)
        self.assertEqual(v['exit'], 12)

    def test_lane39_raw_fail_no_device_is_not_vetoed(self):
        v = self.judge(name='legacy_ok', prearm=LANE39)
        self.assertEqual((v['verdict'], v['exit']), ('ARMED_IN_BUDGET_LEGACY', 13))
        self.assertFalse(v['checks']['v4_raw_timing_ok'])
        self.assertEqual(v['components']['v4_raw']['timing_verdict'], 'NO_DEVICE')
        self.assertEqual(v['family'], 'lane39')

    def test_lane40_without_optional_fields_still_passes(self):
        # v4 audits optional order pairs only when both values are present.
        # The veto must not turn a legitimately sparse lane40 document into 12.
        optional = ('attach_start_wall', 't_open_wall', 't_claim0_wall',
                    't_readers_wall')
        prearm = {k: v for k, v in LANE40.items() if k not in optional}
        v = self.judge(name='sparse', prearm=prearm)
        self.assertEqual((v['verdict'], v['exit']), ('PASS', 0))
        self.assertEqual(v['components']['v4_raw']['timing_verdict'],
                         'ARMED_IN_BUDGET')

    def test_lane40_partial_alias_is_inconclusive(self):
        # Only one lane40 canonical key is missing; v5 fills it from the alias,
        # but v4's native reader still says NO_DEVICE.  The veto is not limited
        # to a wholly alias-only document.
        prearm = dict(LANE40)
        prearm.pop('seen_wall')
        prearm['t_seen_wall'] = 1011.2
        v = self.judge(name='partial_alias', prearm=prearm)
        self.assertEqual((v['verdict'], v['exit']), ('INCONCLUSIVE', 12))
        self.assertEqual(v['components']['v4_raw']['timing_verdict'], 'NO_DEVICE')
        self.assertIn('V4_RAW_TIMING_NO_DEVICE', v['reasons'])

    def test_lane40_canonical_with_equal_aliases_still_passes(self):
        # A producer that writes both spellings with equal values is not a
        # schema conflict: v4's native reader still sees seen_wall.
        prearm = dict(LANE40, t_seen_wall=LANE40['seen_wall'],
                      t_attached_wall=LANE40['attach_done_wall'],
                      t_setconfig_wall=LANE40['setconfig_wall'])
        v = self.judge(name='both_spellings', prearm=prearm)
        self.assertEqual((v['verdict'], v['exit']), ('PASS', 0))
        self.assertTrue(v['checks']['v4_raw_timing_ok'])


class TestStrictAndTiming(Base):
    def test_missing_strict_is_d2d5_fail_not_trial_ready(self):
        v = self.judge(name='missing_strict', strict=None)
        self.assertEqual((v['verdict'], v['exit']), ('D2_D5_FAIL', 4))
        self.assertEqual(M.load_v4().judge(v['rundir'])['verdict'], 'TRIAL_READY')

    def test_string_strict_is_inconclusive(self):
        strict = {'strict_pass': 'false', 'D2': 'yes', 'D3': 'yes',
                  'D4': 'yes', 'D5': 'yes'}
        v = self.judge(name='string_strict', strict=strict)
        self.assertEqual(v['exit'], 12)
        self.assertEqual(v['verdict'], 'INCONCLUSIVE')

    def test_nan_seen_is_inconclusive(self):
        prearm = dict(LANE40, seen_wall=float('nan'))
        v = self.judge(name='nan', prearm=prearm)
        self.assertEqual(v['exit'], 12)

    def test_duplicate_key_is_inconclusive(self):
        raw = json.dumps(dict(LANE40, capture_rc=0))[:-1] + ', "seen_wall": 9999.0}'
        v = self.judge(name='dup', raw_prearm=raw)
        self.assertEqual(v['exit'], 12)
        self.assertIn('AMBIGUOUS', ' '.join(v['reasons']).upper())

    def test_list_prearm_is_inconclusive(self):
        v = self.judge(name='list', raw_prearm='[1,2,3]')
        self.assertEqual(v['exit'], 12)
        self.assertEqual(v['verdict'], 'INCONCLUSIVE')

    def test_missing_prearm_is_prearm_missing(self):
        d = make_run(self.root, 'missing')
        os.unlink(os.path.join(d, 'prearm.json'))
        v = M.judge(d)
        self.assertEqual((v['verdict'], v['exit']), ('PREARM_MISSING', 3))

    def test_attach_rc_one_is_timing_fail(self):
        prearm = dict(LANE40, attach_rc=1)
        v = self.judge(name='attach_fail', prearm=prearm)
        self.assertEqual(v['exit'], 2)
        self.assertEqual(v['verdict'], 'TIMING_FAIL')

    def test_seen_outside_window_is_inconclusive(self):
        prearm = dict(LANE40, seen_wall=1030.0)
        v = self.judge(name='late', prearm=prearm)
        self.assertEqual(v['exit'], 12)
        self.assertEqual(v['verdict'], 'INCONCLUSIVE')


class TestLegacyBinding(Base):
    def test_lane39_valid_is_legacy_not_pass(self):
        v = self.judge(name='legacy', prearm=LANE39)
        self.assertEqual((v['verdict'], v['exit']), ('ARMED_IN_BUDGET_LEGACY', 13))
        self.assertEqual(M.load_v4().judge(v['rundir'])['verdict'], 'FAIL_NO_DEVICE')
        self.assertEqual(self.v5_only(v['rundir'])['exit'], 13)

    def test_lane39_without_d6_is_wire_pass(self):
        v = self.judge(name='legacy_no_d6', prearm=LANE39, d6=False)
        self.assertEqual((v['verdict'], v['exit']), ('WIRE_PASS', 10))

    def test_legacy_with_absent_strict_is_d2d5_fail(self):
        v = self.judge(name='legacy_no_strict', prearm=LANE39, strict=None)
        self.assertEqual(v['exit'], 4)


class TestIdentityAndCli(Base):
    def test_identity_pins_both_dependencies(self):
        info = M.identity()
        self.assertEqual(info['schema'], 'carplay-gate-contract/7')
        self.assertEqual(info['dep_v4_pinned'], V4_SHA)
        self.assertEqual(info['dep_v5_pinned'], V5_SHA)
        self.assertTrue(info['dep_v4_ok'])
        self.assertTrue(info['dep_v5_ok'])
        with open(M.__file__, 'rb') as f:
            self.assertEqual(info['sha256'], M.sha256(f.read()))

    def test_require_accepts_pinned_contracts(self):
        for name, sha in (('cp_gate_contract_v4.py', V4_SHA),
                          ('cp_gate_contract_v5.py', V5_SHA)):
            err, info = M.check_contract(os.path.join(HERE, name), sha)
            self.assertIsNone(err, (name, err))
            self.assertEqual(info['sha256'], sha)

    def test_require_rejects_wrong_sha(self):
        err, info = M.check_contract(os.path.join(HERE, 'cp_gate_contract_v4.py'),
                                     '0' * 64)
        self.assertIsNone(info)
        self.assertTrue(err.startswith('CONTRACT_SHA_MISMATCH'))

    def test_json_output_is_strict_json(self):
        d = make_run(self.root, 'json')
        out = os.path.join(self.root, 'verdict.json')
        p = subprocess.run([sys.executable, '-B', M.__file__, d, '--json', out],
                           capture_output=True, text=True)
        self.assertEqual(p.returncode, 0, p.stderr)
        with open(out, encoding='utf-8') as f:
            text = f.read()
        self.assertNotIn('NaN', text)
        json.loads(text)

    def test_usage_error_is_twelve(self):
        p = subprocess.run([sys.executable, '-B', M.__file__], capture_output=True,
                           text=True)
        self.assertEqual(p.returncode, 12)

    def test_exit_vocabulary_is_closed(self):
        d = make_run(self.root, 'vocab')
        self.assertIn(M.judge(d)['exit'], set(M.VERDICT_EXIT.values()))
        empty = tempfile.mkdtemp(dir=self.root)
        self.assertIn(M.judge(empty)['exit'], set(M.VERDICT_EXIT.values()))

    def test_no_promotion_property(self):
        cases = [
            dict(name='p1'),
            dict(name='p2', d6=False),
            dict(name='p3', prc='5'),
            dict(name='p4', capture=1),
            dict(name='p5', strict=dict(OK_STRICT, verdict='FAIL')),
            dict(name='p6', prearm=LANE39),
            dict(name='p7', strict=None),
            dict(name='p8', prearm=ALIAS_ONLY_LANE40),
        ]
        for kw in cases:
            v = M.judge(make_run(self.root, kw.pop('name'), **kw))
            if v['exit'] == 0:
                self.assertEqual(v['family'], 'lane40')
                self.assertEqual(self.v5_only(v['rundir'])['exit'], 0)
                raw = M.load_v4().judge(v['rundir'])
                self.assertEqual(raw['verdict'], 'PROTOCOL_PASS')
                self.assertEqual(raw['timing_verdict'], 'ARMED_IN_BUDGET')
                self.assertTrue(v['checks']['v4_raw_timing_ok'])


class TestRealArchive(Base):
    def test_real_run46_is_d2d5_fail_in_both(self):
        real = os.path.join(os.path.dirname(HERE), '..', '.temp', 'lane-cp-v6',
                            'real', 'run46')
        real = os.path.abspath(real)
        if not os.path.isdir(real):
            self.skipTest('archived run46 not present')
        v = M.judge(real)
        self.assertEqual((v['verdict'], v['exit']), ('D2_D5_FAIL', 4))
        self.assertEqual(v['family'], 'lane39')
        self.assertIn('PRODUCER_SETCONFIG_RC_-6', ' '.join(v['warnings']))


if __name__ == '__main__':
    unittest.main(verbosity=2)