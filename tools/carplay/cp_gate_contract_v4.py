#!/usr/bin/env python3
"""cp_gate_contract_v4.py -- CarPlay evidence gate, fail-closed input audit (v4).

v3 (docs/CP_LANEV4_2026-12-03.md) closed four boundaries v2.1 still trusted:
finite/ordered timing, real-int ``capture_rc`` plus sidecar cross-check, a
contiguous D6 frame prefix, and non-string D6 claims.  v4 audits the layer
below those checks -- the artifact encoding itself:

  1. duplicate JSON keys -- Python's ``json.load`` silently keeps the last
     value, so ``{"capture_rc": 1, "capture_rc": 0}`` was read as a successful
     capture and a duplicated ``strict_pass`` could flip false to true.  Every
     artifact now goes through ``load_json_state``; a duplicate key or a
     non-finite number is *ambiguous*, not normalized -> INCONCLUSIVE.
  2. sidecar encoding -- a non-UTF-8 ``capture_rc.txt`` / ``prearm_rc.txt``
     raised UnicodeDecodeError and exited 1 (outside 0/10/11/12/2).  Text
     sidecars are decoded defensively and only ASCII digits are accepted;
     U+0660 and friends no longer pass as ``0``.
  3. malformed strict evidence -- a present-but-corrupt ``d2-d5-strict.json``
     mapped to TRIAL_READY (11), i.e. a readiness verdict from unusable
     evidence.  Absent is still TRIAL_READY; present-and-bad is INCONCLUSIVE.
  4. timeline order -- v3 checked four relations around ``seen``; reversed
     prewarm, attach, open, setconfig, claim and readers pairs still passed.
     v4 adds every remaining adjacent relation.
  5. reply shape -- a random 45 B ``reply.bin`` satisfied the length check and
     the D6 claim reached PROTOCOL_PASS.  v4 requires the two-frame iAP2 host
     reply shape (SYN|ACK session 10 + 0x1D00) before D6 can pass.

The verdict ladder, the D6 frame checks and the exit vocabulary 0/10/11/12/2
are inherited unchanged.  ``PASS`` is still not a token this module can emit.

Usage:
  python -B tools/carplay/cp_gate_contract_v4.py RUNDIR [--json OUT] [--selftest]
"""
import argparse
import hashlib
import json
import math
import os
import re
import struct
import sys

DETECT = bytes.fromhex('ff550200ee10')
REPLY_BYTES = 45
REPLY_HEX = ('ff5a001dc063000a5d011e0fa00fa003e804030a00020b02010c010268'
             'ff5a00100064000a29404000061d005d')
BUDGET_S = 20.0

MARKER = b'\xff\x5a'
SCHEMA = 'carplay-gate-contract/4'
D6_SCHEMA = 'carplay-d6/1'
MAX_FRAME = 4096
MIN_FRAME = 9

#: Wall-clock fields the timing judge reads.  Each present value must be a real
#: finite number: NaN/Infinity pass every chained comparison in judge_timeline.
TIMESTAMP_FIELDS = (
    'prewarm_start_wall', 'prewarm_ready_wall', 'seen_wall',
    'attach_start_wall', 'attach_done_wall', 't_open_wall',
    'setconfig_wall', 't_claim0_wall', 't_readers_wall',
)
INT_FIELDS = ('attach_rc', 'raw_setconfig_rc', 'config_value')

VERDICT_EXIT = {
    'PROTOCOL_PASS': 0,
    'WIRE_PASS': 10,
    'TRIAL_READY': 11,
    'INCONCLUSIVE': 12,
}


def sha256(b):
    return hashlib.sha256(b).hexdigest()


def _u16(b):
    return (b[0] << 8) | b[1]


class _DuplicateKey(ValueError):
    pass


class _NonFinite(ValueError):
    pass


def _pairs_no_dup(pairs):
    out = {}
    for key, value in pairs:
        if key in out:
            raise _DuplicateKey(key)
        out[key] = value
    return out


def _finite_float(token):
    value = float(token)
    if not math.isfinite(value):
        raise _NonFinite(token)
    return value


def _reject_constant(token):
    raise _NonFinite(token)


