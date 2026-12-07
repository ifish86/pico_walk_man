#!/usr/bin/env python3
"""Host test for tools/cdcmp.py.

The firmware side of M3 cannot be tested without a disc, but the tool that
interprets its output can be, and should be: it is what turns a dump into a
verdict, so a bug here would make a good read look bad or a bad read look
fine. Every dump below is synthesised in exactly the format sector_read.c
emits.
"""

import os
import random
import subprocess
import sys
import tempfile
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
CDCMP = os.path.normpath(os.path.join(HERE, "..", "..", "tools", "cdcmp.py"))
SECTOR_BYTES = 2352

checks = 0
failures = 0


def check(cond, what):
    global checks, failures
    checks += 1
    if not cond:
        failures += 1
        print(f"  FAIL: {what}")


def make_dump(lba, data):
    """Render a dump block exactly as sector_read.c's dump_done() does."""
    crc = zlib.crc32(data)
    out = [
        f"DUMP-BEGIN lba={lba} sectors={len(data) // SECTOR_BYTES} "
        f"bytes={len(data)} crc32={crc:08x}"
    ]
    for off in range(0, len(data), 32):
        chunk = data[off:off + 32]
        out.append(f"{off:08x} " + chunk.hex())
    out.append(f"DUMP-END crc32={crc:08x}")
    return "\n".join(out) + "\n"


def run(dump_text, ref_bytes, *extra):
    with tempfile.TemporaryDirectory() as td:
        ref_path = os.path.join(td, "ref.pcm")
        with open(ref_path, "wb") as fh:
            fh.write(ref_bytes)
        return subprocess.run(
            [sys.executable, CDCMP, "--ref", ref_path, *extra],
            input=dump_text, capture_output=True, text=True,
        )


def wav(pcm):
    """Wrap PCM in a WAV container, with a LIST chunk ahead of data so the
    parser cannot get away with assuming a 44-byte header."""
    fmt = (b"fmt " + (16).to_bytes(4, "little") +
           (1).to_bytes(2, "little") + (2).to_bytes(2, "little") +
           (44100).to_bytes(4, "little") + (176400).to_bytes(4, "little") +
           (4).to_bytes(2, "little") + (16).to_bytes(2, "little"))
    lst = b"LIST" + (10).to_bytes(4, "little") + b"INFOhello "
    data = b"data" + len(pcm).to_bytes(4, "little") + pcm
    body = b"WAVE" + fmt + lst + data
    return b"RIFF" + len(body).to_bytes(4, "little") + body


