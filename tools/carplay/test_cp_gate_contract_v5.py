#!/usr/bin/env python3
"""Regression suite for cp_gate_contract_v5.py.

The suite imports the *live* carplay40_gate.py as the reference consumer and
proves two things on the same fixture:

  discrimination   every fail-open class the live gate still has is
                   INCONCLUSIVE / a non-zero band in v5
  no promotion     for lane40-schema timelines, v5 reaching
                   ARMED_IN_BUDGET/PASS implies the live gate reached
                   ARMED_IN_BUDGET/PASS (v5 may demote, never promote)

Set CP_GATE_V5_FILE to run the same suite against a mutant copy.
Set CP_GATE_V6_REAL_RUN / CP_GATE_V6_REAL_BASE to point at other real runs.
"""

import importlib.util
import json
import os
import random
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
V5 = os.environ.get('CP_GATE_V5_FILE') or os.path.join(HERE, 'cp_gate_contract_v5.py')
G40 = os.path.join(HERE, 'carplay40_gate.py')
REPO = os.path.dirname(os.path.dirname(HERE))
REAL_RUN = os.environ.get('CP_GATE_V6_REAL_RUN') or os.path.join(
    REPO, '.temp', 'lane-cp-v6', 'real', 'run46')
REAL_BASE = os.environ.get('CP_GATE_V6_REAL_BASE') or os.path.join(
    REPO, '.temp', 'lane-cp-v6', 'real', 'base')
VOCAB = {0, 2, 3, 4, 12, 13}