# Fail-closed nesting bound.  CPython's C-level recursion inside the json
# scanner is platform/version dependent: the same 3.12 family that raises
# RecursionError on one OS happily parses thousands of nested brackets on
# another (ubuntu-latest py3.12 parsed a 5000-deep list that win py3.12
# rejected).  A run artifact is never legitimately this deep, so depth is
# decided by a flat scan before parsing instead of by stack behaviour.
# Over-deep or otherwise unparseable input is UNREADABLE; only a
# successfully parsed non-object stays NOT_OBJECT.
_JSON_MAX_DEPTH = 200


def _json_max_depth(text):
    """Max {[/}]/ nesting depth outside JSON strings; pure scan, no recursion."""
    depth = max_depth = 0
    in_str = esc = False
    for ch in text:
        if in_str:
            if esc:
                esc = False
            elif ch == '\\':
                esc = True
            elif ch == '"':
                in_str = False
            continue
        if ch == '"':
            in_str = True
        elif ch in '{[':
            depth += 1
            if depth > max_depth:
                max_depth = depth
        elif ch in '}]' and depth > 0:
            depth -= 1
    return max_depth


def load_json_state(path):
    """Read one JSON artifact without normalizing ambiguous encodings.

    Returns ``(state, obj, detail)``.  ``state`` is ``absent``, ``unreadable``,
    ``ambiguous`` or ``ok``.  Duplicate object keys and non-finite numbers are
    ambiguous by construction: Python's default loader silently picks one of
    two contradictory records (``json.load`` keeps the last duplicate), which
    is exactly the fail-open class v4 is closing.
    Nesting deeper than ``_JSON_MAX_DEPTH`` is unreadable by construction.
    """
    try:
        with open(path, 'r', encoding='utf-8') as f:
            text = f.read()
    except FileNotFoundError:
        return 'absent', None, None
    except (OSError, UnicodeError) as exc:
        return 'unreadable', None, type(exc).__name__
    depth = _json_max_depth(text)
    if depth > _JSON_MAX_DEPTH:
        return 'unreadable', None, 'JSON_DEPTH_%d_GT_%d' % (depth, _JSON_MAX_DEPTH)
    try:
        obj = json.loads(text, object_pairs_hook=_pairs_no_dup,
                         parse_float=_finite_float,
                         parse_constant=_reject_constant)
    except _DuplicateKey as exc:
        return 'ambiguous', None, 'duplicate_key:%s' % exc
    except _NonFinite as exc:
        return 'ambiguous', None, 'non_finite:%s' % exc
    except (ValueError, UnicodeError, RecursionError) as exc:
        return 'unreadable', None, type(exc).__name__
    except Exception as exc:  # fail-closed: any loader fault is unreadable
        return 'unreadable', None, type(exc).__name__
    return 'ok', obj, None


def load_json(path):
    state, obj, _ = load_json_state(path)
    return obj if state == 'ok' else None


def load_text_state(path):
    """Decode a text sidecar; invalid UTF-8 is a state, not an exception."""
    try:
        with open(path, 'r', encoding='utf-8') as f:
            return 'ok', f.read()
    except FileNotFoundError:
        return 'absent', None
    except (OSError, UnicodeError):
        return 'unreadable', None


def load_text(path):
    state, text = load_text_state(path)
    return text if state == 'ok' else None


def load_bytes(path):
    try:
        with open(path, 'rb') as f:
            return f.read()
    except OSError:
        return None


