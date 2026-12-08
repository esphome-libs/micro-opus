#!/usr/bin/env python3
"""Check opus_to_wav's small-output-buffer decodes against its whole-buffer decode.

For every .opus file in the data directories, decode it once with the default output
buffer (a whole packet per call) as the reference, then again with each
--output-frames and --chunk-size combination, and require byte-identical WAV files.

A file whose reference decode fails is skipped only when the decoder rejected it
cleanly: exit status 1 with opus_to_wav's own error message and no sanitizer report.
A crash, a sanitizer report, a timeout or any other failure fails the run, and so does
a run that compares nothing.

Usage:
    test_partial_output.py --decoder build/opus_to_wav [--data-dir DIR ...]
                           [--output-frames 1,7,960] [--chunk-sizes 4096,37]
"""
import argparse
import filecmp
import os
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
DEFAULT_DATA_DIRS = [HERE, os.path.join(HERE, "test_files")]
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
    # 959 and 961 straddle the 960-frame boundary of a 20 ms packet at 48 kHz; 2879 and 2881 do the
    # same for a 60 ms packet, so a packet's output ends partway through a buffer.
    parser.add_argument("--output-frames", type=int_list,
                        default=[1, 7, 100, 959, 960, 961, 2879, 2881])
    parser.add_argument("--chunk-sizes", type=int_list, default=[4096, 37])
    parser.add_argument("--timeout", type=int, default=600, help="seconds per decode")
    args = parser.parse_args()

    files = []
    for directory in args.data_dir or DEFAULT_DATA_DIRS:
        if not os.path.isdir(directory):
            continue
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
            status, output = run(args.decoder, [path, ref_wav], args.timeout)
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
