#!/usr/bin/env python3
"""Compare a sector dump from the M3 firmware against a known rip.

The firmware's `dump <lba> <count>` command emits a framed hex block:

    DUMP-BEGIN lba=12345 sectors=4 bytes=9408 crc32=deadbeef
    00000000 0011223344...
    ...
    DUMP-END crc32=deadbeef

Paste or pipe the captured console log in here along with a reference rip and
this reports whether the bytes match.

The thing that makes this more than a memcmp is the drive read offset. No two
CD drives agree on exactly where a sector begins: each has a fixed offset,
commonly between -700 and +1200 samples, and a ripper that corrects for it
produces a file shifted relative to what READ CD hands us. So an exact
comparison at the nominal position will fail on a perfectly good read. This
searches a window of sample offsets for the alignment that matches, and
reports the offset it found -- which is a useful number in its own right,
since it characterises the drive.

Usage:
    cdcmp.py --dump console.log --ref track01.wav
    cdcmp.py --ref track01.wav < console.log

A reference may be a WAV file (the data chunk is located and used) or raw
16-bit little-endian stereo PCM, which is what CD audio already is.
"""

import argparse
import re
import sys
import zlib

SECTOR_BYTES = 2352
BYTES_PER_FRAME = 4  # 16-bit stereo

BEGIN_RE = re.compile(
    r"DUMP-BEGIN\s+lba=(\d+)\s+sectors=(\d+)\s+bytes=(\d+)\s+crc32=([0-9a-fA-F]+)"
)
END_RE = re.compile(r"DUMP-END\s+crc32=([0-9a-fA-F]+)")
HEX_LINE_RE = re.compile(r"^([0-9a-fA-F]{8})\s+([0-9a-fA-F]+)\s*$")


class DumpError(Exception):
    pass


def parse_dump(text):
    """Pull the first DUMP-BEGIN..DUMP-END block out of a console capture.

    Tolerates other console output before and after the block, since a real
    capture has the banner, the TOC and progress lines mixed in. Does not
    tolerate anything unexpected *inside* it -- a corrupted hex line means the
    comparison would be meaningless, so it is an error rather than a warning.
    """
    lines = text.splitlines()

    start = None
    for i, line in enumerate(lines):
        m = BEGIN_RE.search(line)
        if m:
            start = i
            header = m
            break
    if start is None:
        raise DumpError("no DUMP-BEGIN line found")

    lba = int(header.group(1))
    sectors = int(header.group(2))
    declared_bytes = int(header.group(3))
    declared_crc = int(header.group(4), 16)

    chunks = []
    expect_off = 0
    end_crc = None

    for line in lines[start + 1:]:
        line = line.strip()
        if not line:
            continue
        m = END_RE.search(line)
        if m:
            end_crc = int(m.group(1), 16)
            break
        m = HEX_LINE_RE.match(line)
        if not m:
            raise DumpError(f"unparseable line inside the dump: {line!r}")
        off = int(m.group(1), 16)
        if off != expect_off:
            raise DumpError(
                f"dump is not contiguous: expected offset {expect_off:#010x}, "
                f"got {off:#010x} (a dropped UART line?)"
            )
        try:
            blob = bytes.fromhex(m.group(2))
        except ValueError as exc:
            raise DumpError(f"bad hex at offset {off:#010x}: {exc}") from None
        chunks.append(blob)
        expect_off += len(blob)

    if end_crc is None:
        raise DumpError("dump was truncated: no DUMP-END line (capture cut short?)")

    data = b"".join(chunks)

    if len(data) != declared_bytes:
        raise DumpError(
            f"dump length mismatch: header said {declared_bytes} bytes, got {len(data)}"
        )
    if sectors * SECTOR_BYTES != declared_bytes:
        raise DumpError(
            f"header is inconsistent: {sectors} sectors is "
            f"{sectors * SECTOR_BYTES} bytes, not {declared_bytes}"
        )

    actual_crc = zlib.crc32(data)
    if actual_crc != declared_crc or end_crc != declared_crc:
        raise DumpError(
            "CRC mismatch within the dump itself -- the capture is corrupt, "
            f"not the disc. header {declared_crc:08x}, trailer {end_crc:08x}, "
            f"computed {actual_crc:08x}"
        )

    return {"lba": lba, "sectors": sectors, "data": data, "crc32": actual_crc}


def load_reference(path):
    """Return raw PCM bytes from a WAV file or a raw PCM file."""
    with open(path, "rb") as fh:
        blob = fh.read()

    if not blob.startswith(b"RIFF") or blob[8:12] != b"WAVE":
        return blob, "raw PCM"

    # Walk the RIFF chunks to find 'data'. Do not assume the canonical
    # 44-byte header: rippers add LIST/INFO chunks ahead of it.
    pos = 12
    fmt = None
    while pos + 8 <= len(blob):
        cid = blob[pos:pos + 4]
        size = int.from_bytes(blob[pos + 4:pos + 8], "little")
        body = blob[pos + 8:pos + 8 + size]
        if cid == b"fmt " and len(body) >= 16:
            channels = int.from_bytes(body[2:4], "little")
            rate = int.from_bytes(body[4:8], "little")
            bits = int.from_bytes(body[14:16], "little")
            fmt = (channels, rate, bits)
        elif cid == b"data":
            desc = "WAV"
            if fmt:
                desc = f"WAV {fmt[0]}ch {fmt[1]}Hz {fmt[2]}-bit"
                if fmt != (2, 44100, 16):
                    print(
                        f"warning: reference is {desc}, not CD format "
                        "(2ch 44100Hz 16-bit). Comparison will almost "
                        "certainly fail.",
                        file=sys.stderr,
                    )
            return body, desc
        pos += 8 + size + (size & 1)  # chunks are word-aligned

    raise DumpError("WAV file has no data chunk")