def parse_frames(buf, start=0):
    """Parse a run of iAP2 frames.  Returns (frames, errors)."""
    frames, errors = [], []
    off = start
    while off < len(buf):
        end = off + MIN_FRAME
        if end > len(buf):
            errors.append('frame@%d: truncated header (%d B left)' % (off, len(buf) - off))
            break
        if buf[off:off + 2] != MARKER:
            errors.append('frame@%d: marker %s != ff5a' % (off, buf[off:off + 2].hex()))
            break
        length = _u16(buf[off + 2:off + 4])
        if length < MIN_FRAME or length > MAX_FRAME:
            errors.append('frame@%d: length %d outside [%d, %d]' % (off, length, MIN_FRAME, MAX_FRAME))
            break
        fend = off + length
        if fend > len(buf):
            errors.append('frame@%d: length %d runs past buffer (%d B left)' % (off, length, len(buf) - off))
            break
        raw = buf[off:fend]
        hsum = (-sum(raw[0:8])) & 0xff
        if raw[8] != hsum:
            errors.append('frame@%d: header csum %02x != %02x' % (off, raw[8], hsum))
            break
        payload = raw[9:-1] if length > MIN_FRAME else b''
        if payload:
            psum = (-sum(payload)) & 0xff
            if raw[-1] != psum:
                errors.append('frame@%d: payload csum %02x != %02x' % (off, raw[-1], psum))
                break
        frame = {'offset': off, 'len': length, 'ctl': raw[4], 'seq': raw[5],
                 'ack': raw[6], 'session': raw[7], 'msg': None, 'sha256': sha256(raw)}
        if len(payload) >= 6 and payload[0:2] == b'\x40\x40':
            total = _u16(payload[2:4])
            if total == len(payload):
                frame['msg'] = _u16(payload[4:6])
        frames.append(frame)
        off = fend
    return frames, errors


def _tuple(f):
    return (f['ctl'], f['seq'], f['ack'], f['session'], f['msg'])


def read_prearm_rc(rundir):
    state, t = load_text_state(os.path.join(rundir, 'prearm_rc.txt'))
    if state != 'ok':
        return None
    if not re.fullmatch(r'[+-]?[0-9]+', t.strip()):
        return None
    return int(t.strip())


def read_capture_sidecar(rundir):
    """Return (state, value) for capture_rc.txt.

    state is 'absent' (no file), 'unreadable' (OS/decode error), 'bad'
    (present but not an ASCII integer) or 'ok'.  A present-but-unreadable
    sidecar is not the same as no sidecar; ``int()`` also accepts Unicode
    digits, so the regex is ASCII-only on purpose.
    """
    state, t = load_text_state(os.path.join(rundir, 'capture_rc.txt'))
    if state == 'absent':
        return 'absent', None
    if state != 'ok':
        return 'unreadable', None
    if not re.fullmatch(r'[+-]?[0-9]+', t.strip()):
        return 'bad', None
    return 'ok', int(t.strip())


def audit_timeline(timeline, epoch, boot_start):
    """Return a list of reasons why the raw timing input cannot be trusted."""
    problems = []
    if not isinstance(timeline, dict):
        return ['TIMING_NOT_OBJECT']
    for k in TIMESTAMP_FIELDS:
        v = timeline.get(k)
        if v is None:
            continue
        if type(v) not in (int, float) or not math.isfinite(v):
            problems.append('TIMING_FIELD_%s_%r' % (k, v))
    for k in INT_FIELDS:
        v = timeline.get(k)
        if v is None:
            continue
        if type(v) is not int:
            problems.append('TIMING_FIELD_%s_%r' % (k, v))
    if type(timeline.get('armed')) is not bool:
        problems.append('TIMING_FIELD_armed_%r' % (timeline.get('armed'),))
    if problems:
        return problems
    for k, v in (('boot_epoch', epoch), ('boot_cmd_start', boot_start)):
        if v is not None and (type(v) not in (int, float) or not math.isfinite(v)):
            problems.append('TIMING_FIELD_%s_%r' % (k, v))
    if problems or epoch is None or boot_start is None:
        return problems or ['TIMING_CLOCK_MISSING']

    start = timeline.get('prewarm_start_wall')
    ready = timeline.get('prewarm_ready_wall')
    seen = timeline.get('seen_wall')
    attach_start = timeline.get('attach_start_wall')
    attach_done = timeline.get('attach_done_wall')
    t_open = timeline.get('t_open_wall')
    setconfig = timeline.get('setconfig_wall')
    claim0 = timeline.get('t_claim0_wall')
    readers = timeline.get('t_readers_wall')
    if seen is None:
        return problems  # judge_timeline will say NO_DEVICE
    if not (boot_start <= seen < boot_start + BUDGET_S):
        problems.append('TIMING_SEEN_OUT_OF_WINDOW_%.3f' % (seen - boot_start))
    if ready is not None and ready > seen:
        problems.append('TIMING_ORDER_ready_gt_seen')
    if attach_start is not None and seen > attach_start:
        problems.append('TIMING_ORDER_seen_gt_attach_start')
    if attach_done is not None and seen > attach_done:
        problems.append('TIMING_ORDER_seen_gt_attach_done')
    if attach_done is not None and setconfig is not None and attach_done > setconfig:
        problems.append('TIMING_ORDER_attach_done_gt_setconfig')
    # v4: the remaining adjacent relations.  Each pair is checked only when
    # both values are present, so older runs without e.g. t_open still pass.
    if start is not None and ready is not None and start > ready:
        problems.append('TIMING_ORDER_prewarm_start_gt_ready')
    if attach_start is not None and attach_done is not None and attach_start > attach_done:
        problems.append('TIMING_ORDER_attach_start_gt_attach_done')
    if attach_done is not None and t_open is not None and attach_done > t_open:
        problems.append('TIMING_ORDER_attach_done_gt_t_open')
    if t_open is not None and setconfig is not None and t_open > setconfig:
        problems.append('TIMING_ORDER_t_open_gt_setconfig')
    if setconfig is not None and claim0 is not None and setconfig > claim0:
        problems.append('TIMING_ORDER_setconfig_gt_claim0')
    if claim0 is not None and readers is not None and claim0 > readers:
        problems.append('TIMING_ORDER_claim0_gt_readers')
    return problems


