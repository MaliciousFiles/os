#!/usr/bin/env python3
"""Validate that QEMU's AC'97 backend emitted the submitted stereo sample."""

import argparse
from pathlib import Path
import struct
import wave


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("wav", type=Path)
    args = parser.parse_args()

    if not args.wav.is_file():
        parser.error(f"missing QEMU audio capture: {args.wav}")

    with wave.open(str(args.wav), "rb") as audio:
        channels = audio.getnchannels()
        width = audio.getsampwidth()
        rate = audio.getframerate()
        frames = audio.getnframes()
        payload = audio.readframes(frames)

    if channels != 2 or width != 2:
        raise SystemExit(
            f"unexpected WAV format: channels={channels} width={width} rate={rate}"
        )
    # The AC'97 guest stream is 48 kHz. QEMU's WAV backend may resample it to
    # its 44.1 kHz host voice, so validate duration against the container rate.
    if frames < rate:
        raise SystemExit(
            f"capture is too short: {frames} frames at {rate} Hz (expected >= 1 second)"
        )

    samples = struct.unpack(f"<{len(payload) // 2}h", payload)
    left = samples[0::2]
    right = samples[1::2]
    nonzero = sum(sample != 0 for sample in left)
    if nonzero < rate * 9 // 10:
        raise SystemExit(f"capture is mostly silent: {nonzero}/{len(left)} nonzero left samples")
    if left != right:
        raise SystemExit("left and right channels differ")
    if max(left) < 8000 or min(left) > -8000:
        raise SystemExit(
            f"capture lacks the submitted bipolar signal: min={min(left)} max={max(left)}"
        )

    print(
        f"AC97 WAV PASS: {frames} frames, {rate} Hz, stereo S16_LE, "
        f"range=[{min(left)}, {max(left)}]"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