def find_alignment(needle, hay, nominal, window_frames):
    """Exact search for `needle` in `hay` near `nominal`, on frame boundaries.

    Returns the byte offset in `hay`, or None.
    """
    span = window_frames * BYTES_PER_FRAME
    lo = max(0, nominal - span)
    hi = min(len(hay), nominal + span + len(needle))
    if hi - lo < len(needle):
        return None

    region = hay[lo:hi]
    # Search every occurrence, keeping only frame-aligned ones relative to the
    # nominal position: a match at a non-frame offset would mean the channels
    # are swapped, which is a different bug and worth not hiding.
    pos = region.find(needle)
    while pos != -1:
        abs_pos = lo + pos
        if (abs_pos - nominal) % BYTES_PER_FRAME == 0:
            return abs_pos
        pos = region.find(needle, pos + 1)
    return None


def _popcount(x):
    """int.bit_count() is Python 3.10+; bin().count() is portable and still
    does the work in C, which matters because this runs once per candidate
    offset across the whole search window."""
    try:
        return x.bit_count()
    except AttributeError:
        return bin(x).count("1")


# Bytes of each candidate compared when scoring a near-match. Small enough
# that scanning a +/-2000 frame window stays well under a second, large
# enough that noise cannot score well by accident.
CORRELATION_PROBE_BYTES = 2048


def best_correlation(needle, hay, nominal, window_frames):
    """Coarse best-effort alignment when no exact match exists.

    Scores candidate frame offsets by counting differing bits, using big-int
    XOR so the heavy lifting happens in C rather than a Python loop.
    """
    probe = needle[:CORRELATION_PROBE_BYTES]
    if not probe:
        return None

    a = int.from_bytes(probe, "big")
    best = None
    for frames in range(-window_frames, window_frames + 1):
        off = nominal + frames * BYTES_PER_FRAME
        if off < 0 or off + len(probe) > len(hay):
            continue
        b = int.from_bytes(hay[off:off + len(probe)], "big")
        diff_bits = _popcount(a ^ b)
        if best is None or diff_bits < best[1]:
            best = (off, diff_bits)
    return best


def main():
    ap = argparse.ArgumentParser(
        description="Compare an M3 sector dump against a known rip.",
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog=__doc__,
    )
    ap.add_argument(
        "--dump", metavar="FILE",
        help="console capture containing the DUMP block (default: stdin)",
    )
    ap.add_argument("--ref", metavar="FILE", required=True,
                    help="reference rip: WAV or raw 16-bit LE stereo PCM")
    ap.add_argument(
        "--ref-lba", type=int, default=0, metavar="N",
        help="the LBA that byte 0 of the reference corresponds to. For a "
             "per-track rip of track 1 this is 0, which is the default; for "
             "another track pass that track's start LBA from the TOC.",
    )
    ap.add_argument(
        "--window", type=int, default=2000, metavar="FRAMES",
        help="how many samples either side of nominal to search for the "
             "drive read offset (default 2000, which covers every drive "
             "offset in the AccurateRip database)",
    )
    args = ap.parse_args()

    try:
        text = open(args.dump).read() if args.dump else sys.stdin.read()
        dump = parse_dump(text)
        ref, ref_desc = load_reference(args.ref)
    except (DumpError, OSError) as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 2

    data = dump["data"]
    print(f"dump      : LBA {dump['lba']}, {dump['sectors']} sectors, "
          f"{len(data)} bytes, CRC32 {dump['crc32']:08x} (internally consistent)")
    print(f"reference : {args.ref} -- {ref_desc}, {len(ref)} bytes "
          f"({len(ref) // SECTOR_BYTES} sectors)")

    nominal = (dump["lba"] - args.ref_lba) * SECTOR_BYTES
    print(f"nominal   : byte {nominal} in the reference "
          f"(LBA {dump['lba']} - {args.ref_lba})")

    if nominal < 0:
        print("error: the dump starts before the reference does. "
              "Check --ref-lba.", file=sys.stderr)
        return 2

    hit = find_alignment(data, ref, nominal, args.window)
    if hit is not None:
        delta_bytes = hit - nominal
        delta_frames = delta_bytes // BYTES_PER_FRAME
        print()
        print(f"MATCH: all {len(data)} bytes are identical to the reference.")
        if delta_frames == 0:
            print("Drive read offset: 0 samples -- the dump sits exactly where "
                  "the reference expects it.")
        else:
            print(f"Drive read offset: {delta_frames:+d} samples "
                  f"({delta_bytes:+d} bytes).")
            print("That is a property of the drive, not an error. A ripper "
                  "that corrects for offset produces a file shifted by "
                  "exactly this much.")
        return 0

    print()
    print("NO EXACT MATCH in the search window.")
    best = best_correlation(data, ref, nominal, args.window)
    if best is None:
        print("The reference is too short to compare at that position.")
        return 1

    off, diff_bits = best
    probe_bits = min(len(data), CORRELATION_PROBE_BYTES) * 8
    pct = 100.0 * (probe_bits - diff_bits) / probe_bits
    frames = (off - nominal) // BYTES_PER_FRAME
    print(f"Closest alignment: {frames:+d} samples, where {pct:.1f}% of the "
          f"first {probe_bits // 8} bytes agree.")
    print()
    if pct > 99.0:
        print("Nearly identical: likely a handful of bad samples, or a "
              "reference ripped with different error correction.")
    elif pct > 60.0:
        print("Partially correlated. Check that the reference is the same "
              "pressing, and that --ref-lba matches the track.")
    else:
        print("Uncorrelated. Likely the wrong track or the wrong disc; "
              "if the dump is of the right track, suspect the read path.")
    return 1


if __name__ == "__main__":
    sys.exit(main())