def validate_reply(reply):
    """Require the 45 B host reply to have the two-frame iAP2 shape.

    v3 only required 45 B and SHA-bound the D6 claim to that file.  A random
    45 B file therefore satisfied ``reply.bin`` and the claimed device frame
    reached PROTOCOL_PASS.  The real reply (and the probe fixture) parses as
    SYN|ACK session 10 followed by the 0x1D00 wrapper; that is the shape a
    host reply must have before it can attest ordering.
    """
    if reply is None or len(reply) != REPLY_BYTES:
        return False, 'length_%s' % (None if reply is None else len(reply))
    frames, errors = parse_frames(reply)
    if errors:
        return False, 'parse_%s' % errors[0]
    if len(frames) != 2:
        return False, 'frames_%d' % len(frames)
    if frames[0]['ctl'] != 0xc0:
        return False, 'syn_ctl_%02x' % frames[0]['ctl']
    if frames[0]['session'] != 10 or frames[1]['session'] != 10:
        return False, 'session_%d_%d' % (frames[0]['session'], frames[1]['session'])
    if frames[1]['msg'] != 0x1d00:
        return False, 'msg_%s' % frames[1]['msg']
    return True, None


def validate_d6(rundir, claim, claim_state='ok', claim_detail=None):
    """Return (ok, reasons, frames, observed).  Never raises on bad input."""
    reasons = []
    out = {'present': claim is not None, 'valid': False, 'frames': [], 'reasons': reasons}
    if claim_state in ('unreadable', 'ambiguous'):
        reasons.append('D6_JSON_%s_%s' % (claim_state.upper(), claim_detail))
        return False, reasons, [], out
    if claim is None:
        reasons.append('D6_MISSING')
        return False, reasons, [], out
    if not isinstance(claim, dict):
        reasons.append('D6_NOT_OBJECT')
        return False, reasons, [], out
    if claim.get('schema') != D6_SCHEMA:
        reasons.append('D6_SCHEMA_%s' % claim.get('schema'))
    if claim.get('direction') != 'device_to_host':
        reasons.append('D6_DIRECTION_%s' % claim.get('direction'))
    artifact = claim.get('artifact')
    if not isinstance(artifact, str) or artifact not in ('ep81.bin', 'OUT.bin'):
        reasons.append('D6_ARTIFACT_NOT_IN_%s' % artifact)
        return False, reasons, [], out
    blob = load_bytes(os.path.join(rundir, artifact))
    if blob is None:
        reasons.append('D6_ARTIFACT_MISSING_%s' % artifact)
        return False, reasons, [], out
    if not blob.startswith(DETECT):
        reasons.append('D6_STREAM_HEAD_%s' % blob[:6].hex())
    offset = claim.get('offset')
    if type(offset) is not int or offset < len(DETECT):
        reasons.append('D6_OFFSET_%s' % offset)
        return False, reasons, [], out
    hex_claim = claim.get('bytes_hex')
    if not isinstance(hex_claim, str):
        reasons.append('D6_BYTES_HEX_NOT_STRING_%r' % (hex_claim,))
        return False, reasons, [], out
    try:
        expected = bytes.fromhex(hex_claim)
    except ValueError:
        reasons.append('D6_BYTES_HEX_INVALID')
        return False, reasons, [], out
    if not expected:
        reasons.append('D6_BYTES_EMPTY')
        return False, reasons, [], out
    # v3: the claim may not skip unparsed bytes.  Everything between the DETECT
    # marker and the claimed frame must itself be whole, valid frames.
    prefix = blob[len(DETECT):offset]
    if prefix:
        pframes, perrors = parse_frames(prefix)
        if perrors:
            reasons.append('D6_PREFIX_%s' % perrors[0])
            return False, reasons, [], out
        if not pframes or pframes[-1]['offset'] + pframes[-1]['len'] != len(prefix):
            reasons.append('D6_PREFIX_GAP_%d' % len(prefix))
            return False, reasons, [], out
    observed = blob[offset:offset + len(expected)]
    out['observed_bytes'] = len(observed)
    if observed != expected:
        reasons.append('D6_ARTIFACT_DISAGREES (%d B vs claim %d B)' % (len(observed), len(expected)))
        return False, reasons, [], out
    if blob[offset + len(expected):]:
        reasons.append('D6_TRAILING_BYTES_%d' % (len(blob) - offset - len(expected)))
        return False, reasons, [], out
    frames, errors = parse_frames(expected)
    out['frames'] = frames
    if errors:
        reasons.extend('D6_' + e for e in errors)
        return False, reasons, [], out
    if not frames:
        reasons.append('D6_NO_FRAMES')
    reply_path = os.path.join(rundir, 'reply.bin')
    if not os.path.isfile(reply_path):
        reasons.append('D6_REPLY_BIN_MISSING')
        return False, reasons, [], out
    reply = load_bytes(reply_path)
    if reply is None or len(reply) != REPLY_BYTES:
        reasons.append('D6_REPLY_BIN_%s_B' % (None if reply is None else len(reply)))
        return False, reasons, [], out
    reply_ok, reply_detail = validate_reply(reply)
    if not reply_ok:
        reasons.append('D6_REPLY_BIN_STRUCTURE_%s' % reply_detail)
        return False, reasons, [], out
    if sha256(expected) == sha256(reply):
        reasons.append('D6_IS_HOST_REPLY_ECHO')
    reply_tuples = {_tuple(f) for f in parse_frames(reply)[0]}
    novel = [f for f in frames if _tuple(f) not in reply_tuples]
    if not novel:
        reasons.append('D6_NO_NOVEL_FRAME_TUPLE')
    after = claim.get('after_host_reply_sha256')
    if after != sha256(reply):
        reasons.append('D6_ORDER_SHA_%s' % after)
    ok = not reasons
    out['valid'] = ok
    return ok, reasons, frames, out