def main():
    rng = random.Random(1234)
    # A reference "track": 40 sectors of noise, so there is no chance of an
    # accidental match at the wrong offset.
    ref = bytes(rng.randrange(256) for _ in range(40 * SECTOR_BYTES))

    print("cdcmp: zero offset")
    # Dump of sectors 10..13 taken straight from the reference.
    data = ref[10 * SECTOR_BYTES:14 * SECTOR_BYTES]
    r = run(make_dump(10, data), ref)
    check(r.returncode == 0, f"exit 0, got {r.returncode}: {r.stderr}")
    check("MATCH:" in r.stdout, "reports MATCH")
    check("offset: 0 samples" in r.stdout, f"reports zero offset:\n{r.stdout}")

    print("cdcmp: positive drive offset")
    # The drive reads 667 samples late: our dump of LBA 10 actually contains
    # the reference bytes starting 667 samples further in.
    shift = 667 * 4
    data = ref[10 * SECTOR_BYTES + shift:14 * SECTOR_BYTES + shift]
    r = run(make_dump(10, data), ref)
    check(r.returncode == 0, f"exit 0, got {r.returncode}")
    check("MATCH:" in r.stdout, "reports MATCH")
    check("+667 samples" in r.stdout, f"reports +667:\n{r.stdout}")

    print("cdcmp: negative drive offset")
    shift = -582 * 4
    data = ref[10 * SECTOR_BYTES + shift:14 * SECTOR_BYTES + shift]
    r = run(make_dump(10, data), ref)
    check("MATCH:" in r.stdout, "reports MATCH")
    check("-582 samples" in r.stdout, f"reports -582:\n{r.stdout}")

    print("cdcmp: ref-lba for a later track")
    # A rip of track 5 starts at the track's LBA, not at 0.
    data = ref[2 * SECTOR_BYTES:5 * SECTOR_BYTES]
    r = run(make_dump(81374 + 2, data), ref, "--ref-lba", "81374")
    check(r.returncode == 0, f"exit 0 with --ref-lba, got {r.returncode}")
    check("MATCH:" in r.stdout, f"matches with --ref-lba:\n{r.stdout}")

    print("cdcmp: WAV reference with a LIST chunk")
    data = ref[10 * SECTOR_BYTES:13 * SECTOR_BYTES]
    with tempfile.TemporaryDirectory() as td:
        wav_path = os.path.join(td, "t.wav")
        with open(wav_path, "wb") as fh:
            fh.write(wav(ref))
        r = subprocess.run(
            [sys.executable, CDCMP, "--ref", wav_path],
            input=make_dump(10, data), capture_output=True, text=True,
        )
    check(r.returncode == 0, f"WAV accepted, got {r.returncode}: {r.stderr}")
    check("MATCH:" in r.stdout, "matches through a WAV container")
    check("44100Hz" in r.stdout, f"reports WAV format:\n{r.stdout}")

    print("cdcmp: a single flipped bit must not report MATCH")
    data = bytearray(ref[10 * SECTOR_BYTES:13 * SECTOR_BYTES])
    data[5000] ^= 0x01
    r = run(make_dump(10, bytes(data)), ref)
    check(r.returncode == 1, f"exit 1 on mismatch, got {r.returncode}")
    check("NO EXACT MATCH" in r.stdout, "reports no match")
    check("Nearly identical" in r.stdout,
          f"recognises a near-match rather than crying wolf:\n{r.stdout}")

    print("cdcmp: wrong disc")
    other = bytes(random.Random(99).randrange(256) for _ in range(4 * SECTOR_BYTES))
    r = run(make_dump(10, other), ref)
    check(r.returncode == 1, "exit 1 on uncorrelated data")
    check("Uncorrelated" in r.stdout, f"says uncorrelated:\n{r.stdout}")

    print("cdcmp: corrupt capture is distinguished from a bad read")
    data = ref[10 * SECTOR_BYTES:12 * SECTOR_BYTES]
    text = make_dump(10, data)
    lines = text.splitlines()
    # Corrupt one hex byte, leaving the CRC claiming otherwise.
    for i, ln in enumerate(lines):
        if ln.startswith("00000100 "):
            lines[i] = "00000100 " + ("ff" * 32)
            break
    r = run("\n".join(lines) + "\n", ref)
    check(r.returncode == 2, f"exit 2 on corrupt capture, got {r.returncode}")
    check("capture is corrupt" in r.stderr,
          f"blames the capture, not the disc:\n{r.stderr}")

    print("cdcmp: dropped UART line is caught")
    lines = make_dump(10, data).splitlines()
    del lines[3]
    r = run("\n".join(lines) + "\n", ref)
    check(r.returncode == 2, "exit 2 on a gap")
    check("not contiguous" in r.stderr, f"reports the gap:\n{r.stderr}")

    print("cdcmp: truncated capture is caught")
    lines = make_dump(10, data).splitlines()[:-1]
    r = run("\n".join(lines) + "\n", ref)
    check(r.returncode == 2, "exit 2 on truncation")
    check("truncated" in r.stderr, f"reports truncation:\n{r.stderr}")

    print("cdcmp: surrounding console noise is tolerated")
    noisy = (
        "=== M3: sector reading ===\n"
        "disc: present and ready\n"
        "> dump 10 2\n"
        + make_dump(10, data) +
        "> stats\n"
        "ring: level 0 / 3499\n"
    )
    r = run(noisy, ref)
    check(r.returncode == 0, f"exit 0 despite noise, got {r.returncode}: {r.stderr}")
    check("MATCH:" in r.stdout, "finds the block in a real capture")

    print(f"\ncdcmp              {checks} checks, {failures} failed")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
