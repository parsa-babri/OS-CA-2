#!/usr/bin/env python3
"""End-to-end tests for OS Project 2 (run by `make test`).

Every run of the program:
  * is started in its own session/process group and has a timeout (hang detection);
  * must leave no live process and no unreaped zombie behind (this script becomes a
    "child subreaper", so orphans of a run are re-parented to it and can be seen);
  * must write nothing to stdout.

The expected output comes from tests/reference.py, an independent implementation.
Exit status is non-zero if any test fails.
"""
import argparse
import ctypes
import os
import random
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import reference as ref  # noqa: E402

TOLERANCE = 1e-6
VALUE_RE = re.compile(r"-?\d+\.\d{6}")
SENTINEL = "SENTINEL: previous output.txt, must survive a failed run\n"

# ---------------------------------------------------------------- /proc helpers


def become_subreaper():
    try:
        libc = ctypes.CDLL(None, use_errno=True)
        return libc.prctl(36, 1, 0, 0, 0) == 0  # PR_SET_CHILD_SUBREAPER
    except Exception:
        return False


def proc_stat(pid):
    try:
        with open("/proc/%d/stat" % pid) as f:
            s = f.read()
    except OSError:
        return None
    rest = s[s.rindex(")") + 2:].split()
    return {"state": rest[0], "ppid": int(rest[1]), "pgrp": int(rest[2]), "start": int(rest[19])}


def all_pids():
    return [int(d) for d in os.listdir("/proc") if d.isdigit()]


def group_members(pgid):
    out = []
    for pid in all_pids():
        st = proc_stat(pid)
        if st and st["pgrp"] == pgid:
            out.append((pid, st))
    return out


def stage_order(kids):
    """Stage 1, 2, 3 in fork order. The start time has only 10 ms resolution and the
    three Stages are forked within the same tick, so the pid breaks the tie."""
    return sorted(kids, key=lambda k: (k[1]["start"], k[0]))


def children_of(pid):
    try:  # fast path (needs CONFIG_PROC_CHILDREN); falls back to scanning /proc
        with open("/proc/%d/task/%d/children" % (pid, pid)) as f:
            kids = [int(x) for x in f.read().split()]
        out = []
        for k in kids:
            st = proc_stat(k)
            if st:
                out.append((k, st))
        return out
    except OSError:
        pass
    out = []
    for p in all_pids():
        st = proc_stat(p)
        if st and st["ppid"] == pid:
            out.append((p, st))
    return out


# ---------------------------------------------------------------- running the program


class Result:
    def __init__(self):
        self.rc = None
        self.out = b""
        self.err = b""
        self.timed_out = False
        self.leftovers = []
        self.max_workers = 0
        self.acted = False

    @property
    def stderr(self):
        return self.err.decode("utf-8", "replace")


SUBREAPER = False
MAX_TIMEOUT = 120  # upper bound for every run (see --max-timeout)


def run_program(binary, args, cwd, timeout=30, monitor=False, action=None, allow_orphans=False):
    res = Result()
    timeout = min(timeout, MAX_TIMEOUT)
    p = subprocess.Popen([binary] + args, cwd=cwd, stdout=subprocess.PIPE,
                         stderr=subprocess.PIPE, start_new_session=True)
    pgid = p.pid
    stop = threading.Event()
    threads = []

    def monitor_loop():
        stage3 = None
        while not stop.is_set():
            if stage3 is None:
                kids = children_of(p.pid)
                if len(kids) >= 3:
                    stage3 = stage_order(kids)[2][0]  # forked last
            else:
                res.max_workers = max(res.max_workers, len(children_of(stage3)))

    def action_loop():
        try:
            res.acted = bool(action(p))
        except Exception:
            res.acted = False

    if monitor:
        threads.append(threading.Thread(target=monitor_loop, daemon=True))
    if action:
        threads.append(threading.Thread(target=action_loop, daemon=True))
    for t in threads:
        t.start()
    try:
        res.out, res.err = p.communicate(timeout=timeout)
    except subprocess.TimeoutExpired:
        res.timed_out = True
        try:
            os.killpg(pgid, signal.SIGKILL)
        except OSError:
            pass
        res.out, res.err = p.communicate()
    stop.set()
    for t in threads:
        t.join(timeout=2)
    res.rc = p.returncode

    # Leftovers: wait a little for orphans (only after an external kill) to finish.
    deadline = time.time() + (3.0 if allow_orphans else 0.3)
    while True:
        alive = [(pid, st) for pid, st in group_members(pgid) if st["state"] != "Z"]
        if not alive or time.time() > deadline:
            break
        time.sleep(0.02)
    for pid, st in group_members(pgid):
        if st["state"] != "Z":
            res.leftovers.append("process %d still alive" % pid)
        elif st["ppid"] == os.getpid() and not allow_orphans:
            res.leftovers.append("zombie %d (never reaped by the program)" % pid)
    try:
        os.killpg(pgid, signal.SIGKILL)
    except OSError:
        pass
    if SUBREAPER:  # reap whatever was re-parented to us
        for pid, st in group_members(pgid):
            if st["ppid"] == os.getpid():
                try:
                    os.waitpid(pid, 0)
                except OSError:
                    pass
    return res


