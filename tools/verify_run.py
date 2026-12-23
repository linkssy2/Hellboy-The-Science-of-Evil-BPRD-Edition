"""Check a completed diagnostic session for real chapter reads and clean shutdown."""
import argparse
from pathlib import Path
import re

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("log", type=Path)
parser.add_argument("chapters", type=int, choices=(1, 7, 8), nargs="+")
parser.add_argument("--audio", action="store_true", help="Require sustained XHV processing under XEX_AUDIO_TRACE=1")
args = parser.parse_args()
log = args.log.read_text(encoding="utf-8", errors="replace")
# F3 logs indented register and frame dumps at error level.
errors = re.findall(r"^.*\] error: (?!  (?:r1 |frame )).*", log, re.M)
if errors:
    raise SystemExit("\n".join(errors))
if not log.rstrip().endswith("] Exit (0)"):
    raise SystemExit("Missing clean exit")
if "imports: 315 bound, 0 missing" not in log or "imports: variables bound, 0 missing" not in log:
    raise SystemExit("Incomplete Hellboy import bindings")
print("PASS 315 function imports and all variable imports bound")
if "voice plays dry" in log or re.search(r"xaudio: effect \d+ Process failed", log):
    raise SystemExit("Audio effect bypassed or failed")
if args.audio:
    if "factory id=127 create=823F4BB8" not in log:
        raise SystemExit("Missing XHV factory. Check XEX_AUDIO_TRACE=1.")
    calls = re.findall(r"process id=127 fn=823F4C30 .*?calls=(\d+) frames=(\d+) channels=4 hr=(\w+)", log)
    if len(calls) < 2 or int(calls[0][0]) != 1 or int(calls[-1][0]) < 1025:
        raise SystemExit("Effect 127 did not run for a full trace interval")
    for n, frames, status in calls:
        if int(status, 16) or int(frames) != 256 * int(n):
            raise SystemExit(f"Effect 127 failed at call {n}, frames={frames}, hr={status}")
    print(f"PASS effect 127 through {calls[-1][0]} calls and {calls[-1][1]} frames")
    if "first-nonfinite" in log or re.search(r"nonfinite=(?:\d+->)?[1-9]", log):
        raise SystemExit("Non-finite audio samples in trace")
    peaks = re.findall(r"audio-trace: master peaks (.+?) nonfinite=0", log)
    if not any(float(pair.split("=")[1]) > 0 for sample in peaks for pair in sample.split()):
        raise SystemExit("No nonzero master output in audio trace")
    print(f"PASS {len(peaks)} master peak samples, nonzero output and no non-finite samples")
for pack in ("Disposable Army", "Out of Gas"):
    if f"content: {pack} verified, 1 files" not in log:
        raise SystemExit(f"Missing pack verification for {pack}")
for chapter in args.chapters:
    name = f"C{chapter}_X3.rkv"
    if chapter in (7, 8) and not re.search(r"files: open content\d+:\\" + re.escape(name), log):
        raise SystemExit(f"Missing DLC mount for {name}")
    reads = re.findall(r"file-read: leaf=" + re.escape(name) +
                       r" .*?requested=(\d+) returned=(\d+) status=(\w+) result=(\w+)", log)
    # The chapter picker only reads small archive headers.
    if not any(int(length) >= 1024 * 1024 for length, *_ in reads):
        raise SystemExit(f"No bulk read of {name}. Check XEX_TRACE_READ_FILES and chapter selection.")
    for read in reads:
        requested, count, status, result = read
        if requested != count or int(status, 16) or int(result, 16):
            raise SystemExit(f"Failed or short read of {name}: {read}")
    print(f"PASS {name} ({len(reads)} complete reads)")
print("PASS both packs verified and clean exit")
