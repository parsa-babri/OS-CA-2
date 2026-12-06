# OS Project 2 — multi-process audio-sample pipeline
 
`main` forks three sibling stages connected by pipes: **Stage 1** (percentile outlier marking) → **Stage 2** (min-max normalisation) → **Stage 3** (one worker process per full window repairs the marked samples). `main` writes the result rows to `output.txt`.
 
## Build
 
```
make            # builds ./os_project2  (C++17, g++, -Wall -Wextra -Wpedantic)
make clean
```
 
## Run
 
```
./os_project2 input.txt [W [C]]
```
 
| argument | meaning | default | allowed |
|---|---|---|---|
| `input.txt` | input file, one recording per line | required | any readable path |
| `W` | window size (samples per window) | 44100 | integer 2 … 44100 |
| `C` | max workers running at once | 4 | integer 1 … 4 |
 
Examples: `./os_project2 input.txt` and `./os_project2 input.txt 10000 2`.
Success is silent and exit code 0; the result is in `output.txt`. On any error a message goes to stderr, the exit code is non-zero (2 = bad arguments) and an existing `output.txt` is left untouched (the result is written to a temp file in the current directory and renamed only on success).
 
## Test
 
```
make test       # unit tests (protocol, numeric) + end-to-end suite (tests/run_tests.py)
```
 
The end-to-end suite compares the program with an independent Python reference (`tests/reference.py`), and also checks large rows (100 000 samples), the worker cap, fault injection in workers (separate test-only binaries), killed stages, no zombies, and that a failed run keeps the old `output.txt`. It needs `python3`.
 
## Experiments
 
`experiments/fork.cpp`, `eof.cpp`, `wait.cpp` are small standalone programs (see `LEARNING.md`). Build and run, e.g.: `g++ -std=c++17 -o /tmp/eof experiments/eof.cpp && timeout 10 /tmp/eof A`.
 
## Limitations
 
- Rows: at most 100 000 samples; values must be finite with |v| ≤ 1e100. Bad tokens, too many samples or a malformed file are reported as errors (non-zero exit).
- Lines ending in CRLF are accepted (`\r` is treated as whitespace); this is not covered by the reference test.
- Blank lines are skipped; an empty input gives an empty `output.txt` and exit 0.
- A trailing partial window (fewer than W samples) is not repaired or output, as specified.
- Very small W with a large input (e.g. `W=2` on `input.txt`) creates one process per window (~160 000) and is slow.
- If the program is killed by an external signal (Ctrl+C), a leftover `output.txt.tmp.*` may remain and can be deleted by hand.
- Disk-full and `fsync` failures are handled in code (run is reported as failed) but were not simulated in the tests.
 