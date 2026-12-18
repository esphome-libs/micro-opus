#!/usr/bin/env python3
"""Check opus_to_wav's 20 ms-and-up output-buffer decodes against its whole-buffer decode.

Decodes every .opus file (tests/data by default) with a buffer that holds any packet,
then with each --output-frames and --chunk-size combination, and requires
byte-identical WAV files. Files the decoder
rejects cleanly are skipped; crashes, sanitizer reports, timeouts, or comparing
nothing fail the run.

Usage:
    test_partial_output.py --decoder build/opus_to_wav [--data-dir DIR ...]
                           [--output-frames 960,1921] [--chunk-sizes 4096,37]
"""
import argparse
import filecmp
import os
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
# Reference output buffer: 120 ms at 48 kHz, the largest Opus packet, so every packet is
# decoded whole (opus_to_wav's own default is smaller)
WHOLE_PACKET_FRAMES = 5760
DEFAULT_DATA_DIR = os.path.join(HERE, "..", "..", "tests", "data")
SANITIZER_MARKERS = ("Sanitizer", "runtime error:")
# opus_to_wav's own messages for an input it rejects
CLEAN_REJECTIONS = ("Error: Decoding failed", "Error: No Opus stream found")


def int_list(text):
    values = [int(v) for v in text.split(",") if v]
    if not values or any(v <= 0 for v in values):
        raise argparse.ArgumentTypeError("expected a comma-separated list of positive integers")
    return values


def run(decoder, args, timeout):
    """Run opus_to_wav; return (status, output). status is 'ok', 'rejected' or a failure."""
    env = dict(os.environ)
    # Make sanitizer reports abort instead of exiting 1 like a clean rejection
    env.setdefault("ASAN_OPTIONS", "abort_on_error=1")
    env.setdefault("UBSAN_OPTIONS", "halt_on_error=1:abort_on_error=1:print_stacktrace=1")
    try:
        proc = subprocess.run([decoder] + args, capture_output=True, text=True, timeout=timeout,
                              env=env, check=False)
    except subprocess.TimeoutExpired:
        return "timed out after %ds" % timeout, ""
    output = proc.stdout + proc.stderr
    if any(marker in output for marker in SANITIZER_MARKERS):
        return "sanitizer report (exit %d)" % proc.returncode, output
    if proc.returncode == 0:
        return "ok", output
    if proc.returncode == 1 and any(msg in output for msg in CLEAN_REJECTIONS):
        return "rejected", output
    if proc.returncode < 0:
        return "killed by signal %d" % -proc.returncode, output
    return "exit status %d" % proc.returncode, output


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("--decoder", required=True, help="path to the opus_to_wav binary")
    parser.add_argument("--data-dir", action="append",
                        help="directory of .opus files (repeatable)")
    # At least 20 ms (the decoder's minimum), around 20, 40, 60 and 120 ms packets at 48 kHz
    parser.add_argument("--output-frames", type=int_list,
                        default=[960, 961, 1000, 1919, 1921, 2879, 2881, 5759])
    parser.add_argument("--chunk-sizes", type=int_list, default=[4096, 37])
    parser.add_argument("--timeout", type=int, default=600, help="seconds per decode")
    args = parser.parse_args()

    files = []
    for directory in args.data_dir or [DEFAULT_DATA_DIR]:
        files += sorted(os.path.join(directory, f) for f in os.listdir(directory)
                        if f.endswith(".opus"))
    if not files:
        print("FAIL: no .opus files found")
        return 1

    compared = 0
    skipped = 0
    failures = []
    with tempfile.TemporaryDirectory() as tmp:
        for path in files:
            name = os.path.basename(path)
            ref_wav = os.path.join(tmp, "ref.wav")
            status, output = run(args.decoder, ["--output-frames", str(WHOLE_PACKET_FRAMES),
                                                path, ref_wav], args.timeout)
            if status == "rejected":
                print("skip  %s: the decoder rejects it" % name)
                skipped += 1
                continue
            if status != "ok":
                failures.append("%s reference decode: %s\n%s" % (name, status, output[-2000:]))
                print("FAIL  %s reference decode: %s" % (name, status))
                continue
            for frames in args.output_frames:
                for chunk in args.chunk_sizes:
                    wav = os.path.join(tmp, "partial.wav")
                    label = "%s --output-frames %d --chunk-size %d" % (name, frames, chunk)
                    status, output = run(args.decoder, ["--output-frames", str(frames),
                                                        "--chunk-size", str(chunk), path, wav],
                                         args.timeout)
                    if status != "ok":
                        failures.append("%s: %s\n%s" % (label, status, output[-2000:]))
                        print("FAIL  %s: %s" % (label, status))
                    elif not filecmp.cmp(ref_wav, wav, shallow=False):
                        failures.append("%s: output differs from the whole-buffer decode" % label)
                        print("FAIL  %s: output differs" % label)
                    else:
                        compared += 1
            print("ok    %s" % name)

    print("\n%d decodes matched, %d files skipped, %d failures" % (compared, skipped,
                                                                  len(failures)))
    for failure in failures:
        print("\n" + failure)
    if compared == 0:
        print("FAIL: nothing was compared")
        return 1
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
