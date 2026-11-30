"""Reject absent material transitions or mismatched restored images before using frame timings."""
import argparse
import json
import subprocess


def pixels(path):
    data = subprocess.check_output(["ffmpeg", "-v", "error", "-i", path, "-vf",
        "crop=700:350:1500:520,scale=175:88:flags=neighbor", "-frames:v", "1", "-pix_fmt",
        "rgb24", "-f", "rawvideo", "-"])
    if len(data) != 175 * 88 * 3:
        raise ValueError("Unexpected control screenshot dimensions")
    return data


def main():
    p = argparse.ArgumentParser(description=__doc__)
    for name in ("original", "magenta", "restored"):
        p.add_argument(name)
    a = p.parse_args()
    original, magenta, restored = [pixels(path) for path in (a.original,a.magenta,a.restored)]
    def fraction(predicate):
        n = len(original) // 3
        return sum(predicate(i) for i in range(0, len(original), 3)) / n
    def pink(frame,i):
        r,g,b = frame[i:i+3]
        return min(r,b) > g + 40 and min(r,b) > 110
    change = fraction(lambda i: pink(magenta,i) and not pink(original,i))
    restore = fraction(lambda i: max(abs(x-y) for x,y in zip(original[i:i+3],restored[i:i+3])) > 5)
    print(json.dumps({"roofNewMagentaFraction":change,"restoreOverFiveFraction":restore}))
    if change < 0.05 or restore > 0.01:
        raise SystemExit("Reject material attribution: missing displayed sentinel or failed restoration")


if __name__ == "__main__":
    main()