def _load(path, name):
    spec = importlib.util.spec_from_file_location(name, path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


V = _load(V5, 'cp_gate_v5_under_test')
G = _load(G40, 'carplay40_gate_ref')

BASE_DOC = {
    'schema': 'carplay40-prearm/1',
    'prewarm_start_wall': 940.0, 'prewarm_ready_wall': 950.0,
    'seen_wall': 1011.2, 'attach_start_wall': 1011.25,
    'attach_done_wall': 1011.6, 'attach_rc': 0,
    't_open_wall': 1011.8, 'setconfig_wall': 1011.9,
    't_claim0_wall': 1012.0, 't_readers_wall': 1012.1,
    'armed': True, 'raw_setconfig_rc': 0, 'config_value': 1,
}
OK_STRICT = {'strict_pass': True, 'verdict': 'PASS', 'D1': True, 'D2': True,
             'D3': True, 'D4': True, 'D5': True}
EPOCH, BOOT_START = 1010.0, 1009.0


class Fixture(object):
    """A temp run dir plus the same timeline as a dict for the live gate."""

    def __init__(self, doc=None, strict=OK_STRICT, epoch='1010',
                 start='1009.0', raw_timeline=None, raw_strict=None):
        self.dir = tempfile.mkdtemp(prefix='cpv5-')
        self.doc = doc
        self.epoch = None if epoch is None else float(epoch)
        self.start = None if start is None else float(start)
        self.path = os.path.join(self.dir, 'prearm.json')
        with open(self.path, 'w', encoding='utf-8') as f:
            f.write(raw_timeline if raw_timeline is not None else json.dumps(doc))
        if raw_strict is not None:
            with open(os.path.join(self.dir, 'd2-d5-strict.json'), 'w',
                      encoding='utf-8') as f:
                f.write(raw_strict)
        elif strict is not None:
            with open(os.path.join(self.dir, 'd2-d5-strict.json'), 'w',
                      encoding='utf-8') as f:
                json.dump(strict, f)
        for name, val in (('boot_epoch.txt', epoch), ('boot_cmd_start.txt', start)):
            if val is not None:
                with open(os.path.join(self.dir, name), 'w', encoding='utf-8') as f:
                    f.write(val)

    def v5(self, combine=False):
        return V.judge(self.dir, combine)

    def g40(self):
        return G.judge_timeline(self.doc, self.epoch, self.start)


def doc(**over):
    d = dict(BASE_DOC)
    d.update(over)
    return d


class RealRun(unittest.TestCase):
    def setUp(self):
        for p in (REAL_RUN, REAL_BASE):
            if not os.path.isdir(p):
                self.skipTest('real fixture missing: %s' % p)

    def test_live_gate_cannot_see_the_real_run(self):
        live = subprocess.run([sys.executable, '-B', G40, REAL_RUN, '--combine'],
                              capture_output=True, text=True)
        self.assertEqual(live.returncode, 2, live.stdout[-400:])
        self.assertIn('NO_DEVICE', live.stdout)
        t = V.judge(REAL_RUN, False)
        self.assertEqual(t['verdict'], 'ARMED_IN_BUDGET_LEGACY', t['reasons'])
        offs = t['offsets']
        self.assertAlmostEqual(offs['seen_s'], 7.802, places=2)
        self.assertAlmostEqual(offs['attach_from_boot_cmd_s'], 11.659, places=2)
        self.assertAlmostEqual(offs['setconfig_from_boot_cmd_s'], 12.064, places=2)
        self.assertEqual(t['family'], 'lane39')
        self.assertEqual(t['preproof_basis'], 'start_only')

    def test_real_run_combined_owns_the_d2d5_failure(self):
        v = V.judge(REAL_RUN, True)
        self.assertEqual((v['verdict'], v['exit']), ('D2_D5_FAIL', 4))
        self.assertFalse(v['d2_d5']['D4'])
        self.assertEqual(v['d2_d5']['verdict'], 'FAIL')

    def test_real_base_fixture_unchanged(self):
        live = subprocess.run([sys.executable, '-B', G40, REAL_BASE, '--combine'],
                              capture_output=True, text=True)
        self.assertEqual(live.returncode, 0, live.stdout[-400:])
        v = V.judge(REAL_BASE, True)
        self.assertEqual((v['verdict'], v['exit']), ('PASS', 0))

    def test_real_run_warns_about_producer_setconfig_rc(self):
        t = V.judge(REAL_RUN, False)
        self.assertIn('PRODUCER_SETCONFIG_RC_-6', t['warnings'])


class TypeFailOpens(unittest.TestCase):
    def test_nan_seen_is_inconclusive(self):
        f = Fixture(doc(seen_wall=float('nan')))
        self.assertEqual(f.g40()['verdict'], 'ARMED_IN_BUDGET')
        v = f.v5()
        self.assertEqual(v['verdict'], 'INCONCLUSIVE')
        self.assertTrue('TIMING_FIELD_seen_wall' in ' '.join(v['reasons']) or
                        'NON_FINITE' in ' '.join(v['reasons']).upper())

    def test_armed_string_false_is_inconclusive(self):
        f = Fixture(doc(**{'armed': 'false'}))
        self.assertEqual(f.g40()['verdict'], 'ARMED_IN_BUDGET')
        self.assertEqual(f.v5()['verdict'], 'INCONCLUSIVE')

    def test_raw_rc_bool_false_is_inconclusive(self):
        f = Fixture(doc(raw_setconfig_rc=False))
        self.assertEqual(f.g40()['verdict'], 'ARMED_IN_BUDGET')
        self.assertEqual(f.v5()['verdict'], 'INCONCLUSIVE')

    def test_config_value_true_is_inconclusive(self):
        f = Fixture(doc(config_value=True))
        self.assertEqual(f.g40()['verdict'], 'ARMED_IN_BUDGET')
        self.assertEqual(f.v5()['verdict'], 'INCONCLUSIVE')

    def test_config_value_float_is_inconclusive(self):
        f = Fixture(doc(config_value=1.0))
        self.assertEqual(f.g40()['verdict'], 'ARMED_IN_BUDGET')
        self.assertEqual(f.v5()['verdict'], 'INCONCLUSIVE')

    def test_attach_rc_string_is_inconclusive(self):
        f = Fixture(doc(attach_rc='0'))
        self.assertEqual(f.g40()['verdict'], 'ATTACH_FAILED')
        self.assertEqual(f.v5()['verdict'], 'INCONCLUSIVE')

    def test_string_strongpass_with_string_ds_is_inconclusive(self):
        f = Fixture(doc(), {'strict_pass': 'false', 'D2': 'yes', 'D3': 'yes',
                            'D4': 'yes', 'D5': 'yes'})
        self.assertEqual((f.g40()['verdict'], 'PASS'), ('ARMED_IN_BUDGET', 'PASS'))
        live = subprocess.run([sys.executable, '-B', G40, f.dir, '--combine'],
                              capture_output=True, text=True)
        self.assertEqual(live.returncode, 0, live.stdout[-300:])
        v = f.v5(True)
        self.assertEqual((v['verdict'], v['exit']), ('INCONCLUSIVE', 12))
        self.assertEqual(v['d2_d5']['state'], 'invalid')


class EncodingFailOpens(unittest.TestCase):
    def test_duplicate_timeline_key_is_inconclusive(self):
        raw = json.dumps(doc(seen_wall=9999.0)).replace(
            '"seen_wall": 9999.0', '"seen_wall": 9999.0, "seen_wall": 1011.2')
        f = Fixture(doc(seen_wall=9999.0), raw_timeline=raw)
        live = subprocess.run([sys.executable, '-B', G40, f.dir],
                              capture_output=True, text=True)
        self.assertEqual(live.returncode, 0, live.stdout[-300:])
        v = f.v5()
        self.assertEqual(v['verdict'], 'INCONCLUSIVE')
        self.assertIn('DUPLICATE_KEY', ' '.join(v['reasons']).upper())

    def test_non_finite_json_literal_is_inconclusive(self):
        raw = json.dumps(doc(seen_wall=1011.2)).replace('1011.2', 'NaN', 1)
        f = Fixture(doc(seen_wall=1011.2), raw_timeline=raw)
        v = f.v5()
        self.assertEqual(v['verdict'], 'INCONCLUSIVE')
        self.assertIn('NON_FINITE', ' '.join(v['reasons']).upper())

    def test_list_timeline_never_raises(self):
        f = Fixture(None, raw_timeline='[1]')
        v = f.v5()
        self.assertEqual((v['verdict'], v['exit']), ('INCONCLUSIVE', 12))
        with self.assertRaises(TypeError):
            G.load_timeline(f.dir)

    def test_list_strict_never_raises(self):
        f = Fixture(doc(), raw_strict='[1]')
        v = f.v5(True)
        self.assertEqual((v['verdict'], v['exit']), ('INCONCLUSIVE', 12))
        with self.assertRaises(AttributeError):
            G.strict_view(f.dir)


class BindingFailOpens(unittest.TestCase):
    def test_unknown_producer_schema_is_inconclusive(self):
        f = Fixture(doc(schema='carplay99-prearm/9'))
        self.assertEqual(f.g40()['verdict'], 'ARMED_IN_BUDGET')
        v = f.v5()
        self.assertEqual(v['verdict'], 'INCONCLUSIVE')
        self.assertIn('TIMELINE_UNKNOWN_SCHEMA', ' '.join(v['reasons']))

    def test_alias_conflict_is_inconclusive(self):
        f = Fixture(doc(t_seen_wall=999.0))
        self.assertEqual(f.g40()['verdict'], 'ARMED_IN_BUDGET')
        v = f.v5()
        self.assertEqual(v['verdict'], 'INCONCLUSIVE')
        self.assertIn('ALIAS_CONFLICT', ' '.join(v['reasons']))

    def test_alias_equal_is_accepted(self):
        f = Fixture(doc(t_seen_wall=1011.2, t_attached_wall=1011.6))
        self.assertEqual(f.v5()['verdict'], 'ARMED_IN_BUDGET')

    def test_epoch_conflict_is_inconclusive(self):
        f = Fixture(doc(boot_epoch=1020.0))
        self.assertEqual(f.g40()['verdict'], 'ARMED_IN_BUDGET')
        v = f.v5()
        self.assertEqual(v['verdict'], 'INCONCLUSIVE')
        self.assertIn('EPOCH_CONFLICT', ' '.join(v['reasons']))

    def test_missing_boot_start_is_inconclusive(self):
        f = Fixture(doc(), start=None)
        self.assertEqual(f.g40()['verdict'], 'PREWARM_NOT_BEFORE_BOOT')
        v = f.v5()
        self.assertEqual(v['verdict'], 'INCONCLUSIVE')
        self.assertIn('BOOT_CMD_START_MISSING', ' '.join(v['reasons']))


class OrderFailOpens(unittest.TestCase):
    def test_seen_out_of_window_is_inconclusive(self):
        f = Fixture(doc(seen_wall=1000.0))
        self.assertEqual(f.g40()['verdict'], 'ARMED_IN_BUDGET')
        v = f.v5()
        self.assertEqual(v['verdict'], 'INCONCLUSIVE')
        self.assertIn('TIMING_SEEN_OUT_OF_WINDOW', ' '.join(v['reasons']))

    def test_prewarm_reversed_is_inconclusive(self):
        f = Fixture(doc(prewarm_start_wall=960.0))
        self.assertEqual(f.g40()['verdict'], 'ARMED_IN_BUDGET')
        v = f.v5()
        self.assertEqual(v['verdict'], 'INCONCLUSIVE')
        self.assertIn('prewarm_start_gt_ready', ' '.join(v['reasons']))

    def test_setconfig_late_stays_late(self):
        f = Fixture(doc(setconfig_wall=1035.0, t_open_wall=1011.8))
        self.assertEqual(f.g40()['verdict'], 'SETCONFIG_LATE')
        self.assertEqual(f.v5()['verdict'], 'INCONCLUSIVE')

    def test_missing_strict_keeps_d2d5_fail(self):
        f = Fixture(doc(), strict=None)
        v = f.v5(True)
        self.assertEqual((v['verdict'], v['exit']), ('D2_D5_FAIL', 4))
        self.assertEqual(v['d2_d5']['state'], 'absent')

    def test_genuine_strict_fail_keeps_d2d5_fail(self):
        f = Fixture(doc(), dict(OK_STRICT, strict_pass=False, D4=False,
                                verdict='FAIL'))
        self.assertEqual(f.g40()['verdict'], 'ARMED_IN_BUDGET')
        v = f.v5(True)
        self.assertEqual((v['verdict'], v['exit']), ('D2_D5_FAIL', 4))

    def test_no_seen_is_no_device_both(self):
        f = Fixture(doc(seen_wall=None, attach_start_wall=None,
                        attach_done_wall=None, t_open_wall=None,
                        setconfig_wall=None, attach_rc=None, armed=False,
                        raw_setconfig_rc=None, config_value=None))
        self.assertEqual(f.g40()['verdict'], 'NO_DEVICE')
        self.assertEqual(f.v5()['verdict'], 'NO_DEVICE')

    def test_no_prearm_is_missing_both(self):
        d = tempfile.mkdtemp(prefix='cpv5-empty-')
        self.assertEqual(G.judge_timeline(G.load_timeline(d), None, None)['verdict'],
                         'PREARM_MISSING')
        self.assertEqual(V.judge(d, False)['verdict'], 'PREARM_MISSING')


class Controls(unittest.TestCase):
    def test_valid_lane40_pass(self):
        f = Fixture(doc())
        self.assertEqual((f.v5(True)['verdict'], f.v5(True)['exit']), ('PASS', 0))

    def test_valid_without_optional_open_is_pass(self):
        d = doc()
        for k in ('t_open_wall', 't_claim0_wall', 't_readers_wall',
                  'attach_start_wall'):
            d.pop(k)
        self.assertEqual(Fixture(d).v5(True)['verdict'], 'PASS')

    def test_valid_integer_timestamps_are_pass(self):
        f = Fixture(doc(seen_wall=1011, attach_start_wall=1011,
                        attach_done_wall=1012, t_open_wall=1012,
                        setconfig_wall=1012, t_claim0_wall=1012,
                        t_readers_wall=1012))
        self.assertEqual(f.v5(True)['verdict'], 'PASS')

    def test_legacy_schema_is_never_promoted(self):
        legacy = {'schema': 'carplay39-prearm/1', 't_start_wall': 940.0,
                  't_seen_wall': 1011.2, 't_attached_wall': 1011.6,
                  't_setconfig_wall': 1011.9, 'armed': True,
                  'raw_setconfig_rc': 0, 'config_value': 1}
        f = Fixture(legacy)
        v = f.v5(True)
        self.assertEqual((v['verdict'], v['exit']), ('ARMED_IN_BUDGET_LEGACY', 13))
        self.assertNotEqual(v['verdict'], 'PASS')

    def test_schema_less_lane40_document_is_accepted(self):
        d = doc()
        d.pop('schema')
        self.assertEqual(Fixture(d).v5()['verdict'], 'ARMED_IN_BUDGET')

    def test_schema_less_mixed_document_is_inconclusive(self):
        d = doc(t_seen_wall=1011.2)
        d.pop('schema')
        self.assertEqual(Fixture(d).v5()['verdict'], 'INCONCLUSIVE')

    def test_inconclusive_dominates_strict_failure(self):
        f = Fixture(doc(seen_wall=float('nan')),
                    dict(OK_STRICT, strict_pass=False, D4=False))
        self.assertEqual((f.v5(True)['verdict'], f.v5(True)['exit']),
                         ('INCONCLUSIVE', 12))


class Invariants(unittest.TestCase):
    def _corpus(self):
        docs = []
        for k in ('prewarm_start_wall', 'prewarm_ready_wall', 'seen_wall',
                  'attach_start_wall', 'attach_done_wall', 't_open_wall',
                  'setconfig_wall', 't_claim0_wall', 't_readers_wall'):
            for v in (None, float('nan'), '0', True, 1035.0):
                docs.append(doc(**{k: v}))
            d = doc()
            d.pop(k)
            docs.append(d)
        for k, vals in (('armed', ('true', 1, None, False)),
                        ('raw_setconfig_rc', (False, '0', None, 1)),
                        ('config_value', (True, 1.0, '1', None, 2))):
            for v in vals:
                docs.append(doc(**{k: v}))
        for a, b in (('seen_wall', 'attach_done_wall'),
                     ('attach_done_wall', 'setconfig_wall'),
                     ('setconfig_wall', 't_claim0_wall'),
                     ('t_claim0_wall', 't_readers_wall')):
            d = doc()
            d[a], d[b] = d[b], d[a]
            docs.append(d)
        return docs

    def test_no_promotion_against_live_gate(self):
        promoted = []
        for d in self._corpus():
            v = Fixture(d).v5()
            live = G.judge_timeline(d, EPOCH, BOOT_START)['verdict']
            if v['verdict'] == 'ARMED_IN_BUDGET' and live != 'ARMED_IN_BUDGET':
                promoted.append((d, v['verdict'], live))
        self.assertEqual(promoted, [])

    def test_no_promotion_under_seeded_fuzz(self):
        rnd = random.Random(20261203)
        keys = list(BASE_DOC.keys())
        values = [None, 1035.0, 940.0, 1011.2, 0, 1, True, False, '0',
                  float('nan'), 1.0]
        promoted = []
        for _ in range(300):
            d = dict(BASE_DOC)
            for _ in range(rnd.randint(1, 3)):
                d[rnd.choice(keys)] = rnd.choice(values)
            v = Fixture(d).v5()
            live = G.judge_timeline(d, EPOCH, BOOT_START)['verdict']
            if v['verdict'] == 'ARMED_IN_BUDGET' and live != 'ARMED_IN_BUDGET':
                promoted.append((d, live))
        self.assertEqual(promoted, [])

    def test_verdict_exit_vocabulary_is_closed(self):
        for d in self._corpus():
            v = Fixture(d).v5(True)
            self.assertIn(v['exit'], VOCAB, v)
            self.assertNotEqual(v['exit'], 1)

    def test_random_bytes_never_raise(self):
        rnd = random.Random(7)
        for _ in range(100):
            raw = bytes(rnd.randrange(256) for _ in range(rnd.randrange(0, 64)))
            f = Fixture(None, raw_timeline=raw.decode('latin-1'),
                        raw_strict=raw.decode('latin-1'))
            v = f.v5(True)
            self.assertIn(v['exit'], VOCAB, v)


class Identity(unittest.TestCase):
    def test_identity_matches_file_and_pin(self):
        with open(V5, 'rb') as f:
            digest = V.sha256(f.read())
        info = V.identity()
        self.assertEqual(info['sha256'], digest)
        self.assertEqual(info['schema'], 'carplay-gate-contract/5')
        self.assertTrue(info['dep_v4_ok'])
        self.assertEqual(info['dep_v4_pinned'], V.DEP_V4_SHA)

    def test_modified_v4_dependency_is_refused(self):
        tmp = tempfile.mkdtemp(prefix='cpv5-dep-')
        copy = os.path.join(tmp, 'cp_gate_contract_v4.py')
        with open(V.DEFAULT_V4, 'rb') as src, open(copy, 'wb') as dst:
            dst.write(src.read() + b'\n# tampered\n')
        env = dict(os.environ, CP_V5_CONTRACT_V4=copy, PYTHONDONTWRITEBYTECODE='1')
        p = subprocess.run([sys.executable, '-B', V5, REAL_BASE], env=env,
                           capture_output=True, text=True) if os.path.isdir(REAL_BASE) else None
        if p is not None:
            self.assertEqual(p.returncode, 12)
            self.assertIn('DEP_V4_SHA_MISMATCH', p.stdout)

    def test_require_accepts_pinned_contract(self):
        with open(V.DEFAULT_V4, 'rb') as f:
            digest = V.sha256(f.read())
        err, info = V.check_contract(V.DEFAULT_V4, digest)
        self.assertIsNone(err)
        self.assertEqual(info['schema'], 'carplay-gate-contract/4')

    def test_require_rejects_wrong_expected_sha(self):
        err, info = V.check_contract(V.DEFAULT_V4, '0' * 64)
        self.assertIsNone(info)
        self.assertTrue(err.startswith('CONTRACT_SHA_MISMATCH'), err)

    def test_require_rejects_unknown_contract_schema(self):
        tmp = tempfile.mkdtemp(prefix='cpv5-ident-')
        src = os.path.join(tmp, 'fake_contract.py')
        with open(src, 'w', encoding='utf-8') as f:
            f.write("import hashlib,json,os,sys\n"
                    "if '--identity' in sys.argv:\n"
                    "    print(json.dumps({'schema':'other/9','sha256':"
                    "hashlib.sha256(open(os.path.abspath(__file__),'rb').read())"
                    ".hexdigest()}))\n"
                    "    sys.exit(0)\n")
        err, info = V.check_contract(src)
        self.assertIsNone(info)
        self.assertTrue(err.startswith('CONTRACT_SCHEMA_other/9'), err)


class Cli(unittest.TestCase):
    def test_selftest_and_identity_exit_zero(self):
        for flag in ('--selftest', '--identity'):
            p = subprocess.run([sys.executable, '-B', V5, flag],
                               capture_output=True, text=True)
            self.assertEqual(p.returncode, 0, p.stderr[-300:])

    def test_json_output_is_strict_json(self):
        if not os.path.isdir(REAL_RUN):
            self.skipTest('real run missing')
        out = os.path.join(tempfile.mkdtemp(prefix='cpv5-json-'), 'v5.json')
        p = subprocess.run([sys.executable, '-B', V5, REAL_RUN, '--combine',
                            '--json', out], capture_output=True, text=True)
        self.assertEqual(p.returncode, 4, p.stdout[-300:])
        with open(out, 'r', encoding='utf-8') as f:
            text = f.read()
        self.assertNotIn('NaN', text)
        obj = json.loads(text, parse_constant=lambda tok: self.fail(tok))
        self.assertEqual(obj['verdict'], 'D2_D5_FAIL')

    def test_usage_error_is_inconclusive(self):
        p = subprocess.run([sys.executable, '-B', V5], capture_output=True, text=True)
        self.assertEqual(p.returncode, 12)


if __name__ == '__main__':
    unittest.main(verbosity=1)