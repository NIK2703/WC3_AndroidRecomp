#!/usr/bin/env python3
"""Summarise the ws2_32 `[net]` trace and compare it with a PC packet capture.

The phone trace prints one line per transferred chunk with two hashes:

    fnv  = FNV-1a over that chunk
    cfnv = FNV-1a over every byte of that direction so far (a running hash)

Only `cfnv` is comparable across implementations: the TCP segmentation of a
WSARecv buffer on the phone and of a libpcap frame on the PC are unrelated, but
the byte stream is not.  The tool therefore reassembles each direction of the
captured TCP connection and compares the running hash *at the same byte
offsets* that the phone reported.

Wire format understood by this tool is the `[net]` / `[net:tail]` subset that
`runtime/hle/win32/ws2_32/ws2_32_debug_dump.h` emits under WC3_DEBUG_NET.

`--ra` reads the third artifact, `[net:stk]`, which carries the guest call
chain sampled at every socket call together with the corpus function table
(`build/corpus-full/wc3_all_funcs.txt`).  It answers the question the byte
trace cannot: which game function decided to end the session.
"""
from __future__ import annotations

import argparse
import bisect
import io
import re
import struct
import sys
from contextlib import redirect_stdout
from pathlib import Path

FNV_OFFSET = 2166136261
FNV_PRIME = 16777619
CHECKPOINT = 8192

# The trace prints one record with several stdio calls, so a concurrent writer
# (the render thread's `[thin-d3d9]` lines) can append its text to a record
# before the record's newline lands.  The patterns therefore match a prefix and
# tolerate a suffix; `torn` records are counted so the loss rate is visible.
TX_RE = re.compile(
    r"^\[net\] (?P<ts>\d+) tx #(?P<seq>\d+) h=(?P<handle>[0-9A-F]{8}) "
    r"len=(?P<len>\d+) cum=(?P<cum>\d+) fnv=(?P<fnv>[0-9A-F]{8}) "
    r"cfnv=(?P<cfnv>[0-9A-F]{8}) id=(?P<id>[0-9A-F]{2})"
    r"(?: (?P<name>[A-Za-z0-9_?]{0,24}))?(?: x=(?P<hex>[0-9A-F]*))?")
RX_RE = re.compile(
    r"^\[net\] (?P<ts>\d+) rx #(?P<seq>\d+) h=(?P<handle>[0-9A-F]{8}) "
    r"len=(?P<len>\d+) cum=(?P<cum>\d+) gap=(?P<gap>\d+) "
    r"fnv=(?P<fnv>[0-9A-F]{8}) cfnv=(?P<cfnv>[0-9A-F]{8}) "
    r"b0=(?P<b0>[0-9A-F]{2})(?: x=(?P<hex>[0-9A-F]*))?")
EV_RE = re.compile(
    r"^\[net\] (?P<ts>\d+) ev h=(?P<handle>[0-9A-F]{8}) (?P<note>[A-Za-z_-]{1,20}) "
    r"a=(?P<a>\d+) b=(?P<b>\d+)")
TAIL_RE = re.compile(r"^\[net:tail\] (?P<body>.*)$")


def fnv_update(state: int, data: bytes) -> int:
    h = state
    for byte in data:
        h ^= byte
        h = (h * FNV_PRIME) & 0xFFFFFFFF
    return h


class Stream:
    """Byte stream with checkpoints so a prefix hash is cheap at any offset."""

    def __init__(self, data: bytearray, gaps: list[tuple[int, int]] | None = None):
        self.data = bytes(data)
        self.gaps = gaps or []
        self.checkpoints = [(0, FNV_OFFSET)]
        state = FNV_OFFSET
        offset = 0
        while offset + CHECKPOINT <= len(self.data):
            state = fnv_update(state, self.data[offset:offset + CHECKPOINT])
            offset += CHECKPOINT
            self.checkpoints.append((offset, state))

    def __len__(self) -> int:
        return len(self.data)

    def state_at(self, offset: int) -> int | None:
        if offset < 0 or offset > len(self.data):
            return None
        base_off, state = self.checkpoints[-1]
        for cand in self.checkpoints:
            if cand[0] <= offset:
                base_off, state = cand
            else:
                break
        if base_off < offset:
            state = fnv_update(state, self.data[base_off:offset])
        return state


class SocketTrace:
    def __init__(self):
        self.tx: list[dict] = []
        self.rx: list[dict] = []
        self.events: list[dict] = []
        self.tails: list[str] = []
        # Frame ids seen in the ring replay (second byte of a 0xF7 frame).  The
        # replay is not counted as traffic, but it is the only place that keeps
        # per-chunk bytes, so the id histogram comes from here.
        self.ring_ids: dict[int, int] = {}
        # Post-mortem byte windows: {"tx"|"rx": {absolute_offset: byte}}.
        self.stream: dict[str, dict[int, int]] = {"tx": {}, "rx": {}}


STREAM_HEAD_RE = re.compile(r"stream (tx|rx) total=(\d+) from=(\d+)")
STREAM_BYTES_RE = re.compile(r"\s*(\d+):([0-9A-F]+)$")
RING_RE = re.compile(r"\d+ (tx|rx|ev) ")