# ---------------------------------------------------------------- output comparison


def compare_output(actual, expected_lines):
    """Exact structure and 6-digit format; values within 1e-6 of the reference."""
    problems = []
    if not expected_lines:
        if actual != "":
            problems.append("output.txt should be empty but has %d bytes" % len(actual))
        return problems
    if not actual.endswith("\n"):
        problems.append("output.txt does not end with a newline")
    lines = actual.split("\n")
    if lines and lines[-1] == "":
        lines.pop()
    if len(lines) != len(expected_lines):
        problems.append("expected %d records, got %d" % (len(expected_lines), len(lines)))
        return problems
    for i, (a, e) in enumerate(zip(lines, expected_lines), start=1):
        if e.startswith("ROW"):
            if a != e:
                problems.append("line %d: expected %r, got %r" % (i, e, a[:80]))
        else:
            ta, te = a.split(" "), e.split(" ")
            if len(ta) != len(te):
                problems.append("line %d: CHUNK has %d values, expected %d" % (i, len(ta) - 2, len(te) - 2))
            elif ta[0] != "CHUNK" or ta[1] != te[1]:
                problems.append("line %d: bad CHUNK header %r" % (i, " ".join(ta[:2])))
            else:
                for j, (x, y) in enumerate(zip(ta[2:], te[2:])):
                    if not VALUE_RE.fullmatch(x):
                        problems.append("line %d value %d: %r is not a 6-digit number" % (i, j, x))
                        break
                    if abs(float(x) - float(y)) > TOLERANCE + 1e-12:
                        problems.append("line %d value %d: got %s, expected %s" % (i, j, x, y))
                        break
        if len(problems) >= 5:
            break
    return problems


#  test framework

TESTS = []


def test(group, name):
    def deco(fn):
        TESTS.append((group, name, fn))
        return fn
    return deco


class Ctx:
    def __init__(self, binary, fault_dir):
        self.binary = os.path.abspath(binary)
        self.fault_dir = os.path.abspath(fault_dir) if fault_dir else None
        self.dir = tempfile.mkdtemp(prefix="os_p2_test_")

    def cleanup(self):
        shutil.rmtree(self.dir, ignore_errors=True)

    def path(self, name):
        return os.path.join(self.dir, name)

    def write(self, name, text):
        with open(self.path(name), "wb") as f:
            f.write(text if isinstance(text, bytes) else text.encode("latin-1"))
        return self.path(name)

    def output(self):
        p = self.path("output.txt")
        if not os.path.exists(p):
            return None
        with open(p, "r", newline="") as f:
            return f.read()

    def temp_files(self):
        return [n for n in os.listdir(self.dir) if n.startswith("output.txt.tmp")]

    def fresh_dir(self):
        shutil.rmtree(self.dir, ignore_errors=True)
        os.makedirs(self.dir)


def basic_checks(ctx, res):
    problems = []
    if res.timed_out:
        problems.append("TIMEOUT: the program hung")
    if res.out:
        problems.append("something was written to stdout (%d bytes)" % len(res.out))
    if ctx.temp_files():
        problems.append("temporary file left behind: %s" % ctx.temp_files())
    problems += res.leftovers
    return problems