def judge(rundir, timing=None, strict=None, prearm=None, prearm_rc=None,
          d6=None, capture_sidecar=None):
    """Pure verdict ladder.  Every input is read only from ``rundir`` or explicit."""
    if prearm is None:
        prearm_state, prearm_obj, prearm_detail = load_json_state(
            os.path.join(rundir, 'prearm.json'))
        prearm = prearm_obj
    else:
        prearm_state, prearm_detail = 'ok', None
    prearm_bad = False
    if prearm is not None and not isinstance(prearm, dict):
        prearm_bad = True
        prearm = None

    if strict is None:
        strict_state, strict_obj, strict_detail = load_json_state(
            os.path.join(rundir, 'd2-d5-strict.json'))
        strict_bad = strict_state in ('unreadable', 'ambiguous')
        if strict_state == 'ok' and not isinstance(strict_obj, dict):
            strict_bad = True
        strict = strict_obj if isinstance(strict_obj, dict) else None
    else:
        strict_state, strict_detail = 'ok', None
        strict_bad = not isinstance(strict, dict)
        if strict_bad:
            strict = None

    if timing is None:
        timing = load_timing(rundir)
    if d6 is None:
        d6_state, d6_obj, d6_detail = load_json_state(
            os.path.join(rundir, 'd6-device-frame.json'))
        d6 = d6_obj
    else:
        d6_state, d6_detail = 'ok', None

    if prearm_rc is None:
        prearm_rc = read_prearm_rc(rundir)
    if capture_sidecar is None:
        sidecar_state, sidecar_value = read_capture_sidecar(rundir)
    else:
        sidecar_state, sidecar_value = capture_sidecar

    reasons = []
    checks = {'timing_ok': False, 'prc_zero': False, 'capture_ok': False,
              'd2_d5': False, 'd6': False}
    out = {'schema': SCHEMA, 'rundir': os.path.abspath(rundir), 'kind': 'verdict',
           'checks': checks, 'reasons': reasons, 'verdict': None, 'exit': None,
           'prearm_rc': prearm_rc,
           'capture_rc': (prearm or {}).get('capture_rc'),
           'capture_sidecar': sidecar_value,
           'timing_verdict': timing.get('verdict') if isinstance(timing, dict) else None,
           'strict_verdict': (strict or {}).get('verdict'),
           'd6': None, 'frames': []}

    # A malformed artifact is not the same as an absent one.  In particular a
    # present-but-corrupt d2-d5-strict.json must not become TRIAL_READY.
    if prearm_state in ('unreadable', 'ambiguous'):
        reasons.append('PREARM_JSON_%s_%s' % (prearm_state.upper(), prearm_detail))
        return _finish(out, 'INCONCLUSIVE')
    if prearm_bad:
        reasons.append('PREARM_JSON_NOT_OBJECT')
        return _finish(out, 'INCONCLUSIVE')

    if timing is None:
        reasons.append('TIMING_MISSING')
        return _finish(out, 'INCONCLUSIVE')
    if not isinstance(timing, dict):
        reasons.append('TIMING_NOT_OBJECT')
        return _finish(out, 'INCONCLUSIVE')
    if timing.get('verdict') in ('UNREADABLE', 'INVALID_INPUT'):
        reasons.append('TIMING_%s (%s)' % (timing.get('verdict'), timing.get('error')))
        return _finish(out, 'INCONCLUSIVE')
    checks['timing_ok'] = timing.get('verdict') == 'ARMED_IN_BUDGET'
    if not checks['timing_ok']:
        reasons.append('TIMING_%s' % timing.get('verdict'))
        return _finish(out, 'FAIL_%s' % timing.get('verdict'))

    if prearm_rc is None:
        reasons.append('PREARM_RC_MISSING (unknown is not zero)')
        return _finish(out, 'INCONCLUSIVE')
    if type(prearm_rc) is not int:
        reasons.append('PREARM_RC_TYPE_%s_%r' % (type(prearm_rc).__name__, prearm_rc))
        return _finish(out, 'INCONCLUSIVE')
    checks['prc_zero'] = prearm_rc == 0
    if not checks['prc_zero']:
        reasons.append('PREARM_RC_%d' % prearm_rc)
        return _finish(out, 'TRIAL_PREREQ_FAIL')

    cap = (prearm or {}).get('capture_rc')
    if cap is None:
        reasons.append('CAPTURE_RC_MISSING')
        return _finish(out, 'INCONCLUSIVE')
    if type(cap) is not int:
        reasons.append('CAPTURE_RC_TYPE_%s_%r' % (type(cap).__name__, cap))
        return _finish(out, 'INCONCLUSIVE')
    if sidecar_state in ('bad', 'unreadable'):
        reasons.append('CAPTURE_RC_SIDECAR_UNREADABLE')
        return _finish(out, 'INCONCLUSIVE')
    if sidecar_state == 'ok' and sidecar_value != cap:
        reasons.append('CAPTURE_RC_CONFLICT_json_%d_sidecar_%d' % (cap, sidecar_value))
        return _finish(out, 'INCONCLUSIVE')
    checks['capture_ok'] = cap == 0
    if not checks['capture_ok']:
        reasons.append('CAPTURE_RC_%d' % cap)
        return _finish(out, 'TRIAL_PREREQ_FAIL')

    if strict_state == 'absent':
        reasons.append('D2_D5_STRICT_MISSING')
        return _finish(out, 'TRIAL_READY')
    if strict_state in ('unreadable', 'ambiguous'):
        reasons.append('D2_D5_JSON_%s_%s' % (strict_state.upper(), strict_detail))
        return _finish(out, 'INCONCLUSIVE')
    if strict_bad:
        reasons.append('D2_D5_JSON_NOT_OBJECT')
        return _finish(out, 'INCONCLUSIVE')
    checks['d2_d5'] = bool(strict.get('strict_pass') is True and
                           strict.get('verdict') == 'PASS' and
                           all(strict.get(k) is True for k in ('D2', 'D3', 'D4', 'D5')))
    if not checks['d2_d5']:
        reasons.append('D2_D5_%s' % (strict.get('verdict') or 'NOT_PASS'))
        return _finish(out, 'D2_D5_FAIL')

    ok, dreasons, frames, d6view = validate_d6(rundir, d6, d6_state, d6_detail)
    out['d6'] = d6view
    out['frames'] = frames
    checks['d6'] = ok
    reasons.extend(dreasons)
    return _finish(out, 'PROTOCOL_PASS' if ok else 'WIRE_PASS')