def parse_log(path: Path) -> dict[int, SocketTrace]:
    sockets: dict[int, SocketTrace] = {}
    current_handle = 0
    current_dir: str | None = None
    with path.open("r", encoding="utf-8", errors="replace") as handle:
        for lineno, line in enumerate(handle, start=1):
            line = line.rstrip("\n")
            if not line.startswith("[net]"):
                if not line.startswith("[net:tail]"):
                    continue
            tail = TAIL_RE.match(line)
            if tail:
                body = tail.group("body")
                head = STREAM_HEAD_RE.match(body)
                if head:
                    current_dir = head.group(1)
                    continue
                if current_dir is not None:
                    chunk = STREAM_BYTES_RE.match(body)
                    if chunk:
                        offset = int(chunk.group(1))
                        hex_bytes = chunk.group(2)
                        sock = sockets.setdefault(current_handle, SocketTrace())
                        for i in range(0, len(hex_bytes), 2):
                            sock.stream[current_dir][offset + i // 2] = \
                                int(hex_bytes[i:i + 2], 16)
                        continue
                    current_dir = None
                if RING_RE.match(body) or body.startswith("end "):
                    # The tail reprints the ring; those records already appeared
                    # live and must not be counted twice.  Its bytes are still
                    # the only per-chunk copy, so keep the 0xF7 frame id.
                    ring = RX_RE.match("[net] " + body) or TX_RE.match("[net] " + body)
                    hexs = ring.groupdict().get("hex") if ring else None
                    if hexs and len(hexs) >= 4 and hexs[:2] == "F7":
                        sock = sockets.setdefault(
                            int(ring.group("handle"), 16), SocketTrace())
                        fid = int(hexs[2:4], 16)
                        sock.ring_ids[fid] = sock.ring_ids.get(fid, 0) + 1
                    continue
                found = re.search(r"h=([0-9A-F]{8})", body)
                current_handle = int(found.group(1), 16) if found else 0
                sockets.setdefault(current_handle, SocketTrace()).tails.append(body)
                continue
            for regex, kind in ((TX_RE, "tx"), (RX_RE, "rx"), (EV_RE, "ev")):
                match = regex.match(line)
                if not match:
                    continue
                rec = {k: v for k, v in match.groupdict().items() if v is not None}
                rec["idx"] = lineno
                # A record whose match stops before the end of the line had
                # another thread's text appended to it before the newline.
                rec["torn"] = match.end() < len(line)
                for field in ("ts", "seq", "len", "cum", "gap", "a", "b"):
                    if field in rec:
                        rec[field] = int(rec[field], 10)
                for field in ("fnv", "cfnv", "handle", "id", "b0"):
                    if field in rec:
                        rec[field] = int(rec[field], 16)
                sock = sockets.setdefault(rec["handle"], SocketTrace())
                attr = {"tx": "tx", "rx": "rx", "ev": "events"}[kind]
                getattr(sock, attr).append(rec)
                break
    return sockets


STK_RE = re.compile(
    r"^\[net:stk\] t=(\d+) (\S+) h=([0-9A-F]{8}) a=(\d+) b=(\d+) n=(\d+)"
    r"((?: [0-9A-F]{8})*)(?: esp=([0-9A-F]{8}) ebp=([0-9A-F]{8}))?")
FUNC_RE = re.compile(r"^(0x[0-9A-Fa-f]+) (\d+) (\S+)$")
CORPUS_NAME_RE = re.compile(r"^(?:known|seed)_([0-9A-Fa-f]{8})$")


def load_function_index(path: Path):
    """Read `0xADDR size name` lines into (sorted addrs, entries).

    This table is the only lookup that turns a guest return address into a
    name: the lifted C is generated, so it is indexed offline and never
    searched per sample.  The size column is the length of the entry block,
    not of the function, so it is not used for containment.
    """
    entries: list[tuple[int, int, str]] = []
    try:
        text = path.read_text(encoding="utf-8", errors="replace")
    except OSError as exc:
        raise SystemExit(f"{path}: {exc}") from exc
    for line in text.splitlines():
        match = FUNC_RE.match(line.strip())
        if match:
            entries.append((int(match.group(1), 16), int(match.group(2)),
                            match.group(3)))
    entries.sort()
    return [entry[0] for entry in entries], entries


def corpus_name(name: str) -> str:
    """`known_6F09D000` and `seed_6f09d000` are `L_6F09D000` in the lifted C."""
    match = CORPUS_NAME_RE.match(name)
    return f"L_{match.group(1).upper()}" if match else name


def function_frame(addrs, entries, ra: int):
    """Return (function, rendered frame) for one guest return address.

    The nearest preceding entry is the anchor.  A large offset means the
    address is in a gap the lift never named (or in a block of a function
    whose entry was not reached), and the '?' keeps that visible instead of
    presenting a wrong attribution as fact.
    """
    index = bisect.bisect_right(addrs, ra) - 1
    if index < 0:
        return f"{ra:08X}", f"{ra:08X} <before first function>"
    addr, _size, name = entries[index]
    fn = corpus_name(name)
    offset = ra - addr
    if offset == 0:
        return fn, fn
    mark = "?" if offset > 0x1000 else ""
    return fn, f"{fn}+0x{offset:X}{mark}"


def read_stack_samples(path: Path):
    samples = []
    try:
        text = path.read_text(encoding="utf-8", errors="replace")
    except OSError as exc:
        raise SystemExit(f"{path}: {exc}") from exc
    for line in text.splitlines():
        match = STK_RE.match(line)
        if not match:
            continue
        samples.append((int(match.group(1)), match.group(2),
                        int(match.group(3), 16),
                        [int(v, 16) for v in match.group(7).split()]))
    return samples


def stack_report(log: Path, index: Path, tail: int) -> int:
    """Attribute the guest stack samples to corpus functions.

    The table is ordered by when each function was last seen, so a function
    that only runs before the disconnect sorts to the top: that is the
    difference between a fixed timeout and a game-logic end state.
    """
    addrs, entries = load_function_index(index)
    samples = read_stack_samples(log)
    if not samples:
        print(f"{log}: no [net:stk] samples -- the APK predates the stack "
              "sampler, or the run never opened a LAN socket")
        return 1
    base = samples[0][0]
    end = samples[-1][0]
    span = (end - base) / 1000.0
    print(f"stack samples: {len(samples)} over {span:.1f}s, "
          f"{len(entries)} corpus functions, "
          f"{sum(1 for s in samples if s[1] == 'close')} at close")
    stats: dict[str, list] = {}
    for t_ms, _what, _handle, frames in samples:
        seen: set[str] = set()
        for ra in frames:
            fn, text = function_frame(addrs, entries, ra)
            if fn in seen:
                continue
            seen.add(fn)
            entry = stats.setdefault(fn, [0, t_ms, t_ms, text])
            entry[0] += 1
            entry[1] = min(entry[1], t_ms)
            entry[2] = max(entry[2], t_ms)
    print(f"{'first':>8} {'last':>8} {'count':>6}  function")
    for _fn, (count, first, last, text) in sorted(
            stats.items(), key=lambda kv: (-kv[1][2], -kv[1][0], kv[0])):
        late = "  <- only in the last 5s" if last == end and first > end - 5000 \
            else ""
        print(f"{(first - base) / 1000:>8.1f} {(last - base) / 1000:>8.1f} "
              f"{count:>6}  {text}{late}")
    if tail:
        print()
        for t_ms, what, handle, frames in samples[-tail:]:
            print(f"{(t_ms - base) / 1000:>8.1f}s {what:<8} {handle:08X}")
            for ra in frames:
                print(f"          {ra:08X} {function_frame(addrs, entries, ra)[1]}")
    return 0


def read_pcap(path: Path) -> list[tuple[int, bytes]]:
    """Return [(link_type, frame)] for a classic pcap file."""
    blob = path.read_bytes()
    if len(blob) < 24:
        raise SystemExit(f"{path}: too short for a pcap header")
    magic = blob[:4]
    if magic == b"\xd4\xc3\xb2\xa1":
        endian, nano = "<", False
    elif magic == b"\xa1\xb2\xc3\xd4":
        endian, nano = ">", False
    elif magic == b"\x4d\x3c\xb2\xa1":
        endian, nano = "<", True
    elif magic == b"\xa1\xb2\x3c\x4d":
        endian, nano = ">", True
    else:
        raise SystemExit(f"{path}: not a classic pcap (magic {magic.hex()}); "
                         "export with 'pcap' selected, not pcapng")
    link_type = struct.unpack_from(endian + "I", blob, 20)[0]
    frames = []
    offset = 24
    while offset + 16 <= len(blob):
        _, _, incl, _ = struct.unpack_from(endian + "IIII", blob, offset)
        offset += 16
        if offset + incl > len(blob):
            break
        frames.append((link_type, blob[offset:offset + incl]))
        offset += incl
    return frames


def frame_to_ip(frame: bytes, link_type: int) -> bytes | None:
    if link_type == 1:  # Ethernet
        if len(frame) < 14:
            return None
        ethertype = struct.unpack_from(">H", frame, 12)[0]
        off = 14
        while ethertype in (0x8100, 0x88A8) and len(frame) >= off + 4:
            ethertype = struct.unpack_from(">H", frame, off + 2)[0]
            off += 4
        if ethertype != 0x0800:
            return None
        return frame[off:]
    if link_type == 101 or link_type == 228:  # raw IP
        return frame
    if link_type == 113:  # Linux cooked v1
        if len(frame) < 16:
            return None
        if struct.unpack_from(">H", frame, 14)[0] != 0x0800:
            return None
        return frame[16:]
    return None


def tcp_streams(path: Path, port: int, phone_ip: str | None):
    """Reassemble TCP payloads into {(src, dst): Stream} keyed by endpoint pair.

    Placement uses the TCP sequence number, not capture order: a retransmitted
    segment would otherwise be appended twice and turn a clean capture into a
    bogus "stream diverged" verdict -- the exact false positive this comparison
    must not produce.
    """
    buffers: dict[tuple[tuple[str, int], tuple[str, int]], bytearray] = {}
    placed: dict[tuple[tuple[str, int], tuple[str, int]], bytearray] = {}
    base_seq: dict[tuple[tuple[str, int], tuple[str, int]], int] = {}
    order: list[tuple[tuple[str, int], tuple[str, int]]] = []
    dropped = 0
    for link_type, frame in read_pcap(path):
        ip = frame_to_ip(frame, link_type)
        if ip is None or len(ip) < 20:
            continue
        version = ip[0] >> 4
        if version != 4:
            continue
        ihl = (ip[0] & 0x0F) * 4
        if len(ip) < ihl + 20 or ip[9] != 6:
            continue
        total = struct.unpack_from(">H", ip, 2)[0]
        if total and total < len(ip):
            ip = ip[:total]
        src = ".".join(str(b) for b in ip[12:16])
        dst = ".".join(str(b) for b in ip[16:20])
        sport, dport = struct.unpack_from(">HH", ip, ihl)
        if port not in (sport, dport):
            continue
        if phone_ip and phone_ip not in (src, dst):
            continue
        seq = struct.unpack_from(">I", ip, ihl + 4)[0]
        data_off = (ip[ihl + 12] >> 4) * 4
        payload = ip[ihl + data_off:]
        if not payload:
            continue
        key = ((src, sport), (dst, dport))
        if key not in buffers:
            buffers[key] = bytearray()
            placed[key] = bytearray()
            base_seq[key] = seq
            order.append(key)
        rel = (seq - base_seq[key]) & 0xFFFFFFFF
        if rel >= 0x80000000:
            dropped += 1  # a segment from before the first captured byte
            continue
        end = rel + len(payload)
        if end > len(buffers[key]):
            grow = end - len(buffers[key])
            buffers[key].extend(b"\x00" * grow)
            placed[key].extend(b"\x00" * grow)
        for index, byte in enumerate(payload):
            pos = rel + index
            if not placed[key][pos]:
                buffers[key][pos] = byte
                placed[key][pos] = 1
    if dropped:
        print(f"note: ignored {dropped} segment(s) starting before the capture window")
    streams = {}
    for key in order:
        holes = [i for i, flag in enumerate(placed[key]) if not flag]
        gaps = [(holes[0], holes[-1] + 1)] if holes else []
        streams[key] = Stream(buffers[key], gaps)
    return streams


def phone_direction(key, phone_ip: str) -> str | None:
    if key[0][0] == phone_ip:
        return "tx"
    if key[1][0] == phone_ip:
        return "rx"
    return None


def summary(sockets: dict[int, SocketTrace]) -> None:
    for handle, sock in sorted(sockets.items()):
        tx = sock.tx[-1] if sock.tx else None
        rx = sock.rx[-1] if sock.rx else None
        print(f"handle {handle:08X}")
        if tx:
            print(f"  tx: {tx['cum']:>8} bytes in {len(sock.tx):>5} chunks, "
                  f"last #{tx['seq']} at {tx['ts']} ms")
        else:
            print("  tx: none")
        if rx:
            gaps = [r["gap"] for r in sock.rx[1:]]
            print(f"  rx: {rx['cum']:>8} bytes in {len(sock.rx):>5} chunks, "
                  f"max gap {max(gaps) if gaps else 0} ms, last #{rx['seq']} "
                  f"at {rx['ts']} ms")
        else:
            print("  rx: none")
        for event in sock.events:
            print(f"  ev {event['ts']:>9} ms {event['note']:<10} "
                  f"a={event['a']} b={event['b']}")
        for tail in sock.tails:
            print(f"  tail {tail}")
    if not sockets:
        print("no [net] records; was the build made with NET in config/debug_tags.txt?")


def digest(sockets: dict[int, SocketTrace]) -> dict[str, tuple[int, int, int]]:
    """Per direction: (handle, bytes, whole-stream hash) of the busiest socket.

    Two runs of the same save should produce the same command stream; if their
    final hashes differ, the difference is timing- or input-dependent, and a
    comparison against the PC capture is the only way to tell which side moved.
    """
    out: dict[str, tuple[int, int, int]] = {}
    for direction in ("tx", "rx"):
        best: tuple[int, int, int] | None = None
        for handle, sock in sockets.items():
            recs = getattr(sock, direction)
            if not recs:
                continue
            candidate = (handle, recs[-1]["cum"], recs[-1]["cfnv"])
            if best is None or candidate[1] > best[1]:
                best = candidate
        if best:
            out[direction] = best
    return out


def compare_runs(left: Path, right: Path) -> int:
    first = digest(parse_log(left))
    second = digest(parse_log(right))
    if not first and not second:
        print("both logs are empty")
        return 1
    same = 0
    total = 0
    for direction in ("tx", "rx"):
        a, b = first.get(direction), second.get(direction)
        if not a and not b:
            continue  # a direction with traffic in neither run is not a verdict
        total += 1
        if not a or not b:
            print(f"  {direction}: only one side has traffic "
                  f"({'present' if a else 'missing'} / {'present' if b else 'missing'})")
            continue
        verdict = "identical" if a[1:] == b[1:] else "DIFFERENT"
        print(f"  {direction}: {verdict} "
              f"(bytes {a[1]} vs {b[1]}, cfnv {a[2]:08X} vs {b[2]:08X})")
        if a[1:] == b[1:]:
            same += 1
    print(f"identical directions: {same}/{total}")
    return 0 if same == total else 2


def check(sockets: dict[int, SocketTrace]) -> int:
    """Validate that a log is usable before any reasoning is done on it.

    Two silent failures already happened once each: the tag was not compiled in
    at all, and the ring replay was counted as live traffic.  Both produce a
    plausible-looking log, so the check has to be mechanical.
    """
    problems: list[str] = []
    notes: list[str] = []
    records = 0
    for handle, sock in sorted(sockets.items()):
        # A recycled handle restarts its counters; the "socket"/"accept" notes
        # mark where.  Line order is used, not timestamps: several notes can
        # share a millisecond, and then only the file order is meaningful.
        resets = sorted(event["idx"] for event in sock.events
                        if event["note"] in ("socket", "accept"))
        for direction in ("tx", "rx"):
            recs = getattr(sock, direction)
            records += len(recs)
            seen: set[int] = set()
            previous_cum = 0
            next_reset = 0
            for rec in recs:
                while next_reset < len(resets) and resets[next_reset] < rec["idx"]:
                    seen.clear()
                    previous_cum = 0
                    next_reset += 1
                if rec["seq"] in seen:
                    problems.append(
                        f"h={handle:08X} {direction}: duplicate seq #{rec['seq']} "
                        "-- the ring replay was counted as live traffic")
                    break
                seen.add(rec["seq"])
                if rec["cum"] != previous_cum + rec["len"]:
                    problems.append(
                        f"h={handle:08X} {direction}: cum={rec['cum']} after "
                        f"{previous_cum} but len={rec['len']}")
                    break
                previous_cum = rec["cum"]
            torn = sum(1 for rec in recs if rec.get("torn"))
            if torn:
                notes.append(f"h={handle:08X} {direction}: {torn} of {len(recs)} "
                             "records torn by a concurrent writer; recovered")
            if recs and recs[0]["seq"] != 1:
                notes.append(f"h={handle:08X} {direction}: first seq is "
                             f"#{recs[0]['seq']}, the log starts mid-session")
        if (sock.tx or sock.rx) and not sock.tails:
            notes.append(f"h={handle:08X}: traffic but no [net:tail] snapshot "
                         "-- no terminal event was captured")
        for tail in sock.tails:
            reason = tail.split("reason=")[1].split()[0] if "reason=" in tail else "?"
            notes.append(f"h={handle:08X}: terminal event '{reason}'")

    # WC3 gameplay frames all start with 0xF7 and carry their own id in the
    # *second* byte, so the first byte alone says nothing.  The ring keeps the
    # first 16 bytes of each chunk, which is where the real id is read from.
    first_bytes: dict[int, int] = {}
    frame_ids: dict[int, int] = {}
    for sock in sockets.values():
        for rec in sock.tx:
            first_bytes[rec["id"]] = first_bytes.get(rec["id"], 0) + 1
        for fid, count in sock.ring_ids.items():
            frame_ids[fid] = frame_ids.get(fid, 0) + count
    if first_bytes:
        shown = ", ".join(f"{b:02X}x{n}" for b, n in
                          sorted(first_bytes.items(), key=lambda kv: (-kv[1], kv[0]))[:8])
        notes.append(f"tx first bytes: {shown}")
        if 0xF7 not in first_bytes:
            notes.append("no 0xF7 frames: this log has no WC3 game-protocol traffic")
    if frame_ids:
        shown = ", ".join(f"{i:02X}x{n}" for i, n in
                          sorted(frame_ids.items(), key=lambda kv: (-kv[1], kv[0]))[:10])
        notes.append(f"frame ids (second byte of 0xF7 frames): {shown}")

    print(f"[check] records={records} sockets={len(sockets)}")
    if records == 0:
        problems.append("no [net] records at all: the binary was built without "
                        "NET in config/debug_tags.txt, or the log is from a "
                        "release build")
    for line in notes:
        print(f"[check] note: {line}")
    for line in problems:
        print(f"[check] FAIL: {line}")
    if problems:
        return 1
    if not notes:
        print("[check] no terminal event and no traffic: nothing to analyse")
        return 1
    print("[check] log is usable")
    return 0


def show_chunk(window: dict[int, int], start: int, end: int) -> None:
    """Print the phone's own bytes for the chunk that diverged.

    The tail dump keeps the last 512 bytes of each direction, so a divergence
    inside that window can be read without a second reproduction.
    """
    if not window:
        return
    have = [(i, window[i]) for i in range(start, end) if i in window]
    if not have:
        print("    (phone byte window does not cover this chunk; only the "
              "last 512 bytes of each direction are dumped)")
        return
    text = "".join(f"{byte:02X}" for _, byte in have)
    print(f"    phone bytes @{have[0][0]}: {text}")


def compare(sock: SocketTrace, streams, phone_ip: str) -> int:
    """Return the number of directions whose running hash matched to the end."""
    ok = 0
    for direction in ("tx", "rx"):
        records = getattr(sock, direction)
        if not records:
            print(f"  {direction}: no records")
            continue
        candidates = [k for k in streams if phone_direction(k, phone_ip) == direction]
        if not candidates:
            print(f"  {direction}: no captured direction for {phone_ip}")
            continue
        # A LAN session has one game connection; if several match, take the one
        # that carries the most bytes.
        candidates.sort(key=lambda k: len(streams[k]), reverse=True)
        key = candidates[0]
        stream = streams[key]
        peer = key[1] if direction == "tx" else key[0]
        arrow = "phone ->" if direction == "tx" else "phone <-"
        print(f"  {direction}: {arrow} {peer[0]}:{peer[1]}, "
              f"captured {len(stream)} bytes, log last cum={records[-1]['cum']}")
        limit = len(stream)
        if stream.gaps:
            start, end = stream.gaps[0]
            print(f"    capture has a hole at bytes {start}..{end - 1}; "
                  f"comparison stops at {start}")
            limit = start
        if limit < records[-1]["cum"]:
            print(f"    capture is shorter than the log; compare up to {limit}")
        diverged = False
        checked = 0
        for rec in records:
            if rec["cum"] > limit:
                break
            checked += 1
            captured = stream.state_at(rec["cum"])
            if captured != rec["cfnv"]:
                print(f"    DIVERGENCE at byte {rec['cum']} "
                      f"(phone t={rec['ts']} ms, chunk #{rec['seq']}, "
                      f"len={rec['len']}): phone cfnv={rec['cfnv']:08X} "
                      f"capture cfnv={captured:08X}")
                show_chunk(sock.stream.get(direction, {}),
                           rec["cum"] - rec["len"], rec["cum"])
                diverged = True
                break
        if not diverged:
            reach = min(records[-1]["cum"], limit)
            complete = reach == records[-1]["cum"]
            print(f"    identical up to byte {reach} "
                  f"({checked}/{len(records)} chunks checked"
                  f"{'' if complete else ', PARTIAL'})")
            if complete:
                ok += 1
    return ok


def selftest(tmp: Path) -> int:
    """Build a pcap and a matching log, then prove the comparator works."""
    tmp.mkdir(parents=True, exist_ok=True)
    tx_stream = bytes(range(256)) * 40            # 10240 bytes, phone -> PC
    rx_stream = bytes(reversed(range(256))) * 30  # 7680 bytes, PC -> phone
    phone, pc = "192.168.1.10", "192.168.1.20"
    port = 6112

    def frame(src, dst, sport, dport, seq, payload, ack=1):
        ip = bytearray(20)
        ip[0] = 0x45
        struct.pack_into(">H", ip, 2, 20 + 20 + len(payload))
        ip[8] = 64
        ip[9] = 6
        ip[12:16] = bytes(int(x) for x in src.split("."))
        ip[16:20] = bytes(int(x) for x in dst.split("."))
        tcp = bytearray(20)
        struct.pack_into(">HHIIBBHHH", tcp, 0, sport, dport, seq, ack, 5 << 4, 0x18, 8192, 0, 0)
        return b"\x00" * 12 + b"\x08\x00" + bytes(ip) + bytes(tcp) + payload

    def pcap_frames(tx: bytes, rx: bytes):
        frames = []
        # Deliberately segment at 7 and 11 bytes: nothing like the phone's
        # 100/333-byte chunking, so only a stream-level hash can match.
        for off in range(0, len(tx), 7):
            frames.append(frame(phone, pc, port, port, 1 + off, tx[off:off + 7]))
        for off in range(0, len(rx), 11):
            frames.append(frame(pc, phone, port, port, 5000 + off, rx[off:off + 11]))
        return frames

    def write_pcap(name: str, frames) -> Path:
        path = tmp / name
        with path.open("wb") as out:
            out.write(struct.pack("<IHHiIII", 0xA1B2C3D4, 2, 4, 0, 0, 65535, 1))
            for idx, blob in enumerate(frames):
                out.write(struct.pack("<IIII", 0, idx, len(blob), len(blob)))
                out.write(blob)
        return path

    log = tmp / "selftest.log"
    lines = []
    state = FNV_OFFSET
    for index, off in enumerate(range(0, len(tx_stream), 100), start=1):
        chunk = tx_stream[off:off + 100]
        state = fnv_update(state, chunk)
        lines.append(f"[net] {index} tx #{index} h=00000003 len={len(chunk)} "
                     f"cum={off + len(chunk)} fnv={fnv_update(FNV_OFFSET, chunk):08X} "
                     f"cfnv={state:08X} id={chunk[0]:02X} TurnData0")
    state = FNV_OFFSET
    for index, off in enumerate(range(0, len(rx_stream), 333), start=1):
        chunk = rx_stream[off:off + 333]
        state = fnv_update(state, chunk)
        lines.append(f"[net] {index} rx #{index} h=00000003 len={len(chunk)} "
                     f"cum={off + len(chunk)} gap=0 "
                     f"fnv={fnv_update(FNV_OFFSET, chunk):08X} "
                     f"cfnv={state:08X} b0={chunk[0]:02X}")
    lines.append("[net:tail] reason=selftest h=00000003 rx=7680/24 tx=10240/103 "
                 "first=1 now=2 maxgap=0 cfnv=0/0 err=0 ring=127")
    # The post-mortem stream window that a real dump carries: last 512 bytes.
    window_from = len(tx_stream) - 512
    lines.append(f"[net:tail] stream tx total={len(tx_stream)} from={window_from}")
    for off in range(0, 512, 32):
        start = window_from + off
        lines.append(f"[net:tail]  {start:8d}:" +
                     "".join(f"{byte:02X}" for byte in tx_stream[start:start + 32]))
    lines.append("[net:tail] end selftest")
    log.write_text("\n".join(lines) + "\n", encoding="utf-8")
    sockets = parse_log(log)
    sock = sockets[3]
    if len(sock.tx) != 103 or len(sock.rx) != 24 or sock.tx[-1]["cum"] != 10240:
        print(f"selftest FAILED: log parse produced {len(sock.tx)} tx / "
              f"{len(sock.rx)} rx records")
        return 1
    if len(sock.stream["tx"]) != 512 or sock.stream["tx"][window_from] != tx_stream[window_from]:
        print("selftest FAILED: stream window was not parsed")
        return 1

    # The check must reject the two failure modes that already happened once:
    # a log with no records at all, and the ring replay counted as live.
    out = io.StringIO()
    with redirect_stdout(out):
        empty_status = check({})
    if empty_status == 0 or "no [net] records" not in out.getvalue():
        print("selftest FAILED: an empty log was accepted")
        return 1
    doubled = tmp / "doubled.log"
    doubled.write_text("\n".join(lines + [lines[0]]) + "\n", encoding="utf-8")
    out = io.StringIO()
    with redirect_stdout(out):
        doubled_status = check(parse_log(doubled))
    if doubled_status == 0 or "duplicate seq" not in out.getvalue():
        print("selftest FAILED: duplicated records were accepted\n" + out.getvalue())
        return 1

    # A concurrent writer appends its text to a record before the newline lands
    # (measured: 5 of 339 rx records in the first LAN repro).  The record must
    # be recovered, flagged, and reported instead of breaking the cum chain.
    torn = tmp / "torn.log"
    torn_lines = list(lines)
    idx = next(i for i, line in enumerate(torn_lines) if " tx #5 " in line)
    torn_lines[idx] += "[thin-d3d9] lock kind=2 sub=0"
    torn_lines.insert(idx, "[net:slot] evict h=00000003 bytes=1/2 calls=3/4")
    torn.write_text("\n".join(torn_lines) + "\n", encoding="utf-8")
    sockets = parse_log(torn)
    if len(sockets[3].tx) != 103 or not sockets[3].tx[4].get("torn"):
        print(f"selftest FAILED: torn record not recovered "
              f"({len(sockets[3].tx)} tx records)")
        return 1
    out = io.StringIO()
    with redirect_stdout(out):
        torn_status = check(sockets)
    if torn_status != 0 or "torn" not in out.getvalue():
        print("selftest FAILED: --check did not report the torn record\n"
              + out.getvalue())
        return 1
    print("selftest: torn record recovered and reported")

    clean = write_pcap("clean.pcap", pcap_frames(tx_stream, rx_stream))
    streams = tcp_streams(clean, port, phone)
    sizes = sorted(len(s) for s in streams.values())
    if sizes != sorted([len(tx_stream), len(rx_stream)]):
        print(f"selftest FAILED: reassembly sizes {sizes}")
        return 1
    if compare(sock, streams, phone) != 2:
        print("selftest FAILED: clean capture should match in both directions")
        return 1

    # The point of sequence-based placement: duplicate and reorder segments the
    # way a busy LAN capture does, and the verdict must not change.
    frames = pcap_frames(tx_stream, rx_stream)
    noisy = frames + [frames[7], frames[3], frames[-5], frames[19], frames[7]]
    noisy[5], noisy[6] = noisy[6], noisy[5]
    retrans = write_pcap("retrans.pcap", noisy)
    streams = tcp_streams(retrans, port, phone)
    if compare(sock, streams, phone) != 2:
        print("selftest FAILED: retransmission changed the verdict")
        return 1
    print("selftest: retransmitted and reordered segments still match")

    # A real divergence must still be caught, at the right byte offset, and the
    # phone's own bytes there must be printed from the post-mortem window.
    bad = tx_stream[:10000] + b"\xAA" + tx_stream[10001:]
    corrupted = write_pcap("corrupt.pcap", pcap_frames(bad, rx_stream))
    streams = tcp_streams(corrupted, port, phone)
    first = next(k for k in streams if k[0][0] == phone)
    if streams[first].state_at(10000) != fnv_update(FNV_OFFSET, tx_stream[:10000]):
        print("selftest FAILED: prefix hash disagrees with a straight hash")
        return 1
    got = streams[first].state_at(10001)
    if got == fnv_update(FNV_OFFSET, tx_stream[:10001]):
        print("selftest FAILED: corrupted capture produced the clean hash")
        return 1
    out = io.StringIO()
    with redirect_stdout(out):
        verdict = compare(sock, streams, phone)
    text = out.getvalue()
    if verdict != 1:
        print("selftest FAILED: corruption should fail exactly one direction")
        return 1
    if "phone bytes @10000" not in text:
        print("selftest FAILED: diverged chunk was not printed from the "
              "post-mortem window\n" + text)
        return 1
    print(f"selftest: corrupted capture diverges at byte 10000 (cfnv {got:08X}), "
          "phone bytes printed from the tail window")

    # The story parser is the only consumer of the layer 0/1/2 record formats,
    # so pin one line of every kind.  Without this, a format drift in the C
    # emitter is discovered by a human squinting at a 12 MB log after a lost
    # repro, which is exactly how the previous attempt was wasted.
    funcs = tmp / "funcs.txt"
    funcs.write_text("0x6F09D000 64 known_6f09d000\n"
                     "0x6F0A22C0 64 known_6f0a22c0\n", encoding="utf-8")
    story_log = tmp / "story.log"
    story_log.write_text(
        "[asset] t=100 open h=00000001 \"7j.w3z\"\n"
        "[asset] t=1200 progress h=00000001 \"7j.w3z\" bytes=4096 reads=1 "
        "req=4096 off=4096 eof=0\n"
        "[thr] t=150 + gid=4096 start=6F001000 arg=0 h=00000005 "
        "stk=7D000000-7D100000 tid=1234\n"
        "[net:frame] t=37082197 dir=tx h=0B000C0C id=0E len=14 of=0 "
        "x=F70E0E0001020304\n"
        "[net:objchg] t=37082190 h=0B000C0C during=recv obj=12345000 "
        "+38:00000000>00000001 n=1\n"
        "[net:call] t=37082195 target=6F09D000 from=6F0A22C0 ra=6F0A22C0 "
        "depth=7 chain=6F0A22C0 6F09D000\n"
        "[net:call] t=37082196 target=6F09CE90 from=00000000 ra=00000000 "
        "depth=7 via=6F09D730 f=1 chain=6F0A22C0 6F09D000\n"
        "[net:watch] t=37082190 va=6F99875D via=6F99872F ra=00000000 "
        "depth=8 tail=1 tid=4321 flag=0 eax=00000000 ebx=00000000 "
        "ecx=6FCFCA00 edx=00000000 esi=00000000 edi=00000000 "
        "ebp=6FCFA100 esp=6FCFA0E0 fr0=6FCFA100>6F9986EF* stk=6F998771*\n"
        "[net:flag] t=37082191 va=6F090780 via=6F99875D ra=00000000 "
        "depth=9 tail=1 tid=4321 flag=1\n"
        "[net:calls] h=0B000C0C ws2 total=900 kept=512 shown=64 "
        "guest_total=77\n"
        "[net:calls] guest 6F09D000:5 6F0A22C0:2\n"
        "[net:ws2] t=37082319 h=0B000C0C call=closesocket res=0 a0=0 a1=0\n"
        "[net:arm] t=37082100 ra=6F99A0EB obj=12345000 to=2000 key=0B000C0C "
        "f54=00000000 f3c=12340088 f50=12345678 esi=12345000 ebx=00000000 "
        "edi=00000000 e4=00000005 d8=00000005 d0=00000000 dc=00000000 "
        "e8=00000001 ec=00000000 pre t=37082099 ra=6F99A0D1 ecx=0B000C0C "
        "edx=12345000 e4=00000005 d8=00000005 d0=00000000\n"
        "[net:flush] t=37082110 seq=1 caller=6F99DC72 trig=0 tkey=00000000 "
        "have=1 count=2 "
        "mgr=12345600 d8=FFFFFFFF d0=00000002 edx=00000007 "
        "i=0 k=00000000 n=12345000 k2=00000001 c=12340088 a=00000000 arm=0 "
        "i=1 k=00000001 n=12345400 k2=00000002 c=12340088 a=00000000 arm=1\n"
        "[net:route] t=37082120 site=2 ra=6F99B996 ctx=12345600 ebx=12345000 "
        "esi=12345000 head=12345000 dl=07 e80=00000001 eb4=00000001 "
        "e54=00000000 s80=00000000 sb4=00000001 s54=00000000\n"
        "[net:end] t=37082319 h=0B000C0C cause=close since_rx=4 since_tx=20 "
        "tx=432/344 rx=2064/343 maxgap=234 obj=12345000 objchg=1 err=0\n"
        "[net:frames] h=0B000C0C tx=0C:344,0E:1 rx=27:343\n"
        "[thr] t=37082330 - gid=4096 code=0\n",
        encoding="utf-8")
    out = io.StringIO()
    with redirect_stdout(out):
        story_status = story(story_log, funcs, 2000, 40)
    text = out.getvalue()
    for needle in ("cause=close", "tx 432 B / 344 calls", "27×343",
                   "L_6F09D000 from=L_6F0A22C0", "during=recv",
                   "res=0 a0=0 a1=0", '"7j.w3z"', "gid=4096",
                   "[watch] t=37082190 va=6F99875D", "RAISES the network-down",
                   "[flag] t=37082191 va=6F090780",
                   "[node+0x54] armed", "pre-arm t=37082099",
                   "flush of 2 pending node(s), trigger entry 0",
                   "caller=6F99DC72",
                   "the flush arms this node",
                   "route site=2 (arm 6F99C48D)"):
        if story_status != 0 or needle not in text:
            print(f"selftest FAILED: --story lost {needle!r}\n" + text)
            return 1
    print("selftest: story parser reads every layer 0/1/2 record")
    if check_flush_arm(story_log) != 0:
        print("selftest FAILED: flush arm model rejected a consistent record")
        return 1
    bad_log = tmp / "bad_arm.log"
    bad_log.write_text(
        story_log.read_text(encoding="utf-8").replace(
            "a=00000000 arm=1", "a=00000000 arm=0"),
        encoding="utf-8")
    out = io.StringIO()
    with redirect_stdout(out):
        bad_status = check_flush_arm(bad_log)
    if bad_status == 0 or "arm model mismatch" not in out.getvalue():
        print("selftest FAILED: flush arm model accepted a wrong arm\n"
              + out.getvalue())
        return 1
    print("selftest: flush arm model accepts k != tkey and rejects a wrong arm")
    print("selftest OK")
    return 0


# ---- session story (layer 0/1/2 records) --------------------------------

STORY_END_RE = re.compile(
    r"^\[net:end\] t=(\d+) h=([0-9A-F]{8}) cause=(\S+)")
STORY_FRAMES_RE = re.compile(r"^\[net:frames\] h=([0-9A-F]{8})(.*)$")
STORY_FRAME_RE = re.compile(
    r"^\[net:frame\] t=(\d+) dir=(tx|rx) h=([0-9A-F]{8}) id=([0-9A-F]{2}) "
    r"len=(\d+)(?: of=(\d+))?(?: x=([0-9A-F]*))?")
STORY_WS2_RE = re.compile(
    r"^\[net:ws2\] t=(\d+) h=([0-9A-F]{8}) call=(\S+)(.*)$")
STORY_OBJCHG_RE = re.compile(
    r"^\[net:objchg\] t=(\d+) h=([0-9A-F]{8}) during=(\S+) obj=([0-9A-F]{8})"
    r"(.*)$")
STORY_CALL_RE = re.compile(
    r"^\[net:call\] t=(\d+) target=([0-9A-F]{8}) from=([0-9A-F]{8}) "
    r"ra=([0-9A-F]{8}) depth=(\d+)(?: via=([0-9A-F]{8}))?(?: f=(\d))? "
    r"chain=(.*)$")
# Layer 3 (plan §11): the dispatcher names the net-ladder entry that raised
# [game+0xCFC9FC] and the boundary that first observed the new value.
STORY_WATCH_RE = re.compile(
    r"^\[net:(watch|flag)\] t=(\d+) va=([0-9A-F]{8}) via=([0-9A-F]{8}) "
    r"ra=([0-9A-F]{8}) depth=(\d+) tail=(\d) tid=(\d+) flag=(\d)")
STORY_LADDER = {
    0x6F9985D1: "service/factory entry",
    0x6F998621: "after successful object lookup",
    0x6F9986EF: "reinit branch",
    0x6F99872F: "lookup failed, no lock held",
    0x6F99875D: "RAISES the network-down flag",
    0x6F99884C: "clears the network-down flag",
}
STORY_CALLS_RE = re.compile(r"^\[net:calls\] h=([0-9A-F]{8})(.*)$")
STORY_GUEST_RE = re.compile(r"^\[net:calls\] guest((?: [0-9A-F]{8}:\d+)*)")
STORY_ASSET_RE = re.compile(r"^\[asset\] t=(\d+) (open|progress|close|map) (.*)$")
STORY_THR_RE = re.compile(r"^\[thr\] t=(\d+) ([+-]) (.*)$")
STORY_KV_RE = re.compile(r"([a-z_][a-z0-9_]*)=(-?\d+(?:/\d+)?)")
STORY_NET_TS_RE = re.compile(r"^\[net\] (\d+) ")
# Plan §12 drop forensics.  The generic key=value scan only accepts numbers, so
# the drop records get their own: they carry hex object addresses and a verdict
# token, and `seq=2>3` style transitions.
STORY_DROP_KV_RE = re.compile(r"([a-z_][a-z0-9_]*)=(\S+)")
STORY_DROP_C_RE = re.compile(r"^\[net:drop\] (c(?:-at-end)?) t=(\d+) (.*)$")
STORY_DROP_Z1_RE = re.compile(r"^\[net:drop\] t=(\d+) z1-hook-cleared (.*)$")
STORY_DROP_RING_RE = re.compile(r"^\[net:drop\] ring lost (\d+) records")
STORY_DROP_REC_RE = re.compile(
    r"^\[net:(bind|dec|sink|sink-first|sinkfirst|state|teardown|closesock|"
    r"arm|arm-first|rm|flush|hook|enq|pend|order|route|a170|exq|s27)\] "
    r"t=(\d+) (.*)$")
# Plan §12.16: the 0x27 router's exits, one name per probed site.
STORY_ROUTE_SITE = {
    "1": "enter 6F99C445",
    "2": "arm 6F99C48D",
    "3": "ret1 6F99C4BB",
    "4": "ret2 6F99C4C0",
    "5": "skip 6F99C4B4",
}
# Plan §12.13.4/§12.17: the flush array, `{key,node}` per entry, resolved at
# print time.  key is the entry index after pass 2.  The arm branch at
# 6F99A0D1 compares the *current* entry's key (`[ebp-0x1e4]`, rewritten by
# 6F999E6C every iteration) with the trigger entry's key (`tkey`), so the model
# is exactly `arm = have && k != tkey`; `-1` means the trigger key was not
# captured.  The printed `arm` is re-derived from the same k/tkey below.
STORY_FLUSH_ENTRY_RE = re.compile(
    r"i=(\d+) k=([0-9A-F]{8}) n=([0-9A-F]{8}) k2=([0-9A-F]{8}) "
    r"c=([0-9A-F]{8}) a=([0-9A-F]{8}) arm=(-?\d)")


def flush_arm_model(have: bool, key: int, tkey: int) -> int:
    """T0 model of the flush arm branch (6F99A0D1..DD)."""
    if not have:
        return -1
    return 1 if key != tkey else 0


def check_flush_arm(path: Path) -> int:
    """Validate every printed `[net:flush] arm` against the T0 model."""
    problems = 0
    entries = 0
    with path.open("r", encoding="utf-8", errors="replace") as fh:
        for line in fh:
            if "[net:flush]" not in line:
                continue
            kv = dict(STORY_KV_RE.findall(line))
            try:
                tkey = int(kv.get("tkey", ""), 16)
            except ValueError:
                continue
            have = kv.get("have") == "1"
            for i, key, _node, _k2, _conn, _f54, arm in \
                    STORY_FLUSH_ENTRY_RE.findall(line):
                expected = flush_arm_model(have, int(key, 16), tkey)
                if int(arm) != expected:
                    problems += 1
                    print(
                        f"[net:flush] arm model mismatch: t={kv.get('t', '?')} "
                        f"i={i} key={key} tkey={kv.get('tkey', '?')} "
                        f"have={kv.get('have', '?')} printed arm={arm} "
                        f"expected={expected}")
                entries += 1
    if problems:
        return 1
    if entries:
        print(f"flush arm model: {entries} entries match "
              "arm = have && (k != tkey)")
    return 0


def _drop_record(line: str) -> tuple[str, str, str] | None:
    """One `[net:...]` drop-forensics line -> (kind, timestamp, payload)."""
    m = STORY_DROP_RING_RE.match(line)
    if m:
        return ("ring", "0", m.group(1))
    m = STORY_DROP_C_RE.match(line)
    if m:
        kind = "drop" if m.group(1) == "c" else "drop-at-end"
        return (kind, m.group(2), m.group(3))
    m = STORY_DROP_Z1_RE.match(line)
    if m:
        return ("z1", m.group(1), m.group(2))
    m = STORY_DROP_REC_RE.match(line)
    if m:
        return (m.group(1), m.group(2), m.group(3))
    return None


def _drop_chain(text: str, name) -> str:
    """`chain=6F0A2300,6F09D762` -> `name <- name`, with the entry that took
    the decision first."""
    parts = [p for p in text.split(",") if len(p) == 8]
    if not parts:
        return "-"
    return " <- ".join(name(int(p, 16)) for p in parts)


def _frame_hist(text: str) -> str:
    """`0C:344,27:343` -> `27×343 0C×344`, busiest first."""
    items = []
    for part in text.split(","):
        if ":" not in part:
            continue
        fid, count = part.split(":", 1)
        items.append((int(count, 10), fid))
    items.sort(reverse=True)
    return " ".join(f"{fid}×{count}" for count, fid in items) or "-"


def story(path: Path, index: Path | None, window_ms: int, tail: int) -> int:
    """Print the session story: verdict, load timeline, decision window.

    The four artifacts answer different questions and only together do they
    name a cause: `[net:end]` says how the session ended, the `[asset]`/`[thr]`
    timeline says whether the game was loading or playing, `[net:objchg]` dates
    the internal state change, and `[net:call]` names the guest function that
    made the decision.  Printing them in one pass avoids re-reading a 12 MB log
    with four different grep scripts, which is how the previous run was lost.
    """
    addrs = entries = None
    if index and index.exists():
        addrs, entries = load_function_index(index)

    def name(va: int) -> str:
        if entries is None:
            return f"{va:08X}"
        return function_frame(addrs, entries, va)[1]

    def short(va: int) -> str:
        if entries is None:
            return f"{va:08X}"
        return function_frame(addrs, entries, va)[0]

    ends: list[re.Match] = []
    frame_sum: list[re.Match] = []
    asset: list[re.Match] = []
    thr: list[re.Match] = []
    objchg: list[re.Match] = []
    calls: list[re.Match] = []
    ws2: list[re.Match] = []
    calls_hdr: list[re.Match] = []
    guest_top: list[re.Match] = []
    frames: list[re.Match] = []
    watch: list[re.Match] = []
    drop: list[tuple[str, str, str]] = []
    last_ts = 0

    with path.open("r", encoding="utf-8", errors="replace") as handle:
        for line in handle:
            line = line.rstrip("\n")
            if line.startswith("[net:end]"):
                m = STORY_END_RE.match(line)
                if m:
                    ends.append(m)
            elif line.startswith("[net:frames]"):
                m = STORY_FRAMES_RE.match(line)
                if m:
                    frame_sum.append(m)
                    last_ts = max(last_ts, 0)
            elif line.startswith("[net:frame]"):
                m = STORY_FRAME_RE.match(line)
                if m:
                    frames.append(m)
                    last_ts = max(last_ts, int(m.group(1)))
            elif line.startswith("[net:ws2]"):
                m = STORY_WS2_RE.match(line)
                if m:
                    ws2.append(m)
                    last_ts = max(last_ts, int(m.group(1)))
            elif line.startswith("[net:objchg]"):
                m = STORY_OBJCHG_RE.match(line)
                if m:
                    objchg.append(m)
                    last_ts = max(last_ts, int(m.group(1)))
            elif line.startswith("[net:calls] guest"):
                m = STORY_GUEST_RE.match(line)
                if m:
                    guest_top.append(m)
            elif line.startswith("[net:calls]"):
                m = STORY_CALLS_RE.match(line)
                if m:
                    calls_hdr.append(m)
            elif line.startswith("[net:call]"):
                m = STORY_CALL_RE.match(line)
                if m:
                    calls.append(m)
                    last_ts = max(last_ts, int(m.group(1)))
            elif line.startswith("[net:watch]") or line.startswith("[net:flag]"):
                m = STORY_WATCH_RE.match(line)
                if m:
                    watch.append(m)
                    last_ts = max(last_ts, int(m.group(2)))
            elif line.startswith("[asset]"):
                m = STORY_ASSET_RE.match(line)
                if m:
                    asset.append(m)
                    last_ts = max(last_ts, int(m.group(1)))
            elif line.startswith("[thr]"):
                m = STORY_THR_RE.match(line)
                if m:
                    thr.append(m)
                    last_ts = max(last_ts, int(m.group(1)))
            elif line.startswith(("[net:drop]", "[net:dec]", "[net:sink]",
                                  "[net:state]", "[net:bind]",
                                  "[net:teardown]", "[net:closesock]",
                                  "[net:arm]", "[net:arm-first]",
                                  "[net:rm]", "[net:flush]",
                                  "[net:hook]", "[net:enq]",
                                  "[net:pend]", "[net:order]", "[net:route]")):
                d = _drop_record(line)
                if d:
                    drop.append(d)
                    last_ts = max(last_ts, int(d[1]))
            elif line.startswith("[net]"):
                # A log from before layer 1 still has the byte trace; its last
                # record is the honest end of the session for window purposes.
                m = STORY_NET_TS_RE.match(line)
                if m:
                    last_ts = max(last_ts, int(m.group(1)))

    print(f"== verdict ==   ({path})")
    if not ends:
        print("  no [net:end]: the session never reached a terminal event")
        end_ts = last_ts
        print(f"  window anchored at last trace activity t={end_ts}")
    else:
        end_ts = int(ends[0].group(1))
        if len(ends) > 1:
            print(f"  {len(ends)} verdicts; the first decided the session")
        for m in ends:
            kv = dict(STORY_KV_RE.findall(m.string))
            tx, tx_calls = kv.get("tx", "0/0").split("/")
            rx, rx_calls = kv.get("rx", "0/0").split("/")
            print(f"  t={m.group(1)} h={m.group(2)} cause={m.group(3)} "
                  f"since_rx={kv.get('since_rx', '?')} ms "
                  f"since_tx={kv.get('since_tx', '?')} ms")
            print(f"  tx {tx} B / {tx_calls} calls, rx {rx} B / {rx_calls} "
                  f"calls, max gap {kv.get('maxgap', '?')} ms")
            # `obj=` is an address, not a decimal: the generic key=value scan
            # stops at the first hex letter and would print `object 61`.
            obj = re.search(r"\bobj=([0-9A-F]{8})", m.string)
            print(f"  object {obj.group(1) if obj else '?'} changed "
                  f"{kv.get('objchg', '?')}x, last error "
                  f"{kv.get('err', '?')}")
    for m in frame_sum:
        rest = m.group(2)
        tx = re.search(r"\btx=(\S*)", rest)
        rx = re.search(r"\brx=(\S*)", rest)
        print(f"  frames {m.group(1)}: tx {_frame_hist(tx.group(1) if tx else '')}"
              f" | rx {_frame_hist(rx.group(1) if rx else '')}")
    if frames:
        watched = [m for m in frames if m.group(4) in ("0E", "23", "26", "28")]
        print(f"  frame lines: {len(frames)} total, {len(watched)} on "
              f"0E/23/26/28")

    print("== load / lifecycle timeline ==")
    events: list[tuple[int, str]] = []
    for m in asset:
        events.append((int(m.group(1)), f"[asset] {m.group(2):8} {m.group(3)}"))
    for m in thr:
        events.append((int(m.group(1)), f"[thr]   {m.group(2)} {m.group(3)}"))
    events.sort(key=lambda item: item[0])
    if not events:
        print("  no [asset]/[thr] records (layer 0 not enabled?)")
    for ts, text in events:
        print(f"  {ts:>9} {text}")

    print("== connection object changes ==")
    if not objchg:
        print("  none (object never bound, or no change during the session)")
    for m in objchg:
        print(f"  t={m.group(1)} h={m.group(2)} during={m.group(3)} "
              f"obj={m.group(4)}{m.group(5)}")

    print("== drop forensics (plan §12) ==")
    if not drop:
        print("  none: this build predates the drop probes, or the session "
              "ended before the first send")
    for kind, ts, rest in drop:
        kv = dict(STORY_DROP_KV_RE.findall(rest))
        if kind == "ring":
            print(f"  {rest} records were overwritten before the report ran "
                  f"(the ring holds the newest 24)")
        elif kind in ("drop", "drop-at-end"):
            where = "at [net:end]" if kind == "drop-at-end" else "final"
            print(f"  t={ts} verdict={kv.get('verdict', '?')} ({where})")
            print(f"      send={kv.get('send', '?')} b20={kv.get('b20', '?')} "
                  f"b7b={kv.get('b7b', '?')} bb8={kv.get('bb8', '?')} "
                  f"dec={kv.get('dec', '?')} dec0={kv.get('dec0', '?')} "
                  f"tear={kv.get('tear', '?')} close={kv.get('close', '?')} "
                  f"bind={kv.get('bind', '?')}")
            print(f"      sink={kv.get('sink', '?')}/{kv.get('guard', '?')} "
                  f"trip={kv.get('trip', '?')} f54={kv.get('f54', '?')}")
            if "enq" in kv:
                print(f"      enqueue calls={kv.get('enq', '?')} "
                      f"unreadable={kv.get('enqdrop', '?')} "
                      f"pre-set-marker={kv.get('enqdup', '?')}")
        elif kind == "z1":
            print(f"  t={ts} Z1: the connection had no dispatch hook -- the "
                  f"guest never reached the sink")
            print(f"      conn={kv.get('conn', '?')} buf={kv.get('buf', '?')} "
                  f"len={kv.get('len', '?')} "
                  f"ra={name(int(kv.get('ra', '0'), 16))}")
        elif kind in ("sink", "sink-first", "sinkfirst"):
            fatal = kv.get("fatal", "?")
            latched = kv.get("latched", "?")
            if kind in ("sink-first", "sinkfirst"):
                print(f"  t={ts} first sink entry of the session (baseline for "
                      f"the op/len comparison)")
            else:
                print(f"  t={ts} sink entry: message guard sampled while the "
                      f"object was still alive (fatal={fatal} "
                      f"latched={latched})")
            print(f"      obj={kv.get('obj', '?')} vt={kv.get('vt', '?')} "
                  f"f54={kv.get('f54', '?')} f58={kv.get('f58', '?')} "
                  f"op={kv.get('op', '?')} len={kv.get('len', '?')} "
                  f"argop={kv.get('argop', '?')} arglen={kv.get('arglen', '?')}")
            # The frame proof: without it op/len describe some other object.
            frame = (f"      r={kv.get('r', '?')} slot={kv.get('slot', '?')} "
                     f"o20={kv.get('o20', '?')} o24={kv.get('o24', '?')}")
            print(frame)
            print(f"      conn={kv.get('conn', '?')} seq={kv.get('seq', '?')} "
                  f"dir={kv.get('dir', '?')} "
                  f"chain {_drop_chain(kv.get('chain', ''), name)}")
            if kv.get("r", "").upper() not in ("6F96EF8A", ""):
                print("      ! r is not 6F96EF8A: this probe did not run at the "
                      "6F96EF87 call, so op/len are not the message 6F96EF0A "
                      "measured")
            elif kv.get("op") != kv.get("argop"):
                print("      ! op != argop: the object [slot] is not the one "
                      "6F96EF0A read its opcode from")
        elif kind == "dec":
            node = kv.get("node", "0")
            sink = kv.get("sink", "?")
            if node in ("00000000", "0"):
                verdict = "Z3: the key was not in the registry 0x6FD77BD8"
            elif sink != "2":
                verdict = "Z4: the sink returned a failure"
            else:
                verdict = "success"
            print(f"  t={ts} dec {verdict}")
            print(f"      ret={kv.get('ret', '?')} sink={sink} "
                  f"node={node} len={kv.get('len', '?')} "
                  f"conn={kv.get('conn', '?')} h={kv.get('h', '?')} "
                  f"hook={kv.get('hook', '?')}")
            print(f"      chain {_drop_chain(kv.get('chain', ''), name)}")
        elif kind == "route":
            site = kv.get("site", "?")
            print(f"  t={ts} route site={site} "
                  f"({STORY_ROUTE_SITE.get(site, '?')}) "
                  f"ra={name(int(kv.get('ra', '0'), 16))} "
                  f"ctx={kv.get('ctx', '?')} ebx={kv.get('ebx', '?')} "
                  f"esi={kv.get('esi', '?')} head={kv.get('head', '?')} "
                  f"dl={kv.get('dl', '?')}")
            print(f"      ebx e80={kv.get('e80', '?')} eb4={kv.get('eb4', '?')} "
                  f"e54={kv.get('e54', '?')} | esi s80={kv.get('s80', '?')} "
                  f"sb4={kv.get('sb4', '?')} s54={kv.get('s54', '?')}")
        elif kind == "s27":
            disp = kv.get("dispatch", "?")
            note = "" if disp == "1" else "  <- guard refused the frame"
            print(f"  t={ts} 0x27 sink obj={kv.get('obj', '?')} "
                  f"key={kv.get('key', '?')} f54={kv.get('f54', '?')} "
                  f"f60={kv.get('f60', '?')} f64={kv.get('f64', '?')} "
                  f"len={kv.get('arglen', '?')} dir={kv.get('dir', '?')} "
                  f"dispatch={disp}{note}")
        elif kind == "state":
            fields = re.sub(r"\s*chain=\S+$", "", rest)
            print(f"  t={ts} state {fields}"
                  f"  chain {_drop_chain(kv.get('chain', ''), name)}")
        elif kind == "teardown":
            hook = kv.get("hook", "?")
            note = "  (hook is zero: Z1, the guest never reached the sink)" \
                if hook in ("00000000", "0") else ""
            print(f"  t={ts} teardown conn={kv.get('conn', '?')} "
                  f"vt={kv.get('vt', '?')} close={name(int(kv.get('close', '0'), 16))} "
                  f"h={kv.get('h', '?')} unsent={kv.get('unsent', '?')} "
                  f"hook={hook} buf={kv.get('buf', '?')} "
                  f"want={kv.get('want', '?')} "
                  f"ra={name(int(kv.get('ra', '0'), 16))}{note}")
        elif kind == "closesock":
            print(f"  t={ts} closesocket conn={kv.get('conn', '?')} "
                  f"h={kv.get('h', '?')} "
                  f"ra={name(int(kv.get('ra', '0'), 16))}")
        elif kind == "flush":
            # The flush that can arm, not the arm itself.  The trigger entry
            # is the pending-list head the flush walked first; every other
            # entry has its [node+0x54] set 2000 ms ahead, so this line names
            # the arm set before the deadline writer runs.
            count = int(kv.get("count", "0"), 10)
            print(f"  t={ts} flush of {count} pending node(s), trigger entry "
                  f"{kv.get('trig', '?')} key={kv.get('tkey', '?')} "
                  f"caller={kv.get('caller', '?')} "
                  f"enode={kv.get('enode', '?')} tid={kv.get('tid', '?')} "
                  f"(mgr={kv.get('mgr', '?')} d8={kv.get('d8', '?')} "
                  f"d0={kv.get('d0', '?')} edx={kv.get('edx', '?')})")
            flush_entries = STORY_FLUSH_ENTRY_RE.findall(rest)
            have = kv.get("have") == "1"
            try:
                tkey = int(kv.get("tkey", ""), 16)
            except ValueError:
                tkey = -1
            for i, key, node, k2, conn, f54, arm in flush_entries:
                note = ""
                if arm == "1":
                    note = "  <- the flush arms this node"
                    if f54.upper() not in ("0", "00000000"):
                        note += "  (f54 read at report time, after the arm)"
                elif arm == "-1":
                    note = "  (trigger key not captured)"
                expected = flush_arm_model(have, int(key, 16), tkey)
                if int(arm) != expected:
                    note += (f"  ! arm model mismatch: expected {expected}")
                print(f"      i={i} key={key} node={node} key@node={k2} "
                      f"conn={conn} f54={f54} arm={arm}{note}")
            if len(flush_entries) < count:
                print(f"      (first {len(flush_entries)} of {count} entries "
                      f"recorded)")
        elif kind == "rm":
            # A node that leaves the registry while its deadline is set.
            # Its removal time against the fatal sink decides whether the
            # armed object died before the lookup that refused the frame.
            print(f"  t={ts} registry removal of an armed node: "
                  f"ptr={kv.get('ptr', '?')} f54={kv.get('f54', '?')} "
                  f"key={kv.get('key', '?')} conn={kv.get('conn', '?')}")
            print(f"      chain {_drop_chain(kv.get('chain', ''), name)}")
        elif kind == "hook":
            # Plan §12.14: which registry key the receive hook was entered
            # with, per connection.  This is the counter that tells the UDP
            # discovery connection from the TCP 0x27 client.
            print(f"  t={ts} receive hook key={kv.get('key', '?')} "
                  f"conn={kv.get('conn', '?')} arg2={kv.get('arg2', '?')} "
                  f"mode={kv.get('mode', '?')} count={kv.get('count', '?')} "
                  f"window={kv.get('window', '?')}")
        elif kind == "enq":
            # Plan §12.14: the pending-node enqueue.  prev64 is the marker the
            # enqueue found: 0 means the chain was empty (6F99DA70), non-zero
            # means it was already queued (6F99DA72).  A node whose first
            # enqueue happens in the same handler as the fatal flush is the
            # head that arms every later connection.
            print(f"  t={ts} enqueue node={kv.get('node', '?')} "
                  f"conn={kv.get('conn', '?')} handle={kv.get('h', '?')} "
                  f"key={kv.get('key', '?')} count={kv.get('count', '?')} "
                  f"window={kv.get('window', '?')}")
            print(f"      prev64={kv.get('prev64', '?')} "
                  f"seq={kv.get('seq', '?')} tick={kv.get('tick', '?')} "
                  f"f54={kv.get('f54', '?')} flag={kv.get('flag', '?')} "
                  f"ra={kv.get('ra', '?')}")
            print(f"      msg={kv.get('msg', '?')} "
                  f"mnext={kv.get('mnext', '?')} mgr={kv.get('mgr', '?')} "
                  f"head={kv.get('head', '?')} "
                  f"m1c8={kv.get('m1c8', '?')} me4={kv.get('me4', '?')} "
                  f"tid={kv.get('tid', '?')}")
        elif kind == "pend":
            # Plan §12.14: the pending list as the flush walks it, in list
            # order, with the post-filter marker f64 per node.  `n=` is
            # extracted by hand because the entries carry their own `n=`.
            m = re.search(r"\bn=(\d+)\s", rest)
            count = m.group(1) if m else "?"
            print(f"  t={ts} pending list cc={kv.get('cc', '?')} "
                  f"head={kv.get('head', '?')} n={count} "
                  f"(flush seq={kv.get('seq', '?')})")
            for i, node, key, conn, f54, f64, chain in re.findall(
                    r"(\d+):n=([0-9A-F]{8}) k=([0-9A-F]{8}) "
                    r"c=([0-9A-F]{8}) f54=([0-9A-F]{8}) "
                    r"f64=([0-9A-F]{8}) ch=([0-9A-F]{8})", rest):
                note = ""
                if f64 in ("00000000", "0"):
                    note = "  (f64=0: marker cleared by filter before the probe)"
                print(f"      {i}: node={node} key={key} conn={conn} "
                      f"f54={f54} f64={f64} chain={chain}{note}")
        elif kind == "order":
            # Plan §12.15: the raw interleaving of enqueues and flushes.  The
            # aggregate rows cannot show whether A was already pending when B's
            # batch flush ran; these lines carry the millisecond stamps that do.
            if rest.startswith("f "):
                print(f"  t={ts} order: flush seq={kv.get('seq', '?')} "
                      f"count={kv.get('count', '?')} edx={kv.get('edx', '?')} "
                      f"head={kv.get('head', '?')} e0={kv.get('e0', '?')} "
                      f"e1={kv.get('e1', '?')} tid={kv.get('tid', '?')}")
            else:
                caller = kv.get("caller", "0")
                caller_s = name(int(caller, 16)) if caller not in ("0", "00000000") else "-"
                print(f"  t={ts} order: enqueue node={kv.get('node', '?')} "
                      f"key={kv.get('key', '?')} seq={kv.get('seq', '?')} "
                      f"prev64={kv.get('prev64', '?')} flag={kv.get('flag', '?')} "
                      f"conn={kv.get('conn', '?')} f54={kv.get('f54', '?')} "
                      f"head={kv.get('head', '?')} caller={caller_s} "
                      f"tid={kv.get('tid', '?')}")
        elif kind == "a170":
            # Plan §12.22: 6F99A170 is a clean call, so its entry is not probed.
            # Its exits carry the node's pending marker and the message chain
            # the enqueue checks at 6F99DA90.  `h0 == head` means the single
            # message is still self-linked; anything else means the helper (or
            # a re-entrant enqueue during it) left another message ahead.
            site = {"1": "epilogue 6F99A2A6",
                    "2": "no-handler 6F99A28D",
                    "3": "slow 6F99A277"}.get(kv.get("site", "?"),
                                             f"site {kv.get('site', '?')}")
            head = kv.get("head", "?")
            h0 = kv.get("h0", "?")
            note = ""
            if head not in ("0", "00000000") and h0 == head:
                note = "  (single message: enqueue should flush)"
            elif head not in ("0", "00000000"):
                note = "  (chain non-empty: enqueue skips its flush)"
            print(f"  t={ts} a170 {site} node={kv.get('node', '?')} "
                  f"ra={kv.get('ra', '?')} tid={kv.get('tid', '?')}")
            print(f"      head={head} h0={h0} h1={kv.get('h1', '?')} "
                  f"m1c8={kv.get('m1c8', '?')} d4={kv.get('d4', '?')} "
                  f"f54={kv.get('f54', '?')} f5c={kv.get('f5c', '?')} "
                  f"f60={kv.get('f60', '?')} b4={kv.get('b4', '?')}{note}")
        elif kind == "exq":
            # Plan §12.23: the enqueue tail 6F99DABF answers whether the
            # marker survived the optional flush, and the flush exits answer
            # whether 6F999B50 ran at all.  `site 1` is the enqueue tail,
            # `site 2` is the flush early return, `site 3` the continuation.
            site = {"1": "enq-tail 6F99DABF",
                    "2": "flush-ret0 6F99A148",
                    "3": "flush-cont 6F99A11B",
                    "4": "arm-tail 6F99A073"}.get(kv.get("site", "?"),
                                                  f"site {kv.get('site', '?')}")
            note = ""
            if kv.get("site") == "1":
                msg = kv.get("msg", "?")
                head = kv.get("head64", "?")
                if msg not in ("0", "00000000") and head == msg:
                    note = "  (marker survived: flush skipped)"
                elif msg not in ("0", "00000000") and head not in ("0", "00000000"):
                    note = "  (marker changed: flush ran)"
                elif msg not in ("0", "00000000") and head in ("0", "00000000"):
                    note = "  (marker cleared: flush ran)"
            print(f"  t={ts} exq {site} tid={kv.get('tid', '?')} "
                  f"ra={kv.get('ra', '?')} node={kv.get('node', '?')} "
                  f"msg={kv.get('msg', '?')} head64={kv.get('head64', '?')} "
                  f"msg0={kv.get('msg0', '?')} flag={kv.get('flag', '?')} "
                  f"mgr={kv.get('mgr', '?')} d4={kv.get('d4', '?')} "
                  f"f54={kv.get('f54', '?')} count={kv.get('count', '?')} "
                  f"tkey={kv.get('tkey', '?')} e4={kv.get('e4', '?')} "
                  f"d0={kv.get('d0', '?')} edx={kv.get('edx', '?')} "
                  f"enode={kv.get('enode', '?')}{note}")
        elif kind == "bind":
            print(f"  t={ts} watch bound to conn={kv.get('conn', '?')} "
                  f"node={kv.get('node', '?')}")
        elif kind in ("arm", "arm-first"):
            # Plan §12.12: the deadline writer, not the state watch.  `ra`
            # names the arming caller; the caller frame tells whether the
            # flush queue (`e4`/`d8`) was empty at that moment.
            tag = " (first of the run)" if kind == "arm-first" else ""
            print(f"  t={ts} [node+0x54] armed{tag}: "
                  f"ra={name(int(kv.get('ra', '0'), 16))}")
            print(f"      obj={kv.get('obj', '?')} to={kv.get('to', '?')} "
                  f"key={kv.get('key', '?')} f54={kv.get('f54', '?')} "
                  f"f3c={kv.get('f3c', '?')} f50={kv.get('f50', '?')}")
            print(f"      esi={kv.get('esi', '?')} ebx={kv.get('ebx', '?')} "
                  f"edi={kv.get('edi', '?')}")
            print(f"      frame e4={kv.get('e4', '?')} d8={kv.get('d8', '?')} "
                  f"d0={kv.get('d0', '?')} dc={kv.get('dc', '?')} "
                  f"e8={kv.get('e8', '?')} ec={kv.get('ec', '?')}")
            # `pre.*` keys carry dots, so they are read with their own regex.
            pm = re.search(r"pre t=(\d+) ra=([0-9A-F]{8}) ecx=([0-9A-F]{8}) "
                           r"edx=([0-9A-F]{8}) e4=([0-9A-F]{8}) "
                           r"d8=([0-9A-F]{8}) d0=([0-9A-F]{8})", rest)
            if pm:
                print(f"      pre-arm t={pm.group(1)} "
                      f"ra={name(int(pm.group(2), 16))} "
                      f"ecx={pm.group(3)} edx={pm.group(4)}")
                print(f"      pre-arm frame e4={pm.group(5)} d8={pm.group(6)} "
                      f"d0={pm.group(7)}")
            if kv.get("f54", "0").upper() not in ("0", "00000000"):
                print("      ! f54 was already nonzero: this is a re-arm, "
                      "not the first one")

    print("== network-down decision (watch/flag) ==")
    if not watch:
        print("  none: the trace predates layer 3, or the flag never moved")
    for m in watch:
        kind, ts, va, via, ra = m.group(1), m.group(2), int(m.group(3), 16), \
            int(m.group(4), 16), int(m.group(5), 16)
        role = STORY_LADDER.get(va, "")
        who = STORY_LADDER.get(via, "")
        extra = f"  <- {role}" if role else ""
        if who:
            extra += f" | via: {who}"
        if kind == "flag":
            extra += " | value edge observed at this entry"
        print(f"  [{kind}] t={ts} va={va:08X} via={via:08X} "
              f"depth={m.group(6)} tail={m.group(7)} tid={m.group(8)} "
              f"flag={m.group(9)}{extra}")

    print(f"== decision window (last {window_ms} ms before "
          f"t={end_ts}) ==")
    window = [m for m in calls if end_ts - window_ms <= int(m.group(1)) <= end_ts]
    if not calls:
        print("  no [net:call] records (layer 2 not enabled?)")
    elif not window:
        print(f"  {len(calls)} records exist but none in the window; "
              f"newest is t={calls[-1].group(1)}")
    else:
        print(f"  {len(window)} of {len(calls)} records")
        for m in window[-tail:]:
            chain = m.group(8).strip()
            rendered = " ".join(short(int(v, 16)) for v in chain.split())
            print(f"  t={m.group(1)} {name(int(m.group(2), 16))} "
                  f"from={name(int(m.group(3), 16))} "
                  f"ra={name(int(m.group(4), 16))} d={m.group(5)} | {rendered}")
    for m in calls_hdr:
        kv = dict(STORY_KV_RE.findall(m.group(2)))
        print(f"  ring h={m.group(1)}: ws2 {kv.get('total', '?')} total, "
              f"{kv.get('kept', '?')} kept; guest "
              f"{kv.get('guest_total', '?')} total")
    for m in guest_top:
        parts = m.group(1).split()
        named = " ".join(f"{short(int(p.split(':')[0], 16))}:{p.split(':')[1]}"
                         for p in parts)
        print(f"  net-module targets: {named}")

    print(f"== control plane (last {window_ms} ms) ==")
    plane = [m for m in ws2 if end_ts - window_ms <= int(m.group(1)) <= end_ts]
    if not plane:
        print("  none in the window")
    for m in plane[-tail:]:
        kv = dict(STORY_KV_RE.findall(m.group(4)))
        print(f"  t={m.group(1)} h={m.group(2)} {m.group(3)} "
              f"res={kv.get('res', '?')} a0={kv.get('a0', '?')} "
              f"a1={kv.get('a1', '?')}")
    return 0


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--log", type=Path, help="wc3_log_debug.txt from the phone")
    parser.add_argument("--pcap", type=Path, help="classic pcap of the same game")
    parser.add_argument("--port", type=int, default=6112, help="game TCP port")
    parser.add_argument("--phone-ip", help="phone IPv4 address inside the capture")
    parser.add_argument("--summary", action="store_true", help="per-socket summary")
    parser.add_argument("--check", action="store_true",
                        help="validate the log before analysing it")
    parser.add_argument("--ref", type=Path,
                        help="second log from another run of the same save; "
                             "compares the command streams")
    parser.add_argument("--tail", type=int, default=0, metavar="N",
                        help="print the last N records")
    parser.add_argument("--ra", action="store_true",
                        help="attribute the [net:stk] guest stack samples to "
                             "corpus functions")
    parser.add_argument("--index", type=Path,
                        default=Path("build/corpus-full/wc3_all_funcs.txt"),
                        help="corpus function table used by --ra")
    parser.add_argument("--stk-tail", type=int, default=0, metavar="N",
                        help="with --ra: expand the last N samples")
    parser.add_argument("--selftest", action="store_true")
    parser.add_argument("--story", action="store_true",
                        help="print the session story: [net:end] verdict, "
                             "[asset]/[thr] load timeline, [net:objchg], and "
                             "the [net:call] decision window")
    parser.add_argument("--window", type=int, default=2000, metavar="MS",
                        help="with --story: decision window before the end")
    parser.add_argument("--tmp", type=Path, default=Path("./build/net_trace_selftest"))
    args = parser.parse_args(argv)

    if args.selftest:
        return selftest(args.tmp)
    if not args.log:
        parser.error("--log is required unless --selftest")
    if args.ra:
        return stack_report(args.log, args.index, args.stk_tail)
    if args.story:
        return story(args.log, args.index, args.window, args.tail or 40)
    sockets = parse_log(args.log)
    if args.check:
        status = check(sockets)
        if status:
            return status
        status = check_flush_arm(args.log)
        if status:
            return status
    if args.ref:
        return compare_runs(args.log, args.ref)
    if args.summary or (not args.pcap and not args.check):
        summary(sockets)
    if args.tail:
        records = []
        for handle, sock in sockets.items():
            for kind in ("tx", "rx"):
                for rec in getattr(sock, kind):
                    records.append((rec["ts"], handle, kind, rec))
        records.sort(key=lambda item: item[0])
        for ts, handle, kind, rec in records[-args.tail:]:
            print(f"{ts:>9} {kind} {handle:08X} #{rec['seq']:<5} "
                  f"len={rec['len']:<6} cum={rec['cum']:<8} cfnv={rec['cfnv']:08X}")
    if args.pcap:
        if not args.phone_ip:
            parser.error("--phone-ip is required with --pcap")
        streams = tcp_streams(args.pcap, args.port, args.phone_ip)
        if not streams:
            print(f"no TCP payload for port {args.port} and {args.phone_ip} "
                  "in the capture")
            return 1
        ok = 0
        total = 0
        for handle, sock in sorted(sockets.items()):
            if not (sock.tx or sock.rx):
                continue
            print(f"compare handle {handle:08X}")
            ok += compare(sock, streams, args.phone_ip)
            total += 2
        print(f"matched {ok}/{total} directions")
        return 0 if ok == total else 2
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
