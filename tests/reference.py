#!/usr/bin/env python3
"""Independent reference implementation of OS Project 2.

Written only from the assignment text. It shares NO code with the C++ program
and deliberately uses different algorithms (regex grammar, bisect for the
neighbour search, Python floats). Usage:

    python3 tests/reference.py input.txt [W]    # prints the expected output.txt

Exit status 1 and a message "line N: ..." if the input is invalid.
"""
import bisect
import re
import sys

MAX_SAMPLES = 100000
MAX_ABS = 1e100
DEFAULT_W = 44100
# Token grammar of the assignment: [+-]?([0-9]+(\.[0-9]*)?|\.[0-9]+)([eE][+-]?[0-9]+)?
TOKEN = re.compile(r'[+-]?(?:[0-9]+(?:\.[0-9]*)?|\.[0-9]+)(?:[eE][+-]?[0-9]+)?')


class InputError(Exception):
    def __init__(self, line_no, message):
        super().__init__("line %d: %s" % (line_no, message))
        self.line_no = line_no


def parse_token(tok):
    if not TOKEN.fullmatch(tok):
        raise ValueError("invalid numeric token %r" % tok)
    v = float(tok)
    if v in (float("inf"), float("-inf")):
        raise ValueError("overflow in %r" % tok)
    mantissa = re.split("[eE]", tok)[0]
    if any(c in "123456789" for c in mantissa) and (v == 0.0 or abs(v) < sys.float_info.min):
        raise ValueError("underflow in %r" % tok)
    if abs(v) > MAX_ABS:
        raise ValueError("%r is larger than 1e100 in magnitude" % tok)
    return v


def read_rows(path):
    """Returns the list of rows (lists of floats); blank lines are skipped."""
    with open(path, "rb") as f:
        text = f.read().decode("latin-1")
    lines = text.split("\n")
    if lines and lines[-1] == "":
        lines.pop()
    rows = []
    for line_no, line in enumerate(lines, start=1):
        toks = [t for t in re.split("[ \t]+", line) if t != ""]
        if not toks:
            continue  # blank line: counted as a physical line, no sequence number
        if len(toks) > MAX_SAMPLES:
            raise InputError(line_no, "more than %d samples" % MAX_SAMPLES)
        try:
            rows.append([parse_token(t) for t in toks])
        except ValueError as e:
            raise InputError(line_no, str(e))
    return rows


def outlier_mask(x):
    n = len(x)
    if n < 50:
        return [0] * n
    s = sorted(x)
    low = s[(n - 1) // 50]
    high = s[(49 * (n - 1) + 49) // 50]
    return [1 if (v < low or v > high) else 0 for v in x]


def normalize(x):
    a, b = min(x), max(x)  # over ALL samples, outliers and incomplete tail included
    if a == b:
        return [0.0] * len(x)
    out = []
    for v in x:
        y = (v - a) / (b - a)
        out.append(min(1.0, max(0.0, y)))
    return out


def repair(values, mask):
    """Repairs one window using only that window, always from the ORIGINAL data."""
    healthy = [i for i, m in enumerate(mask) if not m]
    out = list(values)
    for i, m in enumerate(mask):
        if not m:
            continue
        pos = bisect.bisect_left(healthy, i)  # i is not healthy, so pos is its insertion point
        left = healthy[pos - 1] if pos > 0 else None
        right = healthy[pos] if pos < len(healthy) else None
        if left is not None and right is not None:
            out[i] = (values[left] + values[right]) / 2.0
        elif left is not None:
            out[i] = values[left]
        elif right is not None:
            out[i] = values[right]
        else:
            out[i] = 0.0
    return out


def expected_lines(rows, window):
    lines = []
    for seq, x in enumerate(rows):
        mask = outlier_mask(x)
        y = normalize(x)
        k = len(x) // window  # only full windows; the incomplete tail is dropped
        lines.append("ROW %d %d" % (seq, k))
        for j in range(k):
            lo, hi = j * window, (j + 1) * window
            chunk = repair(y[lo:hi], mask[lo:hi])
            lines.append("CHUNK %d %s" % (j, " ".join("%.6f" % v for v in chunk)))
    return lines


def main():
    if len(sys.argv) < 2:
        sys.exit("usage: reference.py input.txt [W]")
    window = int(sys.argv[2]) if len(sys.argv) > 2 else DEFAULT_W
    try:
        rows = read_rows(sys.argv[1])
    except InputError as e:
        print(e, file=sys.stderr)
        sys.exit(1)
    out = expected_lines(rows, window)
    if out:
        print("\n".join(out))


if __name__ == "__main__":
    main()