def args_for(name, w, c):
    args = [name]
    if c is not None and w is None:
        w = ref.DEFAULT_W  # C is the third argument, so W must be given
    if w is not None:
        args.append(str(w))
    if c is not None:
        args.append(str(c))
    return args


def check_success(ctx, text, w=None, c=None, timeout=60, binary=None):
    ctx.fresh_dir()
    ctx.write("in.txt", text)
    res = run_program(binary or ctx.binary, args_for("in.txt", w, c), ctx.dir, timeout)
    problems = basic_checks(ctx, res)
    if res.rc != 0:
        problems.append("expected exit status 0, got %s; stderr: %s" % (res.rc, res.stderr[:200]))
    out = ctx.output()
    if out is None:
        problems.append("output.txt was not created")
    else:
        rows = ref.read_rows(ctx.path("in.txt"))
        problems += compare_output(out, ref.expected_lines(rows, w or ref.DEFAULT_W))
    return problems


def check_failure(ctx, text, w=None, c=None, line=None, args=None, binary=None, timeout=60,
                  keep_dir=False, setup=None):
    """The run must fail cleanly; run once with and once without a previous output.txt."""
    problems = []
    for previous in (True, False):
        if not keep_dir:
            ctx.fresh_dir()
        if text is not None:
            ctx.write("in.txt", text)
        if setup:
            setup(ctx)
        if previous:
            ctx.write("output.txt", SENTINEL)
        res = run_program(binary or ctx.binary, args if args is not None else args_for("in.txt", w, c),
                          ctx.dir, timeout)
        tag = "[with old output.txt] " if previous else "[no old output.txt] "
        for p in basic_checks(ctx, res):
            problems.append(tag + p)
        if res.rc == 0:
            problems.append(tag + "expected a non-zero exit status")
        if not res.err.strip():
            problems.append(tag + "no error message on stderr")
        if line is not None and ("line %d" % line) not in res.stderr:
            problems.append(tag + "message does not name physical line %d: %r" % (line, res.stderr[:120]))
        out = ctx.output()
        if previous and out != SENTINEL:
            problems.append(tag + "the previous output.txt was modified")
        if not previous and out is not None:
            problems.append(tag + "output.txt was created by a failed run")
    return problems


# ---------------------------------------------------------------- input generators


def fmt(v):
    return repr(v)


def gen_row(rng, n, spikes=0.0, lo=-5.0, hi=5.0):
    x = [rng.uniform(lo, hi) for _ in range(n)]
    if spikes and n:
        for i in rng.sample(range(n), max(1, int(n * spikes))):
            x[i] *= rng.choice([50, -50, 1000, -1000])
    return x


def to_text(rows):
    return "".join(" ".join(fmt(v) for v in r) + "\n" for r in rows)


def ints_text(vals):
    return " ".join(str(v) for v in vals) + "\n"


# ================================================================ GROUP 1: valid / invalid input
G1 = "G1 input"


@test(G1, "empty file gives a successful empty output")
def _(ctx):
    return check_success(ctx, "")


@test(G1, "only blank / whitespace lines give a successful empty output")
def _(ctx):
    return check_success(ctx, "\n  \n\t \n\n")


@test(G1, "valid numeric formats (sign, fraction, exponent, '5.', '.5')")
def _(ctx):
    return check_success(ctx, "-0.5 1.2e-3 .5 5. +3 1E2 0 -0 2e+1 -3.E-2\n", w=2)


@test(G1, "tabs, repeated spaces, blank lines between rows, no final newline")
def _(ctx):
    return check_success(ctx, "  1 \t 2   3\n\n\t\n4\t5 6 7  \n\n8 9 10", w=2)


@test(G1, "maximum magnitude 1e100 is accepted")
def _(ctx):
    return check_success(ctx, "1e100 -1e100 0 5 1e99 -1e99\n", w=3)


BAD_TOKENS = ["12abc", "0x10", "NaN", "nan", "Infinity", "inf", "-inf", "1e", "1e+", ".", "+", "-",
              "--1", "1.2.3", "1,5", "1e5.5", "1_000", "e5", "0x", "1e-", "\xd9\xa3"]