def _finish(out, verdict):
    out['verdict'] = verdict
    out['exit'] = VERDICT_EXIT.get(verdict, 2)
    return out


def read_timeline(rundir):
    """Strictly read the first non-empty timeline artifact.

    lane40's ``load_timeline`` uses a lenient loader, which is precisely the
    surface where duplicate keys and NaN disappear.  The artifact order is
    lane40's: prearm.json, then host-timeline.json.
    """
    for name in ('prearm.json', 'host-timeline.json'):
        path = os.path.join(rundir, name)
        state, obj, detail = load_json_state(path)
        if state == 'absent':
            continue
        if state != 'ok':
            return None, 'TIMING_JSON_%s_%s' % (state.upper(), detail)
        if not isinstance(obj, dict):
            return None, 'TIMING_JSON_NOT_OBJECT_%s' % name
        if not obj:
            continue
        obj['_path'] = path
        return obj, None
    return None, None


def load_timing(rundir):
    """Audit the raw timeline, then reuse the lane40 budget maths unchanged."""
    try:
        sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
        import carplay40_gate as g40  # noqa: local import keeps this module standalone
        timeline, error = read_timeline(rundir)
        if error:
            return {'verdict': 'UNREADABLE', 'error': error}
        if timeline is None:
            return None
        epoch = g40.read_float(os.path.join(rundir, 'boot_epoch.txt'))
        boot = g40.read_float(os.path.join(rundir, 'boot_cmd_start.txt'))
        problems = audit_timeline(timeline, epoch, boot)
        if problems:
            return {'verdict': 'INVALID_INPUT', 'error': '; '.join(problems)}
        return g40.judge_timeline(timeline, epoch, boot)
    except Exception as exc:  # noqa: BLE001 - unknown input is a verdict, not a crash
        return {'verdict': 'UNREADABLE', 'error': '%s: %s' % (type(exc).__name__, exc)}


