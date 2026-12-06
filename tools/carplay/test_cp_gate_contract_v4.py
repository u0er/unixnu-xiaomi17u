#!/usr/bin/env python3
"""Regression suite for cp_gate_contract_v4.py (lane cp-v5).

Set CP_CONTRACT_V4_FILE to test a staged/mutated copy; it must sit next to an
unmodified copy of carplay40_gate.py because the contract imports the lane40
timing maths by module name.  Default: the live file.

Every fixture here is synthetic and local: no device, no adb, no boot.
"""
import importlib.util
import json
import math
import os
import shutil
import struct
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
CONTRACT = os.environ.get('CP_CONTRACT_V4_FILE', os.path.join(HERE, 'cp_gate_contract_v4.py'))
spec = importlib.util.spec_from_file_location('cpg_v4_under_test', CONTRACT)
c = importlib.util.module_from_spec(spec)
spec.loader.exec_module(c)

DETECT = c.DETECT
REPLY = bytes.fromhex(c.REPLY_HEX)
BASE = {'prewarm_start_wall': 95.0, 'prewarm_ready_wall': 99.0,
        'seen_wall': 111.2, 'attach_start_wall': 111.25,
        'attach_done_wall': 111.6, 'attach_rc': 0, 't_open_wall': 111.8,
        'setconfig_wall': 111.9, 't_claim0_wall': 112.0, 't_readers_wall': 112.1,
        'armed': True, 'raw_setconfig_rc': 0, 'config_value': 1, 'capture_rc': 0}
STRICT = {'D1': True, 'D2': True, 'D3': True, 'D4': True, 'D5': True,
          'verdict': 'PASS', 'strict_pass': True}


def frame(seq=7, ack=99, session=10, msg=b'\x1d\x01'):
    payload = b'\x40\x40\x00\x06' + msg
    length = 9 + len(payload) + 1
    head = struct.pack('>HBBBB', length, 0, seq, ack, session)
    raw = b'\xff\x5a' + head
    raw += bytes([(-sum(raw)) & 0xff])
    raw += payload + bytes([(-sum(payload)) & 0xff])
    return raw


class Base(unittest.TestCase):
    def setUp(self):
        self.d = tempfile.mkdtemp(prefix='cpgv3t-')
        self.write('reply.bin', REPLY)
        self.write('ep81.bin', DETECT)
        self.write('OUT.bin', DETECT)
        self.write_json('prearm.json', dict(BASE))
        self.write('boot_epoch.txt', '110.0')
        self.write('boot_cmd_start.txt', '109.0')
        self.write('prearm_rc.txt', '0')
        self.write_json('d2-d5-strict.json', dict(STRICT))

    def tearDown(self):
        shutil.rmtree(self.d, ignore_errors=True)

    def write(self, name, data):
        path = os.path.join(self.d, name)
        if isinstance(data, bytes):
            with open(path, 'wb') as f:
                f.write(data)
        else:
            with open(path, 'w', encoding='utf-8') as f:
                f.write(data)

    def write_json(self, name, obj):
        with open(os.path.join(self.d, name), 'w') as f:
            json.dump(obj, f)

    def timing(self, **over):
        self.write_json('prearm.json', dict(BASE, **over))

    def d6(self, stream, claim, artifact='ep81.bin'):
        self.write(artifact, stream)
        if artifact != 'OUT.bin':
            self.write('OUT.bin', stream)
        self.write_json('d6-device-frame.json', claim)

    def assertVerdict(self, verdict, exit_code, reason=None):
        v = c.judge(self.d)
        self.assertEqual(v['verdict'], verdict, v)
        self.assertEqual(v['exit'], exit_code, v)
        if reason:
            self.assertTrue(any(reason in r for r in v['reasons']), v['reasons'])
        return v