for _tok in BAD_TOKENS:
    def _make(tok):
        @test(G1, "invalid token %r is rejected with its physical line number" % tok)
        def _(ctx):
            return check_failure(ctx, "1 2 3\n\n   \n4 5 %s 6\n7 8\n" % tok, line=4)
    _make(_tok)

for _tok, _why in [("1e101", "above 1e100"), ("-1.0000000001e100", "below -1e100"),
                   ("1e999", "overflow"), ("-1e999", "negative overflow"), ("1e-999", "underflow")]:
    def _make2(tok, why):
        @test(G1, "%s (%s) is rejected" % (tok, why))
        def _(ctx):
            return check_failure(ctx, "1 2\n3 %s\n" % tok, line=2)
    _make2(_tok, _why)


@test(G1, "more than 100000 samples in one line is rejected")
def _(ctx):
    return check_failure(ctx, "1 2\n" + " ".join(["1"] * 100001) + "\n", line=2)


@test(G1, "missing input file")
def _(ctx):
    return check_failure(ctx, None, args=["does_not_exist.txt"])


@test(G1, "input path is a directory")
def _(ctx):
    return check_failure(ctx, None, args=["adir"], setup=lambda c: os.mkdir(c.path("adir")))


@test(G1, "unreadable input file")
def _(ctx):
    if os.geteuid() == 0:
        return ["SKIP: running as root, permissions are not enforced"]
    def setup(c):
        c.write("secret.txt", "1 2 3\n")
        os.chmod(c.path("secret.txt"), 0)
    return check_failure(ctx, None, args=["secret.txt"], setup=setup)


BAD_ARGS = [[], [""], ["in.txt", "1"], ["in.txt", "44101"], ["in.txt", "4.5"], ["in.txt", "+4"],
            ["in.txt", "-4"], ["in.txt", "abc"], ["in.txt", ""], ["in.txt", " 4"], ["in.txt", "0x10"],
            ["in.txt", "99999999999999999999"], ["in.txt", "4", "0"], ["in.txt", "4", "5"],
            ["in.txt", "4", "2.0"], ["in.txt", "4", "x"], ["in.txt", "4", "2", "1"]]
for _a in BAD_ARGS:
    def _make3(a):
        @test(G1, "invalid arguments %r are rejected" % (a,))
        def _(ctx):
            return check_failure(ctx, "1 2 3 4\n", args=a)
    _make3(_a)


@test(G1, "boundary arguments W=2, W=44100, C=1, C=4 and optional arguments")
def _(ctx):
    rng = random.Random(1)
    text = to_text([gen_row(rng, 30)])
    p = []
    for w, c in [(2, 1), (2, 4), (44100, 1), (44100, 4), (5, None), (None, None)]:
        p += ["W=%s C=%s: %s" % (w, c, x) for x in check_success(ctx, text, w=w, c=c)]
    return p


# ================================================================ GROUP 2: outlier detection
G2 = "G2 outliers"


def outlier_case(values, w=None):
    def fn(ctx):
        return check_success(ctx, ints_text(values), w=w or max(2, len(values)))
    return fn


for _n in (1, 49, 50, 51, 100):
    def _make4(n):
        vals = list(range(n))
        @test(G2, "n=%d, values 0..%d" % (n, n - 1))
        def _(ctx):
            return outlier_case(vals)(ctx)
    _make4(_n)


@test(G2, "n=49 with an extreme value: n < 50 never has outliers")
def _(ctx):
    return outlier_case([0] * 48 + [10 ** 9])(ctx)


@test(G2, "n=50 with extreme values at both ends: thresholds are s[0] and s[49]")
def _(ctx):
    return outlier_case([-10 ** 9] + list(range(48)) + [10 ** 9])(ctx)


@test(G2, "shuffled 0..99: positions and order are preserved")
def _(ctx):
    v = list(range(100))
    random.Random(5).shuffle(v)
    return outlier_case(v)(ctx)


@test(G2, "ties: equality with a threshold is NOT an outlier")
def _(ctx):
    p = outlier_case([7] * 100)(ctx)
    p += outlier_case([0] * 3 + list(range(97)))(ctx)
    p += outlier_case([5] * 60 + [1, 9])(ctx)
    return p


