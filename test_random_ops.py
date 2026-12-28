#!/usr/bin/env python3
"""
Randomized tests for ArborDB.

Runs thousands of random commands and compares the database with a plain Python
dict after every phase. Each phase is a new process, so persistence is tested too.

Usage: python test_random_ops.py [path to ArborDB executable] ...
Default: every ArborDB*.exe in cmake-build-debug. ArborDB_tiny has very small
internal nodes and a small cache, so a few hundred rows make a deep tree.
"""

import glob
import os
import random
import re
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

TIMEOUT = 20  # seconds; a damaged tree can loop forever
ROW = re.compile(r"\((\d+), (\S+), (\S+)\)")
# (share of inserts, share of deletes); the rest are updates
PHASES = [(0.95, 0.03), (0.40, 0.40), (0.10, 0.85), (0.80, 0.10), (0.02, 0.97)]


def run(exe, db, commands, end="\n.exit\n"):
    return subprocess.run([os.path.abspath(exe), db], input="\n".join(commands) + end,
                          capture_output=True, text=True, timeout=TIMEOUT)


def rows(text):
    return [(int(i), u, e) for i, u, e in ROW.findall(text)]


def check(result, model):
    """Returns a description of the first problem, or None."""
    if result.returncode != 0:
        return f"crashed with exit code {result.returncode & 0xFFFFFFFF:#x}"
    body, _, tail = result.stdout.partition("=== Validating B-Tree ===")
    if "Tree structure is valid!" not in tail:
        return "tree invalid: " + next((l for l in tail.splitlines() if "ERROR" in l), "?")
    got = rows(tail)
    want = [(k, *model[k]) for k in sorted(model)]
    if got != want:
        lost = len(set(want) - set(got))
        extra = len(got) - len(set(got) & set(want))
        return f"select is wrong: {lost} rows lost, {extra} wrong or duplicated"
    return None


def random_ops(exe, seed, ops, key_space, tmp):
    rng = random.Random(seed)
    db = os.path.join(tmp, f"{os.path.basename(exe)}_{seed}_{ops}_{key_space}.db")
    model = {}
    for number, (p_insert, p_delete) in enumerate(PHASES):
        commands, expected = [], []
        for _ in range(ops):
            key, x = rng.randint(0, key_space), rng.random()
            row = (f"u{rng.randint(0, 9999)}", f"e{rng.randint(0, 9999)}@x")
            if x < p_insert:
                commands.append(f"insert {key} {row[0]} {row[1]}")
                model.setdefault(key, row)
            elif x < p_insert + p_delete:
                commands.append(f"delete {key}")
                model.pop(key, None)
            else:
                commands.append(f"update {key} {row[0]} {row[1]}")
                if key in model:
                    model[key] = row
            if rng.random() < 0.05:
                probe = rng.randint(0, key_space)
                commands.append(f"find {probe}")
                expected += [(probe, *model[probe])] if probe in model else []
                low = rng.randint(0, key_space)
                commands.append(f"range {low} {low + 20}")
                expected += [(k, *model[k]) for k in range(low, low + 21) if k in model]
        result = run(exe, db, commands + [".validate", "select"])
        problem = check(result, model)
        if problem is None and rows(result.stdout.partition("=== Validating")[0]) != expected:
            problem = "find or range returned wrong rows"
        if problem:
            return f"seed {seed}, phase {number + 1}: {problem}"
    return None


def many_inserts(exe, order, count, tmp):
    keys = list(range(count))
    if order == "descending":
        keys.reverse()
    elif order == "random":
        random.Random(1).shuffle(keys)
    db = os.path.join(tmp, f"{os.path.basename(exe)}_{order}.db")
    model = {k: (f"u{k}", f"e{k}@x") for k in keys}
    problem = check(run(exe, db, [f"insert {k} u{k} e{k}@x" for k in keys] + [".validate", "select"]), model)
    if problem:
        return problem
    random.Random(2).shuffle(keys)
    problem = check(run(exe, db, [f"delete {k}" for k in keys] + [".validate", "select"]), {})
    return problem and "deleting everything: " + problem


def end_of_input(exe, tmp):
    """Input that ends without .exit must still save the data."""
    db = os.path.join(tmp, f"{os.path.basename(exe)}_eof.db")
    try:
        subprocess.run([os.path.abspath(exe), db], input="insert 1 a a@x\n", stdout=subprocess.DEVNULL,
                       text=True, timeout=5)
    except subprocess.TimeoutExpired:
        return "never stops when input ends"
    return None if rows(run(exe, db, ["select"]).stdout) == [(1, "a", "a@x")] else "row not saved"


def long_strings(exe, tmp):
    """Too-long values must be refused, not cut and spilled into the next column."""
    db = os.path.join(tmp, f"{os.path.basename(exe)}_long.db")
    out = run(exe, db, [f"insert 1 {'a' * 33} e@x", f"insert 2 u {'e' * 256}",
                        f"insert 3 {'a' * 32} {'e' * 255}", "select"]).stdout
    return None if rows(out) == [(3, "a" * 32, "e" * 255)] else f"stored {rows(out)}"[:90]


def main():
    exes = sys.argv[1:] or sorted(glob.glob("cmake-build-debug/ArborDB*.exe"))
    if not exes:
        sys.exit("Build ArborDB first, or pass the path to the executable.")
    failed = total = 0
    with tempfile.TemporaryDirectory() as tmp, ThreadPoolExecutor(4) as pool:
        jobs = []
        for exe in exes:
            name = os.path.basename(exe)
            for seed in range(20):
                jobs.append((f"{name}: 600 ops/phase, seed {seed}", pool.submit(random_ops, exe, seed, 600, 400, tmp)))
            for seed in range(4):
                jobs.append((f"{name}: 6000 ops/phase, seed {seed}", pool.submit(random_ops, exe, seed, 6000, 9000, tmp)))
            for order in ("ascending", "descending", "random"):
                jobs.append((f"{name}: 10000 inserts then deletes, {order}", pool.submit(many_inserts, exe, order, 10000, tmp)))
            jobs.append((f"{name}: input ends without .exit", pool.submit(end_of_input, exe, tmp)))
            jobs.append((f"{name}: too-long strings", pool.submit(long_strings, exe, tmp)))
        for title, job in jobs:
            total += 1
            try:
                problem = job.result()
            except subprocess.TimeoutExpired:
                problem = "hung"
            failed += problem is not None
            print(f"{'FAIL' if problem else 'ok  '} {title}{': ' + problem if problem else ''}", flush=True)
    print(f"\n{total - failed}/{total} passed")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