class TimingAudit(Base):
    def test_valid_timeline_is_wire_pass(self):
        self.assertVerdict('WIRE_PASS', 10, 'D6_MISSING')

    def test_nan_seen_is_inconclusive(self):
        self.timing(seen_wall=float('nan'))
        self.assertVerdict('INCONCLUSIVE', 12, 'JSON_AMBIGUOUS')

    def test_inf_seen_is_inconclusive(self):
        self.timing(seen_wall=float('inf'))
        self.assertVerdict('INCONCLUSIVE', 12, 'JSON_AMBIGUOUS')

    def test_bool_seen_is_inconclusive(self):
        self.timing(seen_wall=True)
        self.assertVerdict('INCONCLUSIVE', 12, 'TIMING_FIELD_seen_wall')

    def test_string_seen_is_inconclusive(self):
        self.timing(seen_wall='111.2')
        self.assertVerdict('INCONCLUSIVE', 12, 'TIMING_FIELD_seen_wall')

    def test_seen_before_boot_is_inconclusive(self):
        self.timing(seen_wall=-1e9)
        self.assertVerdict('INCONCLUSIVE', 12, 'TIMING_SEEN_OUT_OF_WINDOW')

    def test_seen_after_budget_is_inconclusive(self):
        self.timing(seen_wall=109.0 + 25.0)
        self.assertVerdict('INCONCLUSIVE', 12, 'TIMING_SEEN_OUT_OF_WINDOW')

    def test_ready_after_seen_is_inconclusive(self):
        self.timing(prewarm_ready_wall=111.5)
        self.assertVerdict('INCONCLUSIVE', 12, 'TIMING_ORDER_ready_gt_seen')

    def test_attach_before_seen_is_inconclusive(self):
        self.timing(attach_done_wall=111.0)
        self.assertVerdict('INCONCLUSIVE', 12, 'TIMING_ORDER_seen_gt_attach_done')

    def test_armed_string_is_inconclusive(self):
        self.timing(armed='false')
        self.assertVerdict('INCONCLUSIVE', 12, 'TIMING_FIELD_armed')


class CaptureGate(Base):
    def test_capture_false_is_inconclusive(self):
        self.timing(capture_rc=False)
        self.assertVerdict('INCONCLUSIVE', 12, 'CAPTURE_RC_TYPE_bool')

    def test_capture_float_is_inconclusive(self):
        self.timing(capture_rc=0.0)
        self.assertVerdict('INCONCLUSIVE', 12, 'CAPTURE_RC_TYPE_float')

    def test_capture_sidecar_conflict_is_inconclusive(self):
        self.write('capture_rc.txt', '1')
        self.assertVerdict('INCONCLUSIVE', 12, 'CAPTURE_RC_CONFLICT')

    def test_capture_sidecar_agrees(self):
        self.write('capture_rc.txt', '0')
        self.assertVerdict('WIRE_PASS', 10)

    def test_capture_sidecar_garbage_is_inconclusive(self):
        self.write('capture_rc.txt', 'zero')
        self.assertVerdict('INCONCLUSIVE', 12, 'CAPTURE_RC_SIDECAR_UNREADABLE')

    def test_prearm_rc_bool_is_inconclusive(self):
        v = c.judge(self.d, prearm_rc=False)
        self.assertEqual(v['verdict'], 'INCONCLUSIVE', v)
        self.assertTrue(any('PREARM_RC_TYPE' in r for r in v['reasons']), v)