@test(G2, "many sizes around the index formulas")
def _(ctx):
    p = []
    rng = random.Random(11)
    for n in (99, 101, 149, 150, 151, 199, 200, 201, 250, 1000):
        x = gen_row(rng, n, spikes=0.05)
        p += ["n=%d: %s" % (n, m) for m in check_success(ctx, to_text([x]), w=n)]
    return p


# ================================================================ GROUP 3: normalization
G3 = "G3 normalization"


@test(G3, "constant arrays become all zeros (n < 50 and n >= 50)")
def _(ctx):
    return check_success(ctx, "5 5 5 5 5 5 5 5\n" + ints_text([-3] * 80) + "0 0 0\n", w=4)


@test(G3, "outliers take part in min and max")
def _(ctx):
    x = [float(i % 7) for i in range(100)]
    x[10], x[60] = 1e100, -1e100
    return check_success(ctx, to_text([x]), w=10)


@test(G3, "the incomplete tail takes part in min and max")
def _(ctx):
    p = check_success(ctx, ints_text(list(range(10)) + [1000, 3, 3]), w=10)
    p += check_success(ctx, ints_text(list(range(10)) + [-500, 3, 3]), w=10)
    return p


@test(G3, "negative, mixed and huge-range values")
def _(ctx):
    rng = random.Random(3)
    rows = [gen_row(rng, 40, lo=-1e50, hi=1e50), gen_row(rng, 64, lo=-1e-7, hi=1e-7),
            gen_row(rng, 33, lo=-100, hi=-90)]
    return check_success(ctx, to_text(rows), w=8)


# ================================================================ GROUP 4: window boundaries
G4 = "G4 windows"


@test(G4, "n = W-1, W, W+1, 2W-1, 2W, 2W+1, 3W for W=10 (K = 0,1,1,1,2,2,3)")
def _(ctx):
    rng = random.Random(21)
    rows = [gen_row(rng, n) for n in (9, 10, 11, 19, 20, 21, 30)]
    return check_success(ctx, to_text(rows), w=10)


@test(G4, "W=2 and W=3 with tiny rows, including n=1 (K=0, no worker)")
def _(ctx):
    rng = random.Random(22)
    p = check_success(ctx, to_text([gen_row(rng, n) for n in (1, 2, 3, 4, 5)]), w=2)
    p += check_success(ctx, to_text([gen_row(rng, n) for n in (1, 2, 3, 5, 6, 7)]), w=3)
    return p


@test(G4, "default W=44100: rows shorter than a window give ROW with zero chunks")
def _(ctx):
    rng = random.Random(23)
    rows = [gen_row(rng, 1), gen_row(rng, 40000), gen_row(rng, 44099)]
    return check_success(ctx, to_text(rows))


@test(G4, "rows with and without windows are interleaved in order")
def _(ctx):
    rng = random.Random(24)
    sizes = [3, 40, 7, 5, 100, 1, 41, 80, 2]
    return check_success(ctx, to_text([gen_row(rng, n, spikes=0.05) for n in sizes]), w=20)


# ================================================================ GROUP 5: outlier repair
G5 = "G5 repair"


@test(G5, "consecutive outliers in the middle and at window edges")
def _(ctx):
    rng = random.Random(31)
    x = [rng.uniform(0, 1) for _ in range(200)]
    for i in (50, 51, 52):
        x[i] = 1e6 + i
    for i in (19, 20, 21):  # straddle the boundary between window 0 and window 1 (W=20)
        x[i] = -1e6 - i
    return check_success(ctx, to_text([x]), w=20)


@test(G5, "0..999: whole windows of outliers (no healthy sample -> 0) and one-sided repair")
def _(ctx):
    return check_success(ctx, ints_text(range(1000)), w=10)


@test(G5, "a repaired value is never used as a neighbour of the next outlier")
def _(ctx):
    x = [0.1] + [9.0] * 5 + [0.5] + [0.2] * 60
    x += [0.3] * 3
    return check_success(ctx, to_text([x]), w=len(x))


@test(G5, "neighbours of another window are never used")
def _(ctx):
    x = [float(i) for i in range(100)]
    x[0], x[99] = -1e6, 1e6
    return check_success(ctx, to_text([x]), w=2)  # window [0,1]: only 1 healthy; window [98,99]


