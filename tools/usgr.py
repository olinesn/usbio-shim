#!/usr/bin/env python3
"""Read the packet files of usgh-rec (USGHREC1) and of usbio-helper's USBIO_HELPER_DUMP.

    usgr.py info FILE              what the unit sent: packets, sizes, failures, data rate, pattern
    usgr.py payload FILE -o OUT    the bytes of every packet with data, joined, for decoding
    usgr.py check-counter FILE     the simulated units' uint16 counter runs on with no gap (tests)
    usgr.py find FILE WAV          where pieces of a WAV's samples sit in the stream (format hunt)

Standard library only, so it runs wherever Python 3 does (x86-64 or ARM).
"""
import argparse
import collections
import json
import struct
import sys
import wave

TAG_TRANSFER = 0x80000000
STATUS = {0: "ok", 1: "error", 2: "timed out", 3: "cancelled", 4: "stall", 5: "no device", 6: "overflow"}


def read(path):
    """Return (header dict or None, list of records (tag, status, bytes))."""
    with open(path, "rb") as f:
        data = f.read()
    pos, header = 0, None
    if data[:8] == b"USGHREC1":
        (n,) = struct.unpack_from("<I", data, 8)
        header = json.loads(data[12:12 + n])
        pos = 12 + n
    recs = []
    while pos + 12 <= len(data):
        tag, length, status = struct.unpack_from("<III", data, pos)
        pos += 12
        if pos + length > len(data):
            print(f"warning: the file ends inside a record ({len(data) - pos} of {length} bytes)", file=sys.stderr)
            break
        recs.append((tag, status, data[pos:pos + length]))
        pos += length
    return header, recs


def packets(recs):
    return [(tag, status, b) for tag, status, b in recs if not tag & TAG_TRANSFER]


def cmd_info(a):
    header, recs = read(a.file)
    if header:
        print("header:", json.dumps(header))
    pk = packets(recs)
    marks = [struct.unpack("<QQ", b) for tag, status, b in recs if tag & TAG_TRANSFER]
    if not pk:
        print("no packets")
        return 1
    by_ep = collections.Counter(tag for tag, _, _ in pk)
    for tag, n in sorted(by_ep.items()):
        print(f"unit {tag >> 8} endpoint {tag & 0xff:02x}: {n:,} packets")
    st = collections.Counter(s for _, s, _ in pk)
    print("status:", ", ".join(f"{STATUS.get(s, s)} {n:,}" for s, n in sorted(st.items())))
    sizes = collections.Counter(len(b) for _, s, b in pk if s == 0)
    print("sizes of good packets:", ", ".join(f"{n:,} x {size} B" for size, n in sorted(sizes.items())))
    total = sum(len(b) for _, _, b in pk)
    secs = len(pk) / 8000.0
    if len(marks) > 1:
        secs = (marks[-1][0] - marks[0][0]) / 1e9 * len(marks) / (len(marks) - 1)
    print(f"{total:,} bytes over {secs:.2f} s = {total / secs / 1e3:,.1f} kB/s (microframes: {len(pk):,} = {len(pk) / 8000:.2f} s)")
    if marks:
        seq = [m[1] for m in marks]
        gaps = [(b - a) / 1e6 for (a, _), (b, _) in zip(marks, marks[1:])]
        print(f"{len(marks):,} transfers, sequence {seq[0]}..{seq[-1]}, time between completions {min(gaps or [0]):.1f}-{max(gaps or [0]):.1f} ms")
    # which microframes carry data: the pattern of the first 64
    pat = "".join("#" if (s == 0 and b) else ("." if s == 0 else "x") for _, s, b in pk[:64])
    print("first 64 microframes (# data, . empty, x failed):", pat)
    runs = [i for i, (_, s, b) in enumerate(pk) if s == 0 and b]
    if len(runs) > 2:
        d = collections.Counter(b - a for a, b in zip(runs, runs[1:]))
        print("microframes between packets with data:", ", ".join(f"{k} ({n:,})" for k, n in d.most_common(5)))
    first = next((b for _, s, b in pk if s == 0 and b), b"")
    if first:
        print("first data packet, 64 bytes:", first[:64].hex(" "))
        if len(first) >= 2:
            v = struct.unpack_from(f"<{min(16, len(first) // 2)}h", first)
            print("  as int16 LE:", " ".join(str(x) for x in v))
    return 0


def cmd_payload(a):
    _, recs = read(a.file)
    with open(a.o, "wb") as f:
        n = 0
        for _, s, b in packets(recs):
            if s == 0 and b:
                f.write(b)
                n += len(b)
    print(f"{n:,} bytes to {a.o}")
    return 0


def cmd_check_counter(a):
    """The simulated units fill packets with a little-endian uint16 counter that runs on across
    packets; microframes the host missed advance it too. So any gap = data lost in the recorder."""
    _, recs = read(a.file)
    expect, words, gaps = None, 0, 0
    for _, s, b in packets(recs):
        if s != 0:
            print("failed packet")
            return 1
        for (v,) in struct.iter_unpack("<H", b[: len(b) // 2 * 2]):
            if expect is not None and v != expect:
                gaps += 1
                if gaps <= 5:
                    print(f"gap after {words:,} words: expected {expect}, got {v}")
            expect = (v + 1) & 0xFFFF
            words += 1
    print(f"{words:,} counter words, {gaps} gap(s)")
    return 0 if words and not gaps else 1


def cmd_find(a):
    """Look for runs of the WAV's sample bytes in the stream, as stored (int16 LE) and byte-swapped.
    Hits and their spacing tell how samples are laid out in the packets."""
    _, recs = read(a.file)
    stream = b"".join(b for _, s, b in packets(recs) if s == 0)
    with wave.open(a.wav, "rb") as w:
        frames = w.readframes(w.getnframes())
        print(f"WAV: {w.getnchannels()} ch, {w.getframerate()} Hz, {8 * w.getsampwidth()} bit, {w.getnframes():,} frames")
    swapped = bytearray(frames)
    swapped[0::2], swapped[1::2] = frames[1::2], frames[0::2]
    step = max(1, len(frames) // a.n)
    for name, src in (("as stored", frames), ("byte-swapped", bytes(swapped))):
        hits = []
        for off in range(0, len(src) - a.width, step):
            piece = src[off:off + a.width]
            if len(set(piece)) < 3:
                continue
            at = stream.find(piece)
            if at >= 0:
                hits.append((off, at))
        print(f"{name}: {len(hits)} of ~{a.n} {a.width}-byte pieces found")
        for off, at in hits[:5]:
            print(f"  wav byte {off:,} -> stream byte {at:,}")
    print("No hits: samples are not contiguous in the stream (interleaved channels, other width, or a header per packet)."
          " Try a smaller -w (4 = 2 samples).")
    return 0


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = p.add_subparsers(dest="cmd", required=True)
    s = sub.add_parser("info"); s.add_argument("file"); s.set_defaults(fn=cmd_info)
    s = sub.add_parser("payload"); s.add_argument("file"); s.add_argument("-o", required=True); s.set_defaults(fn=cmd_payload)
    s = sub.add_parser("check-counter"); s.add_argument("file"); s.set_defaults(fn=cmd_check_counter)
    s = sub.add_parser("find"); s.add_argument("file"); s.add_argument("wav")
    s.add_argument("-n", type=int, default=200, help="pieces to try (default 200)")
    s.add_argument("-w", "--width", type=int, default=16, help="bytes per piece (default 16)")
    s.set_defaults(fn=cmd_find)
    a = p.parse_args()
    sys.exit(a.fn(a))


if __name__ == "__main__":
    main()