class D6Gate(Base):
    def test_d6_contiguous_prefix_is_protocol_pass(self):
        a, b = frame(seq=7), frame(seq=8, msg=b'\x1d\x02')
        self.d6(DETECT + a + b, {'schema': c.D6_SCHEMA, 'direction': 'device_to_host',
                                 'artifact': 'ep81.bin', 'offset': 6,
                                 'bytes_hex': (a + b).hex(),
                                 'after_host_reply_sha256': c.sha256(REPLY)})
        v = self.assertVerdict('PROTOCOL_PASS', 0)
        self.assertEqual(len(v['frames']), 2, v)

    def test_d6_prefix_gap_is_wire_pass(self):
        fr = frame()
        self.d6(DETECT + b'\x00' * 10 + fr,
                {'schema': c.D6_SCHEMA, 'direction': 'device_to_host',
                 'artifact': 'ep81.bin', 'offset': 16, 'bytes_hex': fr.hex(),
                 'after_host_reply_sha256': c.sha256(REPLY)})
        self.assertVerdict('WIRE_PASS', 10, 'D6_PREFIX')

    def test_d6_numeric_bytes_hex_does_not_raise(self):
        self.d6(DETECT + frame(),
                {'schema': c.D6_SCHEMA, 'direction': 'device_to_host',
                 'artifact': 'ep81.bin', 'offset': 6, 'bytes_hex': 5,
                 'after_host_reply_sha256': c.sha256(REPLY)})
        self.assertVerdict('WIRE_PASS', 10, 'D6_BYTES_HEX_NOT_STRING')

    def test_d6_missing_reply_bin_is_wire_pass(self):
        self.d6(DETECT + frame(),
                {'schema': c.D6_SCHEMA, 'direction': 'device_to_host',
                 'artifact': 'ep81.bin', 'offset': 6, 'bytes_hex': frame().hex(),
                 'after_host_reply_sha256': c.sha256(REPLY)})
        os.remove(os.path.join(self.d, 'reply.bin'))
        self.assertVerdict('WIRE_PASS', 10, 'D6_REPLY_BIN_MISSING')

    def test_d6_echo_is_wire_pass(self):
        self.d6(DETECT + REPLY,
                {'schema': c.D6_SCHEMA, 'direction': 'device_to_host',
                 'artifact': 'ep81.bin', 'offset': 6, 'bytes_hex': REPLY.hex(),
                 'after_host_reply_sha256': c.sha256(REPLY)})
        self.assertVerdict('WIRE_PASS', 10, 'D6_IS_HOST_REPLY_ECHO')

    def test_d6_trailing_bytes_is_wire_pass(self):
        fr = frame()
        self.d6(DETECT + fr + b'\x00\x01',
                {'schema': c.D6_SCHEMA, 'direction': 'device_to_host',
                 'artifact': 'ep81.bin', 'offset': 6, 'bytes_hex': fr.hex(),
                 'after_host_reply_sha256': c.sha256(REPLY)})
        self.assertVerdict('WIRE_PASS', 10, 'D6_TRAILING_BYTES')


class Inherited(Base):
    def test_strict_verdict_fail_rejected(self):
        self.write_json('d2-d5-strict.json', dict(STRICT, verdict='FAIL'))
        self.assertVerdict('D2_D5_FAIL', 2)

    def test_strict_string_flags_rejected(self):
        self.write_json('d2-d5-strict.json', dict(STRICT, D2='no'))
        self.assertVerdict('D2_D5_FAIL', 2)

    def test_non_object_prearm_is_inconclusive(self):
        self.write_json('prearm.json', [1])
        self.assertVerdict('INCONCLUSIVE', 12, 'PREARM_JSON_NOT_OBJECT')

    def test_non_object_timeline_is_inconclusive(self):
        self.write_json('prearm.json', [1])
        os.remove(os.path.join(self.d, 'prearm.json'))
        self.write_json('host-timeline.json', 'x')
        self.assertVerdict('INCONCLUSIVE', 12, 'TIMING_UNREADABLE')

    def test_never_emits_pass_token(self):
        self.assertNotIn('PASS', c.VERDICT_EXIT)
        self.assertNotIn('PROTOCOL_PASS', c.VERDICT_EXIT.keys() - {'PROTOCOL_PASS'})

    def test_exit_codes(self):
        self.assertEqual(c.VERDICT_EXIT, {'PROTOCOL_PASS': 0, 'WIRE_PASS': 10,
                                          'TRIAL_READY': 11, 'INCONCLUSIVE': 12})

    def test_judge_never_raises_on_garbage(self):
        bad = [None, [], {}, 'x', 5, True, {'seen_wall': {}}, {'armed': 0}]
        for value in bad:
            self.write_json('prearm.json', value)
            self.write_json('d2-d5-strict.json', value)
            self.write_json('d6-device-frame.json', value)
            v = c.judge(self.d)  # must not raise
            self.assertIn(v['verdict'], list(c.VERDICT_EXIT) + ['FAIL_PREARM_MISSING'])