@test(G5, "random fuzz: 40 files, random sizes, W and C")
def _(ctx):
    rng = random.Random(2024)
    p = []
    for k in range(40):
        rows = [gen_row(rng, rng.randint(1, 400), spikes=rng.choice([0, 0.02, 0.1, 0.4]))
                for _ in range(rng.randint(1, 4))]
        w, c = rng.randint(2, 60), rng.randint(1, 4)
        p += ["fuzz %d (W=%d C=%d): %s" % (k, w, c, m) for m in check_success(ctx, to_text(rows), w=w, c=c)]
        if len(p) > 5:
            break
    return p


# ================================================================ GROUP 6: workers
G6 = "G6 workers"


@test(G6, "100 windows per row with C = 1, 2, 3, 4: results stay in window order")
def _(ctx):
    rng = random.Random(41)
    text = to_text([gen_row(rng, 200, spikes=0.05), gen_row(rng, 205, spikes=0.05)])
    p = []
    for c in (1, 2, 3, 4):
        p += ["C=%d: %s" % (c, m) for m in check_success(ctx, text, w=2, c=c)]
    return p


@test(G6, "30 rows with many windows each keep row and chunk order")
def _(ctx):
    rng = random.Random(42)
    return check_success(ctx, to_text([gen_row(rng, rng.randint(50, 600), 0.04) for _ in range(30)]), w=7, c=3)


@test(G6, "never more than C workers alive at once (and real concurrency for C>1)")
def _(ctx):
    rng = random.Random(43)
    text = to_text([gen_row(rng, 100000, 0.01)])
    p = []
    for c in (1, 2, 4):
        ctx.fresh_dir()
        ctx.write("in.txt", text)
        best = 0
        for _ in range(3):  # sampling can miss short moments, so retry for C>1
            res = run_program(ctx.binary, ["in.txt", "20", str(c)], ctx.dir, 60, monitor=True)
            p += ["C=%d: %s" % (c, m) for m in basic_checks(ctx, res)]
            if res.rc != 0:
                p.append("C=%d: exit status %s" % (c, res.rc))
                break
            best = max(best, res.max_workers)
            if res.max_workers > c:
                p.append("C=%d: saw %d workers alive at once" % (c, res.max_workers))
                break
            if c == 1 or best >= 2:
                break
        if c > 1 and best < 2:
            p.append("C=%d: never saw 2 workers running together" % c)
    return p


# ================================================================ GROUP 7: large data
G7 = "G7 large"


@test(G7, "one row of exactly 100000 samples, default W (2 windows)")
def _(ctx):
    rng = random.Random(51)
    return check_success(ctx, to_text([gen_row(rng, 100000, 0.02)]))


@test(G7, "answers larger than the pipe capacity (88200 samples, W=44100), C=1 and C=4")
def _(ctx):
    rng = random.Random(52)
    text = to_text([gen_row(rng, 88200, 0.02), gen_row(rng, 100000, 0.02)])
    return check_success(ctx, text, c=1) + check_success(ctx, text, c=4)


@test(G7, "n = 44099, 44100, 44101, 88199, 88200 with W=44100")
def _(ctx):
    rng = random.Random(53)
    return check_success(ctx, to_text([gen_row(rng, n, 0.01) for n in (44099, 44100, 44101, 88199, 88200)]))


@test(G7, "three rows of 100000 samples with W=1000, C=3; extreme magnitudes")
def _(ctx):
    rng = random.Random(54)
    rows = [gen_row(rng, 100000, 0.01) for _ in range(2)]
    rows.append(gen_row(rng, 100000, 0.01, lo=-1e96, hi=1e96))
    return check_success(ctx, to_text(rows), w=1000, c=3)

@test(G7, "the provided input.txt (when present next to the Makefile) matches the reference")
def _(ctx):
    src = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "input.txt")
    if not os.path.exists(src):
        return ["SKIP: no input.txt next to the Makefile"]
    with open(src, "rb") as f:
        text = f.read()
    p = []
    for w, c in [(None, None), (None, 2), (10000, 2), (1000, 4), (100, 3)]:
        p += ["W=%s C=%s: %s" % (w, c, m) for m in check_success(ctx, text, w=w, c=c)]
    return p
# ================================================================ GROUP 8: failures and safe output
G8 = "G8 failure"