def load_strict(rundir):
    d = load_json(os.path.join(rundir, 'd2-d5-strict.json'))
    return d if isinstance(d, dict) else None


def _make_frame(payload, seq=0, control=0, ack=0, session=0):
    length = MIN_FRAME + len(payload) + (1 if payload else 0)
    head = struct.pack('>HBBBB', length, control & 0xff, seq & 0xff,
                       ack & 0xff, session & 0xff)
    raw = MARKER + head
    raw += bytes([(-sum(raw)) & 0xff])
    if payload:
        raw += payload + bytes([(-sum(payload)) & 0xff])
    return raw


def selftest():
    import tempfile
    reply = bytes.fromhex(REPLY_HEX)
    frame = _make_frame(b'\x40\x40\x00\x06\x1d\x01', seq=7, control=0x00, ack=99, session=10)
    base = {'prewarm_start_wall': 95.0, 'prewarm_ready_wall': 99.0,
            'seen_wall': 111.2, 'attach_start_wall': 111.25,
            'attach_done_wall': 111.6, 'attach_rc': 0, 't_open_wall': 111.8,
            'setconfig_wall': 111.9, 't_claim0_wall': 112.0, 't_readers_wall': 112.1,
            'armed': True, 'raw_setconfig_rc': 0, 'config_value': 1, 'capture_rc': 0}
    strict = {'D1': True, 'D2': True, 'D3': True, 'D4': True, 'D5': True,
              'verdict': 'PASS', 'strict_pass': True}

    def mk(with_d6=False, prc='0', cap=0, **over):
        d = tempfile.mkdtemp(prefix='cpgv3-')
        open(os.path.join(d, 'reply.bin'), 'wb').write(reply)
        stream = DETECT + (frame if with_d6 else b'')
        open(os.path.join(d, 'ep81.bin'), 'wb').write(stream)
        open(os.path.join(d, 'OUT.bin'), 'wb').write(stream)
        json.dump(dict(base, capture_rc=cap, **over), open(os.path.join(d, 'prearm.json'), 'w'))
        open(os.path.join(d, 'boot_epoch.txt'), 'w').write('110.0')
        open(os.path.join(d, 'boot_cmd_start.txt'), 'w').write('109.0')
        if prc is not None:
            open(os.path.join(d, 'prearm_rc.txt'), 'w').write(prc)
        json.dump(strict, open(os.path.join(d, 'd2-d5-strict.json'), 'w'))
        if with_d6:
            json.dump({'schema': D6_SCHEMA, 'direction': 'device_to_host',
                       'artifact': 'ep81.bin', 'offset': 6,
                       'bytes_hex': frame.hex(),
                       'after_host_reply_sha256': sha256(reply)},
                      open(os.path.join(d, 'd6-device-frame.json'), 'w'))
        return d

    v = judge(mk())
    assert v['verdict'] == 'WIRE_PASS' and v['exit'] == 10, v
    v = judge(mk(prc='5'))
    assert v['verdict'] == 'TRIAL_PREREQ_FAIL', v
    v = judge(mk(cap=1))
    assert v['verdict'] == 'TRIAL_PREREQ_FAIL', v
    v = judge(mk(prc=None))
    assert v['verdict'] == 'INCONCLUSIVE', v
    v = judge(mk(with_d6=True))
    assert v['verdict'] == 'PROTOCOL_PASS' and v['exit'] == 0, v
    v = judge(mk(seen_wall=float('nan')))
    assert v['verdict'] == 'INCONCLUSIVE', v
    v = judge(mk(cap=False))
    assert v['verdict'] == 'INCONCLUSIVE', v
    # A host echo must not become PROTOCOL_PASS.
    echo = mk(with_d6=True)
    open(os.path.join(echo, 'ep81.bin'), 'wb').write(DETECT + reply)
    json.dump({'schema': D6_SCHEMA, 'direction': 'device_to_host',
               'artifact': 'ep81.bin', 'offset': 6,
               'bytes_hex': reply.hex(),
               'after_host_reply_sha256': sha256(reply)},
              open(os.path.join(echo, 'd6-device-frame.json'), 'w'))
    v = judge(echo)
    assert v['verdict'] == 'WIRE_PASS', v
    print('selftest OK: WIRE_PASS / TRIAL_PREREQ_FAIL x2 / INCONCLUSIVE x3 / '
          'PROTOCOL_PASS / echo->WIRE_PASS')


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('rundir', nargs='?')
    ap.add_argument('--json', default=None)
    ap.add_argument('--selftest', action='store_true')
    ap.add_argument('--identity', action='store_true')
    a = ap.parse_args()
    if a.identity:
        with open(os.path.abspath(__file__), 'rb') as f:
            print(json.dumps({'schema': SCHEMA, 'sha256': sha256(f.read()),
                              'verdict_exit': VERDICT_EXIT}, sort_keys=True))
        return 0
    if a.selftest:
        selftest()
        return 0
    if not a.rundir or not os.path.isdir(a.rundir):
        print('usage: cp_gate_contract_v3.py RUNDIR [--json OUT] [--selftest]',
              file=sys.stderr)
        return 12
    out = judge(a.rundir)
    text = json.dumps(out, indent=1)
    print(text)
    if a.json:
        with open(a.json, 'w', encoding='utf-8') as f:
            f.write(text + '\n')
    return int(out['exit'])


if __name__ == '__main__':
    sys.exit(main())