class ArtifactEncoding(Base):
    def raw(self, name, drop, extra):
        obj = dict(BASE)
        for key in drop:
            obj.pop(key, None)
        text = json.dumps(obj)
        text = text[:-1] + ', ' + extra + '}'
        self.write(name, text)

    def test_duplicate_capture_key_is_inconclusive(self):
        self.raw('prearm.json', ('capture_rc',), '"capture_rc": 1, "capture_rc": 0')
        self.assertVerdict('INCONCLUSIVE', 12, 'PREARM_JSON_AMBIGUOUS')

    def test_duplicate_seen_key_is_inconclusive(self):
        self.write('prearm_rc.txt', '0')
        self.raw('prearm.json', ('seen_wall',), '"seen_wall": 9999.0, "seen_wall": 111.2')
        self.assertVerdict('INCONCLUSIVE', 12, 'PREARM_JSON_AMBIGUOUS')

    def test_duplicate_seen_in_host_timeline_is_inconclusive(self):
        os.remove(os.path.join(self.d, 'prearm.json'))
        self.write('host-timeline.json',
                   json.dumps(BASE)[:-1] + ', "seen_wall": 9999.0, "seen_wall": 111.2}')
        self.assertVerdict('INCONCLUSIVE', 12, 'TIMING_UNREADABLE')

    def test_duplicate_strict_key_is_inconclusive(self):
        obj = dict(STRICT)
        obj.pop('strict_pass')
        self.write('d2-d5-strict.json',
                   json.dumps(obj)[:-1] + ', "strict_pass": false, "strict_pass": true}')
        self.assertVerdict('INCONCLUSIVE', 12, 'D2_D5_JSON_AMBIGUOUS')

    def test_duplicate_d6_key_is_wire_pass(self):
        fr = frame()
        self.write('ep81.bin', DETECT + fr)
        obj = {'schema': c.D6_SCHEMA, 'direction': 'device_to_host',
               'artifact': 'ep81.bin', 'bytes_hex': fr.hex(),
               'after_host_reply_sha256': c.sha256(REPLY)}
        self.write('d6-device-frame.json',
                   json.dumps(obj)[:-1] + ', "offset": 999, "offset": 6}')
        self.assertVerdict('WIRE_PASS', 10, 'D6_JSON_AMBIGUOUS')

    def test_nan_in_unused_prearm_field_is_inconclusive(self):
        self.write('prearm.json', json.dumps(BASE)[:-1] + ', "noise": NaN}')
        self.assertVerdict('INCONCLUSIVE', 12, 'PREARM_JSON_AMBIGUOUS')

    def test_overflow_float_in_unused_field_is_inconclusive(self):
        self.write('prearm.json', json.dumps(BASE)[:-1] + ', "noise": 1e999}')
        self.assertVerdict('INCONCLUSIVE', 12, 'PREARM_JSON_AMBIGUOUS')

    def test_bad_utf8_capture_sidecar_is_inconclusive(self):
        self.write('capture_rc.txt', b'\xff0\n')
        self.assertVerdict('INCONCLUSIVE', 12, 'CAPTURE_RC_SIDECAR_UNREADABLE')

    def test_bad_utf8_prearm_rc_is_inconclusive(self):
        self.write('prearm_rc.txt', b'\xff0\n')
        self.assertVerdict('INCONCLUSIVE', 12, 'PREARM_RC_MISSING')

    def test_unicode_digit_capture_sidecar_is_unreadable(self):
        self.write('capture_rc.txt', '\u0660')
        self.assertVerdict('INCONCLUSIVE', 12, 'CAPTURE_RC_SIDECAR_UNREADABLE')

    def test_unicode_digit_prearm_rc_is_missing(self):
        self.write('prearm_rc.txt', '\u0660')
        self.assertVerdict('INCONCLUSIVE', 12, 'PREARM_RC_MISSING')

    def test_corrupt_strict_is_inconclusive(self):
        self.write('d2-d5-strict.json', '{oops')
        self.assertVerdict('INCONCLUSIVE', 12, 'D2_D5_JSON_UNREADABLE')

    def test_list_strict_is_inconclusive(self):
        self.write('d2-d5-strict.json', '[1]')
        self.assertVerdict('INCONCLUSIVE', 12, 'D2_D5_JSON_NOT_OBJECT')

    def test_absent_strict_is_trial_ready(self):
        os.remove(os.path.join(self.d, 'd2-d5-strict.json'))
        self.assertVerdict('TRIAL_READY', 11, 'D2_D5_STRICT_MISSING')