@test(G8, "bad token after many valid rows: old output.txt kept, no leftovers")
def _(ctx):
    rng = random.Random(61)
    rows = [gen_row(rng, 3000, 0.02) for _ in range(20)]
    text = to_text(rows) + "1 2 oops\n"
    return check_failure(ctx, text, w=100, c=2, line=21)


@test(G8, "missing file keeps the old output.txt (no output.txt if there was none)")
def _(ctx):
    return check_failure(ctx, None, args=["missing.txt"])


def fault_binary(ctx, kind):
    if not ctx.fault_dir:
        return None
    b = os.path.join(ctx.fault_dir, "os_project2_fault%d" % kind)
    return b if os.path.exists(b) else None


FAULTS = {1: "worker exits with status 3", 2: "worker sends a truncated answer",
          3: "worker exits 0 without any answer"}
for _k, _d in FAULTS.items():
    def _make5(k, d):
        @test(G8, "worker failure: %s" % d)
        def _(ctx):
            b = fault_binary(ctx, k)
            if not b:
                return ["SKIP: no fault-injection binary (make test builds them)"]
            rng = random.Random(70 + k)
            small = to_text([gen_row(rng, 100, 0.05), gen_row(rng, 120, 0.05)])
            big = to_text([gen_row(rng, 88200, 0.01)])
            p = check_failure(ctx, small, w=10, c=2, binary=b)
            p += check_failure(ctx, small, w=2, c=4, binary=b)
            p += check_failure(ctx, big, w=44100, c=2, binary=b)  # answers larger than the pipe
            return p
    _make5(_k, _d)


def make_big_input(ctx):
    path = os.path.join(ctx.dir, "..", "os_p2_big_multi.txt")
    path = os.path.abspath(path)
    if not os.path.exists(path):
        rng = random.Random(80)
        with open(path, "w") as f:
            for _ in range(80):
                f.write(" ".join("%.4f" % rng.random() for _ in range(100000)) + "\n")
    return path


def kill_stage_case(ctx, which, name):
    """Kills Stage `which` (0,1,2) while the program is busy; retries if it was too late."""
    big = make_big_input(ctx)
    problems = []
    for attempt in range(4):
        ctx.fresh_dir()
        shutil.copy(big, ctx.path("in.txt"))
        ctx.write("output.txt", SENTINEL)

        def action(p):
            deadline = time.time() + 5
            kids = []
            while time.time() < deadline:
                kids = children_of(p.pid)
                if len(kids) >= 3:
                    break
                time.sleep(0.005)
            time.sleep(0.4)
            kids = stage_order(children_of(p.pid))
            if len(kids) < 3:
                return False
            pid, st = kids[which]
            if st["state"] == "Z":
                return False  # already finished: killing it would test nothing
            os.kill(pid, signal.SIGKILL)
            return True

        res = run_program(ctx.binary, ["in.txt", "1000", "4"], ctx.dir, 90, action=action, allow_orphans=True)
        if not res.acted:
            continue  # too early or too late, try again
        for pr in basic_checks(ctx, res):
            problems.append(pr)
        if res.rc == 0:
            problems.append("exit status 0 although %s was killed" % name)
        if ctx.output() != SENTINEL:
            problems.append("the previous output.txt was modified")
        return problems
    return ["SKIP: could not kill %s while it was running (machine too fast?)" % name]


for _i, _n in enumerate(("Stage 1", "Stage 2", "Stage 3")):
    def _make6(i, n):
        @test(G8, "%s killed with SIGKILL in the middle of the run" % n)
        def _(ctx):
            return kill_stage_case(ctx, i, n)
    _make6(_i, _n)


@test(G8, "output.txt cannot be replaced (it is a directory): clean failure, directory intact")
def _(ctx):
    def setup(c):
        os.mkdir(c.path("output.txt"))
        open(c.path("output.txt/keep"), "w").close()
    ctx.fresh_dir()
    ctx.write("in.txt", "1 2 3 4\n")
    setup(ctx)
    res = run_program(ctx.binary, ["in.txt", "2", "2"], ctx.dir, 30)
    p = basic_checks(ctx, res)
    if res.rc == 0:
        p.append("expected a non-zero exit status")
    if not os.path.isfile(ctx.path("output.txt/keep")):
        p.append("the existing directory output.txt was damaged")
    return p