class ReplyShape(Base):
    def _claim(self, reply, stream=None):
        fr = frame()
        stream = DETECT + fr if stream is None else stream
        self.write('reply.bin', reply)
        self.write('ep81.bin', stream)
        self.write_json('d6-device-frame.json',
                        {'schema': c.D6_SCHEMA, 'direction': 'device_to_host',
                         'artifact': 'ep81.bin', 'offset': 6,
                         'bytes_hex': fr.hex(),
                         'after_host_reply_sha256': c.sha256(reply)})

    def test_random_45b_reply_is_wire_pass(self):
        self._claim(b'\x11' * 45)
        self.assertVerdict('WIRE_PASS', 10, 'D6_REPLY_BIN_STRUCTURE')

    def test_reply_wrong_message_is_wire_pass(self):
        wrong = REPLY[:29] + frame(seq=100, msg=b'\x1d\x02')
        self._claim(wrong)
        self.assertVerdict('WIRE_PASS', 10, 'D6_REPLY_BIN_STRUCTURE_msg')

    def test_reply_short_is_wire_pass(self):
        self._claim(REPLY[:44])
        self.assertVerdict('WIRE_PASS', 10, 'D6_REPLY_BIN_44_B')

    def test_canonical_reply_shape_is_accepted(self):
        fr = frame()
        self.write('ep81.bin', DETECT + fr)
        self.write_json('d6-device-frame.json',
                        {'schema': c.D6_SCHEMA, 'direction': 'device_to_host',
                         'artifact': 'ep81.bin', 'offset': 6,
                         'bytes_hex': fr.hex(),
                         'after_host_reply_sha256': c.sha256(REPLY)})
        self.assertVerdict('PROTOCOL_PASS', 0)


class TimelineOrder(Base):
    def test_prewarm_ready_before_start_is_inconclusive(self):
        self.timing(prewarm_start_wall=99.0, prewarm_ready_wall=95.0)
        self.assertVerdict('INCONCLUSIVE', 12, 'TIMING_ORDER_prewarm_start_gt_ready')

    def test_attach_start_after_done_is_inconclusive(self):
        self.timing(attach_start_wall=111.9)
        self.assertVerdict('INCONCLUSIVE', 12, 'TIMING_ORDER_attach_start_gt_attach_done')

    def test_attach_done_after_t_open_is_inconclusive(self):
        self.timing(attach_done_wall=111.85)
        self.assertVerdict('INCONCLUSIVE', 12, 'TIMING_ORDER_attach_done_gt_t_open')

    def test_t_open_after_setconfig_is_inconclusive(self):
        self.timing(t_open_wall=111.95)
        self.assertVerdict('INCONCLUSIVE', 12, 'TIMING_ORDER_t_open_gt_setconfig')

    def test_setconfig_after_claim0_is_inconclusive(self):
        self.timing(setconfig_wall=112.05)
        self.assertVerdict('INCONCLUSIVE', 12, 'TIMING_ORDER_setconfig_gt_claim0')

    def test_claim0_after_readers_is_inconclusive(self):
        self.timing(t_claim0_wall=112.2)
        self.assertVerdict('INCONCLUSIVE', 12, 'TIMING_ORDER_claim0_gt_readers')

    def test_monotonic_chain_is_wire_pass(self):
        self.assertVerdict('WIRE_PASS', 10)



class Robustness(Base):
    def test_random_sidecar_bytes_never_raise(self):
        import random
        rng = random.Random(20261204)
        for _ in range(200):
            for name in ('capture_rc.txt', 'prearm_rc.txt'):
                self.write(name, bytes(rng.randrange(256) for _ in range(rng.randrange(0, 8))))
            v = c.judge(self.d)
            self.assertIn(v['exit'], (0, 2, 10, 11, 12), v)

    def test_multiline_capture_sidecar_is_unreadable(self):
        self.write('capture_rc.txt', '0\n1\n')
        self.assertVerdict('INCONCLUSIVE', 12, 'CAPTURE_RC_SIDECAR_UNREADABLE')

    def test_nan_in_strict_is_inconclusive(self):
        self.write('d2-d5-strict.json', json.dumps(STRICT)[:-1] + ', "noise": NaN}')
        self.assertVerdict('INCONCLUSIVE', 12, 'D2_D5_JSON_AMBIGUOUS')



    def test_deeply_nested_json_never_raises(self):
        self.write('prearm.json', '[' * 5000 + ']' * 5000)
        self.assertVerdict('INCONCLUSIVE', 12, 'PREARM_JSON_UNREADABLE')


if __name__ == '__main__':
    unittest.main(verbosity=2)