@test(G8, "temporary output file cannot be created: clean failure, no hang")
def _(ctx):
    ctx.fresh_dir()
    inp = ctx.write("in.txt", "1 2 3 4\n")
    res = run_program(ctx.binary, [inp, "2", "2"], "/proc", 30)  # /proc is never writable
    p = []
    if res.timed_out:
        p.append("TIMEOUT: the program hung")
    if res.rc == 0:
        p.append("expected a non-zero exit status")
    if res.out:
        p.append("something was written to stdout")
    return p + res.leftovers


@test(G8, "a successful run after a failed one replaces the old output.txt")
def _(ctx):
    ctx.fresh_dir()
    ctx.write("bad.txt", "1 2 x\n")
    ctx.write("good.txt", "1 2 3 4\n")
    ctx.write("output.txt", SENTINEL)
    r1 = run_program(ctx.binary, ["bad.txt", "2"], ctx.dir, 30)
    p = basic_checks(ctx, r1)
    if r1.rc == 0 or ctx.output() != SENTINEL:
        p.append("failed run: wrong status or output.txt modified")
    r2 = run_program(ctx.binary, ["good.txt", "2"], ctx.dir, 30)
    p += basic_checks(ctx, r2)
    if r2.rc != 0:
        p.append("good run failed: %s" % r2.stderr[:100])
    out = ctx.output()
    if out is None or out == SENTINEL:
        p.append("output.txt was not replaced")
    else:
        p += compare_output(out, ref.expected_lines(ref.read_rows(ctx.path("good.txt")), 2))
    return p


# ---------------------------------------------------------------- main


def main():
    global SUBREAPER, MAX_TIMEOUT
    ap = argparse.ArgumentParser()
    ap.add_argument("binary")
    ap.add_argument("--fault-dir", default=None)
    ap.add_argument("--only", default=None, help="run only tests whose group/name contains this text")
    ap.add_argument("--max-timeout", type=float, default=120, help="seconds before a run counts as hung")
    ap.add_argument("-v", "--verbose", action="store_true")
    a = ap.parse_args()
    if not os.access(a.binary, os.X_OK):
        sys.exit("error: %s is not an executable" % a.binary)
    MAX_TIMEOUT = a.max_timeout
    SUBREAPER = become_subreaper()
    if not SUBREAPER:
        print("note: could not become a subreaper; zombie detection is weaker")

    ctx = Ctx(a.binary, a.fault_dir)
    failed, skipped, passed = [], 0, 0
    per_group = {}
    t0 = time.time()
    try:
        for group, name, fn in TESTS:
            if a.only and a.only not in group + " " + name:
                continue
            t1 = time.time()
            try:
                problems = fn(ctx)
            except Exception as e:  # a crash inside a test is a failure
                problems = ["test crashed: %r" % (e,)]
            skip = [x for x in problems if x.startswith("SKIP")]
            real = [x for x in problems if not x.startswith("SKIP")]
            if real:
                status = "FAIL"
                failed.append((group, name))
                per_group.setdefault(group, [0, 0])[1] += 1
            elif skip:
                status = "SKIP"
                skipped += 1
            else:
                status = "PASS"
                passed += 1
                per_group.setdefault(group, [0, 0])[0] += 1
            if status != "PASS" or a.verbose:
                print("[%s] %s: %s  (%.1fs)" % (status, group, name, time.time() - t1))
            for x in (real or skip)[:6]:
                print("        " + x)
            sys.stdout.flush()
    finally:
        ctx.cleanup()
        try:
            os.remove(os.path.abspath(os.path.join(tempfile.gettempdir(), "os_p2_big_multi.txt")))
        except OSError:
            pass

    print("\n==== summary (%.1fs) ====" % (time.time() - t0))
    for g in sorted(per_group):
        print("  %-20s passed %d, failed %d" % (g, per_group[g][0], per_group[g][1]))
    print("  total: %d passed, %d failed, %d skipped" % (passed, len(failed), skipped))
    if passed + len(failed) + skipped == 0:
        print("error: no test matched; refusing to report success")
        sys.exit(1)
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()