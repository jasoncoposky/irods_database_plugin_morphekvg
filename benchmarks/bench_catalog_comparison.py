#!/usr/bin/env python3
"""
3-Way iRODS Catalog Benchmark Harness:
  1. Vanilla iRODS 5.1 + PostgreSQL 16 (pg16)
  2. iRODS 6 + Legacy L3KVG            (l3kvg)
  3. iRODS 6 + MorpheKVG + Dendron     (morphekvg)

Executes standardized macro workloads (imkdir, itouch / bulk iput -b -r,
ils -r, imeta add, imeta qu / iquest queries, and irm -rf cleanup) inside
the target Docker containers via stdin-piped Python workers to isolate catalog
latencies, and emits both JSON metrics and a 3-way Markdown speedup table.
"""

import argparse
import json
import os
import statistics
import subprocess
import sys
import time
import uuid

BENCHMARK_SCHEMA_KEYS = [
    "count",
    "total_ops",
    "mean",
    "mean_ms",
    "median",
    "median_ms",
    "p95",
    "p95_ms",
    "p99",
    "p99_ms",
    "stddev",
    "stddev_ms",
    "ops_per_sec",
]

CANONICAL_BACKENDS = ["pg16", "l3kvg", "morphekvg"]

BACKEND_LABELS = {
    "pg16": "Vanilla iRODS 5.1 + PG16",
    "l3kvg": "iRODS 6 + Legacy L3KVG",
    "morphekvg": "iRODS 6 + MorpheKVG + Dendron",
}

BACKEND_ALIASES = {
    "pg16": "pg16",
    "postgres": "pg16",
    "postgresql": "pg16",
    "l3kvg": "l3kvg",
    "morphekvg": "morphekvg",
    "mkvg": "morphekvg",
}

DEFAULT_BACKEND_CONTAINERS = {
    "pg16": "test-postgres-bench-irods-catalog-provider-1",
    "l3kvg": "test-l3kvg-bench-irods-catalog-provider-1",
    "morphekvg": "test-morphekvg-bench-irods-catalog-provider-1",
}

DEFAULT_CATALOG_CONTAINERS = {
    "pg16": "test-postgres-bench-catalog-1",
    "l3kvg": "test-l3kvg-bench-catalog-1",
    "morphekvg": "test-morphekvg-bench-catalog-1",
}

TIER_CONFIGS = {
    "test_small": {
        "num_objects": 10,
        "num_colls": 3,
        "depth": 2,
        "query_iterations": 5,
        "metadata_sample": 5,
        "ils_samples": 3,
    },
    "1k": {
        "num_objects": 1000,
        "num_colls": 50,
        "depth": 2,
        "query_iterations": 100,
        "metadata_sample": 20,
        "ils_samples": 5,
    },
    "10k": {
        "num_objects": 10000,
        "num_colls": 200,
        "depth": 5,
        "query_iterations": 10,
        "metadata_sample": 50,
        "ils_samples": 5,
    },
    "50k": {
        "num_objects": 50000,
        "num_colls": 1000,
        "depth": 10,
        "query_iterations": 5,
        "metadata_sample": 100,
        "ils_samples": 5,
    },
}

TIER_TIMEOUTS = {
    "test_small": 60.0,
    "1k": 900.0,
    "10k": 7200.0,
    "50k": 28800.0,
}


def compute_statistics(durations, num_ops=None, unit="s"):
    """
    Computes statistical metrics over an array of operation durations.
    Supports durations in seconds (unit="s"), milliseconds (unit="ms"),
    or nanoseconds (unit="ns").
    """
    if unit not in ("s", "ns", "ms"):
        raise ValueError(f"Unsupported unit '{unit}'")

    if num_ops is None:
        num_ops = len(durations) if durations else 0

    if not durations:
        return {
            "count": 0,
            "total_ops": num_ops,
            "mean": 0.0,
            "mean_ms": 0.0,
            "median": 0.0,
            "median_ms": 0.0,
            "p95": 0.0,
            "p95_ms": 0.0,
            "p99": 0.0,
            "p99_ms": 0.0,
            "stddev": 0.0,
            "stddev_ms": 0.0,
            "ops_per_sec": 0.0,
        }

    if unit == "ns":
        sorted_ms = sorted(float(d) / 1_000_000.0 for d in durations)
        total_time_sec = sum(durations) / 1_000_000_000.0
    elif unit == "ms":
        sorted_ms = sorted(float(d) for d in durations)
        total_time_sec = sum(durations) / 1000.0
    else:
        sorted_ms = sorted(float(d) * 1000.0 for d in durations)
        total_time_sec = sum(durations)

    n = len(sorted_ms)
    mean_ms = statistics.mean(sorted_ms)
    median_ms = statistics.median(sorted_ms)
    stddev_ms = statistics.stdev(sorted_ms) if n > 1 else 0.0

    p95_idx = max(0, min(int(round(0.95 * n + 0.5)) - 1, n - 1))
    p99_idx = max(0, min(int(round(0.99 * n + 0.5)) - 1, n - 1))
    p95_ms = sorted_ms[p95_idx]
    p99_ms = sorted_ms[p99_idx]

    ops_per_sec = (num_ops / total_time_sec) if total_time_sec > 0 else 0.0

    return {
        "count": n,
        "total_ops": num_ops,
        "mean": round(mean_ms, 6),
        "mean_ms": round(mean_ms, 6),
        "median": round(median_ms, 6),
        "median_ms": round(median_ms, 6),
        "p95": round(p95_ms, 6),
        "p95_ms": round(p95_ms, 6),
        "p99": round(p99_ms, 6),
        "p99_ms": round(p99_ms, 6),
        "stddev": round(stddev_ms, 6),
        "stddev_ms": round(stddev_ms, 6),
        "ops_per_sec": round(ops_per_sec, 2),
    }


def compute_speedup(baseline_stats, target_stats):
    """
    Computes speedup factor as baseline_latency / target_latency.
    """
    base_mean = (
        baseline_stats.get("mean_ms")
        if baseline_stats.get("mean_ms") is not None
        else baseline_stats.get("mean", 0.0)
    )
    targ_mean = (
        target_stats.get("mean_ms")
        if target_stats.get("mean_ms") is not None
        else target_stats.get("mean", 0.0)
    )
    if base_mean and targ_mean and base_mean > 0 and targ_mean > 0:
        return round(float(base_mean) / float(targ_mean), 2)
    return 1.0


def parse_backends(raw_backends):
    """
    Parses a list of backend names/aliases into canonical ordered backend IDs.
    Supports: pg16 (alias: postgres), l3kvg, morphekvg, all, both.
    """
    selected = []
    for raw in raw_backends:
        token = raw.strip().lower()
        if not token:
            continue
        if token == "all":
            for b in CANONICAL_BACKENDS:
                if b not in selected:
                    selected.append(b)
        elif token == "both":
            for b in ("pg16", "morphekvg"):
                if b not in selected:
                    selected.append(b)
        elif token in BACKEND_ALIASES:
            canon = BACKEND_ALIASES[token]
            if canon not in selected:
                selected.append(canon)
        else:
            raise ValueError(
                f"Unknown backend '{raw}'. Supported: pg16 (postgres), l3kvg, morphekvg, all, both"
            )
    if not selected:
        raise ValueError("No backends selected.")
    return selected


def run_in_container(container, cmd, as_irods=True, timeout=60.0):
    """Runs a shell command inside a Docker container."""
    if as_irods:
        full_cmd = ["docker", "exec", container, "su", "-", "irods", "-c", cmd]
    else:
        full_cmd = ["docker", "exec", container, "bash", "-c", cmd]
    try:
        res = subprocess.run(full_cmd, capture_output=True, text=True, timeout=timeout)
        return res.stdout, res.stderr, res.returncode
    except subprocess.TimeoutExpired:
        return "", f"Command timed out after {timeout}s", -1


def run_python_in_container(container, code, timeout=300.0):
    """Executes a Python script inside a Docker container under the 'irods' user."""
    full_cmd = ["docker", "exec", "-i", container, "su", "-", "irods", "-c", "python3 -"]
    try:
        res = subprocess.run(full_cmd, input=code, capture_output=True, text=True, timeout=timeout)
        return res.stdout, res.stderr, res.returncode
    except subprocess.TimeoutExpired:
        return "", f"In-container Python script timed out after {timeout}s", -1


def generate_mkdir_worker_script(base_coll, num_colls, depth):
    return f"""
import sys, time, subprocess, json

base_coll = {json.dumps(base_coll)}
num_colls = {int(num_colls)}
depth = max(1, {int(depth)})

res_base = subprocess.run(["imkdir", "-p", base_coll], capture_output=True, text=True)
if res_base.returncode != 0:
    sys.stderr.write(f"imkdir -p failed on {{base_coll}}: {{res_base.stderr}}\\n")
    sys.exit(1)

colls_by_depth = {{0: [base_coll]}}
coll_list = []
durations = []

for i in range(num_colls):
    target_parent_depth = i % depth
    while target_parent_depth not in colls_by_depth or not colls_by_depth[target_parent_depth]:
        target_parent_depth = (target_parent_depth - 1) % depth
    parent_list = colls_by_depth[target_parent_depth]
    parent = parent_list[(i // depth) % len(parent_list)]
    node_depth = target_parent_depth + 1
    coll_path = f"{{parent}}/coll_{{i}}"

    t0 = time.perf_counter_ns()
    res = subprocess.run(["imkdir", coll_path], capture_output=True, text=True)
    t1 = time.perf_counter_ns()
    if res.returncode != 0:
        sys.stderr.write(f"imkdir failed for {{coll_path}}: {{res.stderr}}\\n")
        sys.exit(1)

    durations.append(t1 - t0)
    coll_list.append(coll_path)
    colls_by_depth.setdefault(node_depth, []).append(coll_path)

print(json.dumps({{"coll_list": coll_list, "durations": durations}}))
"""


def generate_registration_worker_script(base_coll, coll_list, num_objects, bulk=None):
    use_bulk = (num_objects >= 1000) if bulk is None else bool(bulk)

    if not use_bulk:
        return f"""
import sys, time, subprocess, json

base_coll = {json.dumps(base_coll)}
coll_list = {json.dumps(coll_list)}
num_objects = {int(num_objects)}

target_colls = coll_list if coll_list else [base_coll]
obj_list = []
durations = []

for i in range(num_objects):
    target_coll = target_colls[i % len(target_colls)]
    obj_path = f"{{target_coll}}/bench_obj_{{i}}"

    t0 = time.perf_counter_ns()
    res = subprocess.run(["itouch", obj_path], capture_output=True, text=True)
    t1 = time.perf_counter_ns()
    if res.returncode != 0:
        sys.stderr.write(f"itouch failed for {{obj_path}}: {{res.stderr}}\\n")
        sys.exit(1)

    durations.append(t1 - t0)
    obj_list.append(obj_path)

print(json.dumps({{"obj_list": obj_list, "durations": durations}}))
"""

    return f"""
import sys, time, subprocess, json, os, uuid, shutil

base_coll = {json.dumps(base_coll)}
coll_list = {json.dumps(coll_list)}
num_objects = {int(num_objects)}

target_colls = coll_list if coll_list else [base_coll]
staging_dir = f"/tmp/staging_{{uuid.uuid4().hex}}"
os.makedirs(staging_dir, exist_ok=True)

obj_list = []
try:
    for i in range(num_objects):
        target_coll = target_colls[i % len(target_colls)]
        obj_name = f"bench_obj_{{i}}"
        obj_path = f"{{target_coll}}/{{obj_name}}"
        obj_list.append(obj_path)

        rel = os.path.relpath(target_coll, base_coll)
        loc_dir = staging_dir if rel == "." else os.path.join(staging_dir, rel)
        os.makedirs(loc_dir, exist_ok=True)
        loc_file = os.path.join(loc_dir, obj_name)
        open(loc_file, "wb").close()

    has_dirs = any(os.path.isdir(os.path.join(staging_dir, f)) for f in os.listdir(staging_dir))
    cmd = f"iput -b -r {{staging_dir}}/* {{base_coll}}/" if has_dirs else f"iput -b {{staging_dir}}/* {{base_coll}}/"

    t0 = time.perf_counter_ns()
    res = subprocess.run(cmd, shell=True, capture_output=True, text=True)
    t1 = time.perf_counter_ns()

    if res.returncode != 0:
        sys.stderr.write(f"bulk iput failed: {{res.stderr}} {{res.stdout}}\\n")
        sys.exit(1)

    total_duration_ns = t1 - t0
    base_dur = total_duration_ns // num_objects if num_objects > 0 else 0
    rem = total_duration_ns % num_objects if num_objects > 0 else 0
    durations = [base_dur + 1 if j < rem else base_dur for j in range(num_objects)]

    print(json.dumps({{"obj_list": obj_list, "durations": durations}}))
finally:
    shutil.rmtree(staging_dir, ignore_errors=True)
"""


def generate_ils_worker_script(base_coll, recursive=True, samples=5):
    cmd_list = ["ils", "-r", base_coll] if recursive else ["ils", base_coll]
    return f"""
import sys, time, subprocess, json

base_coll = {json.dumps(base_coll)}
cmd = {json.dumps(cmd_list)}
samples = max(1, {int(samples)})

durations = []
for _ in range(samples):
    t0 = time.perf_counter_ns()
    res = subprocess.run(cmd, capture_output=True, text=True)
    t1 = time.perf_counter_ns()
    if res.returncode != 0:
        sys.stderr.write(f"ils failed for {{base_coll}}: {{res.stderr}}\\n")
        sys.exit(1)
    durations.append(t1 - t0)

print(json.dumps({{"durations": durations}}))
"""


def generate_metadata_worker_script(sample, avus_per_obj=3):
    return f"""
import sys, time, subprocess, json

sample = {json.dumps(sample)}
avus_per_obj = {int(avus_per_obj)}

durations = []
for idx, obj in enumerate(sample):
    for k in range(avus_per_obj):
        t0 = time.perf_counter_ns()
        res = subprocess.run(
            ["imeta", "add", "-d", obj, f"attr_{{k}}", f"val_{{k}}", f"unit_{{k}}"],
            capture_output=True,
            text=True,
        )
        t1 = time.perf_counter_ns()
        if res.returncode != 0:
            sys.stderr.write(f"imeta add failed for {{obj}}: {{res.stderr}}\\n")
            sys.exit(1)
        durations.append(t1 - t0)

print(json.dumps({{"durations": durations}}))
"""


def generate_query_worker_script(base_coll, query_iterations=100, target_obj_name="bench_obj_0"):
    return f"""
import sys, time, subprocess, json

base_coll = {json.dumps(base_coll)}
target_obj_name = {json.dumps(target_obj_name)}
query_iterations = max(1, {int(query_iterations)})

test_qu = subprocess.run(["imeta", "qu", "-d", "attr_0", "=", "val_0"], capture_output=True, text=True)
if test_qu.returncode == 0 or (
    "Unrecognized subcommand" not in test_qu.stderr and "Unrecognized subcommand" not in test_qu.stdout
):
    cmd_a = ["imeta", "qu", "-d", "attr_0", "=", "val_0"]
else:
    cmd_a = [
        "iquest",
        "%s/%s",
        f"SELECT COLL_NAME, DATA_NAME WHERE COLL_NAME LIKE '{{base_coll}}%' AND META_DATA_ATTR_NAME = 'attr_0' AND META_DATA_ATTR_VALUE = 'val_0'",
    ]

cmd_b = [
    "iquest",
    "%s/%s",
    f"SELECT COLL_NAME, DATA_NAME WHERE COLL_NAME LIKE '{{base_coll}}%' AND DATA_NAME LIKE 'bench_obj_%'",
]
cmd_c = [
    "iquest",
    "%s/%s/%s/%s",
    f"SELECT COLL_NAME, DATA_NAME, RESC_NAME, DATA_REPL_NUM WHERE COLL_NAME LIKE '{{base_coll}}%' AND DATA_NAME = '{{target_obj_name}}'",
]

durations_a, durations_b, durations_c, durations_all = [], [], [], []

for _ in range(query_iterations):
    for label, cmd, bucket in (("a", cmd_a, durations_a), ("b", cmd_b, durations_b), ("c", cmd_c, durations_c)):
        t0 = time.perf_counter_ns()
        res = subprocess.run(cmd, capture_output=True, text=True)
        t1 = time.perf_counter_ns()
        if res.returncode != 0 and "CAT_NO_ROWS_FOUND" not in res.stderr and "CAT_NO_ROWS_FOUND" not in res.stdout:
            sys.stderr.write(f"Query {{label}} failed with rc={{res.returncode}}: {{res.stderr}} {{res.stdout}}\\n")
            sys.exit(1)
        dt = t1 - t0
        bucket.append(dt)
        durations_all.append(dt)

print(json.dumps({{
    "avu_lookup": durations_a,
    "wildcard_scan": durations_b,
    "branching_join": durations_c,
    "all": durations_all,
}}))
"""


def benchmark_mkdir(container, base_coll, num_colls, depth, timeout=60.0):
    if num_colls <= 0:
        return [], []
    code = generate_mkdir_worker_script(base_coll, num_colls, depth)
    out, err, rc = run_python_in_container(container, code, timeout=timeout)
    if rc != 0:
        raise RuntimeError(f"imkdir benchmark failed in container '{container}': {err} {out}")
    data = json.loads(out)
    return data["coll_list"], data["durations"]


def benchmark_registration(container, base_coll, coll_list, num_objects, timeout=60.0, bulk=None):
    if num_objects <= 0:
        return [], []
    code = generate_registration_worker_script(base_coll, coll_list, num_objects, bulk=bulk)
    out, err, rc = run_python_in_container(container, code, timeout=timeout)
    if rc != 0:
        raise RuntimeError(f"registration benchmark failed in container '{container}': {err} {out}")
    data = json.loads(out)
    return data["obj_list"], data["durations"]


def benchmark_ils(container, base_coll, recursive=True, samples=5, timeout=60.0):
    code = generate_ils_worker_script(base_coll, recursive=recursive, samples=samples)
    out, err, rc = run_python_in_container(container, code, timeout=timeout)
    if rc != 0:
        raise RuntimeError(f"ils benchmark failed in container '{container}': {err} {out}")
    data = json.loads(out)
    return data["durations"]


def benchmark_metadata(container, obj_list, avus_per_obj=3, sample_size=None, timeout=60.0):
    if not obj_list:
        return []
    if sample_size is not None:
        sample = obj_list[:sample_size]
    elif len(obj_list) > 20:
        sample = obj_list[:20]
    else:
        sample = obj_list

    code = generate_metadata_worker_script(sample, avus_per_obj=avus_per_obj)
    out, err, rc = run_python_in_container(container, code, timeout=timeout)
    if rc != 0:
        raise RuntimeError(f"metadata benchmark failed in container '{container}': {err} {out}")
    data = json.loads(out)
    return data["durations"]


def benchmark_query(container, base_coll, query_iterations=100, target_obj_name="bench_obj_0", timeout=60.0):
    code = generate_query_worker_script(base_coll, query_iterations, target_obj_name)
    out, err, rc = run_python_in_container(container, code, timeout=timeout)
    if rc != 0:
        raise RuntimeError(f"query benchmark failed in container '{container}': {err} {out}")
    return json.loads(out)


def cleanup_benchmark_data(container, base_coll, timeout=60.0, allow_missing=False):
    """
    Runs irm -rf <base_coll> and irmtrash -M -f to reset catalog state.
    Returns timing array with cleanup duration in nanoseconds.
    """
    t0 = time.perf_counter_ns()

    out_rm, err_rm, rc_rm = run_in_container(container, f"irm -rf '{base_coll}'", timeout=timeout)
    if rc_rm != 0:
        missing = ("does not exist" in err_rm or "does not exist" in out_rm or
                   "CAT_NO_ROWS_FOUND" in err_rm or "CAT_UNKNOWN_COLLECTION" in err_rm)
        if not (allow_missing and missing):
            raise RuntimeError(f"irm -rf failed on {base_coll} in '{container}': {err_rm} {out_rm}")

    out_trash, err_trash, rc_trash = run_in_container(container, "irmtrash -M -f", timeout=timeout)
    if rc_trash != 0:
        out_trash2, err_trash2, rc_trash2 = run_in_container(
            container, "echo y | irmtrash -M", timeout=timeout
        )
        if rc_trash2 != 0:
            raise RuntimeError(f"irmtrash failed on {base_coll} in '{container}': {err_trash2} {out_trash2}")

    t1 = time.perf_counter_ns()
    return [t1 - t0]


def compute_pairwise_speedups(backends_map):
    """
    Computes pairwise speedup matrices for any available pair among:
      - l3kvg_vs_pg16      (pg16 / l3kvg)
      - morphekvg_vs_pg16  (pg16 / morphekvg)
      - morphekvg_vs_l3kvg (l3kvg / morphekvg)
    """
    workloads = ["mkdir", "registration", "ils", "metadata", "query", "cleanup"]
    sub_workloads = ["avu_lookup", "wildcard_scan", "branching_join"]
    pairs = [
        ("l3kvg_vs_pg16", "pg16", "l3kvg"),
        ("morphekvg_vs_pg16", "pg16", "morphekvg"),
        ("morphekvg_vs_l3kvg", "l3kvg", "morphekvg"),
    ]

    result = {}
    for pair_key, base_b, targ_b in pairs:
        if base_b not in backends_map or targ_b not in backends_map:
            continue
        base_wks = backends_map[base_b]
        targ_wks = backends_map[targ_b]
        sp = {}
        for wk in workloads:
            if wk in base_wks and wk in targ_wks:
                sp[wk] = compute_speedup(base_wks[wk], targ_wks[wk])
        q_subs = {}
        base_q = base_wks.get("query", {}).get("sub_workloads", {})
        targ_q = targ_wks.get("query", {}).get("sub_workloads", {})
        for sub_k in sub_workloads:
            if sub_k in base_q and sub_k in targ_q:
                q_subs[sub_k] = compute_speedup(base_q[sub_k], targ_q[sub_k])
        if q_subs:
            sp["query_sub_workloads"] = q_subs
        result[pair_key] = sp
    return result


def render_markdown_comparison(results_data):
    """
    Renders a crisp 3-way Markdown speedup comparison table across all recorded tiers.
    """
    lines = ["# 3-Way iRODS Catalog Benchmark Comparison", ""]
    tiers = results_data.get("tiers", {})
    if not tiers:
        return "\n".join(lines + ["_No tier results available._"])

    workload_rows = [
        ("`mkdir` (`imkdir`)", "mkdir", None),
        ("`registration`", "registration", None),
        ("`ils` (`ils -r`)", "ils", None),
        ("`metadata` (`imeta add`)", "metadata", None),
        ("`query (overall)`", "query", None),
        ("— `avu_lookup` (`imeta qu`)", "query", "avu_lookup"),
        ("— `wildcard_scan` (`iquest LIKE`)", "query", "wildcard_scan"),
        ("— `branching_join` (`iquest 4-col`)", "query", "branching_join"),
        ("`cleanup` (`irm -rf`)", "cleanup", None),
    ]

    for tier_name, tier_entry in tiers.items():
        cfg = tier_entry.get("config", {})
        bmap = tier_entry.get("backends", {})
        present = [b for b in CANONICAL_BACKENDS if b in bmap]
        speedups = tier_entry.get("speedup_matrix") or compute_pairwise_speedups(bmap)

        lines.append(
            f"## Tier `{tier_name}` ({cfg.get('num_objects', '?')} objects, "
            f"{cfg.get('num_colls', '?')} collections, depth {cfg.get('depth', '?')})"
        )
        lines.append("")

        headers = ["Workload"]
        aligns = ["---"]
        for b in present:
            headers.append(f"{BACKEND_LABELS[b]} Mean (ms)")
            aligns.append("---:")
        if "l3kvg_vs_pg16" in speedups:
            headers.append("L3KVG vs PG16")
            aligns.append("---:")
        if "morphekvg_vs_pg16" in speedups:
            headers.append("**MorpheKVG vs PG16**")
            aligns.append("---:")
        if "morphekvg_vs_l3kvg" in speedups:
            headers.append("**MorpheKVG vs L3KVG**")
            aligns.append("---:")

        lines.append("| " + " | ".join(headers) + " |")
        lines.append("| " + " | ".join(aligns) + " |")

        for label, wk, sub_k in workload_rows:
            row = [label]
            for b in present:
                st = bmap[b].get(wk, {})
                if sub_k is not None:
                    st = st.get("sub_workloads", {}).get(sub_k, {})
                val = st.get("mean_ms")
                row.append(f"{val:.3f}" if isinstance(val, (int, float)) else "—")

            for pair_key, bold in (
                ("l3kvg_vs_pg16", False),
                ("morphekvg_vs_pg16", True),
                ("morphekvg_vs_l3kvg", True),
            ):
                if pair_key not in speedups:
                    continue
                sp_map = speedups[pair_key]
                sp_val = (
                    sp_map.get("query_sub_workloads", {}).get(sub_k)
                    if sub_k is not None
                    else sp_map.get(wk)
                )
                if isinstance(sp_val, (int, float)):
                    cell = f"**{sp_val:.2f}x**" if bold else f"{sp_val:.2f}x"
                else:
                    cell = "—"
                row.append(cell)

            lines.append("| " + " | ".join(row) + " |")
        lines.append("")

    return "\n".join(lines)


def measure_footprint(backend_containers, catalog_containers, selected_backends):
    """
    Measures on-disk database sizes and memory RSS for selected backend containers.
    """
    footprint = {
        "disk_bytes": {},
        "disk_human": {},
        "rss_kb": {},
    }

    def record_du(container, path, key):
        out_h, _, rc_h = run_in_container(container, f"du -sh {path}", as_irods=False)
        if rc_h == 0 and out_h.strip():
            footprint["disk_human"][key] = out_h.strip().split()[0]
        out_b, _, rc_b = run_in_container(container, f"du -sb {path}", as_irods=False)
        if rc_b == 0 and out_b.strip():
            try:
                footprint["disk_bytes"][key] = int(out_b.strip().split()[0])
            except (ValueError, IndexError):
                pass

    def get_container_rss(container, target_comms):
        out, _, rc = run_in_container(container, "ps -eo pid,rss,comm", as_irods=False)
        res = {}
        if rc == 0:
            for line in out.splitlines()[1:]:
                parts = line.strip().split(None, 2)
                if len(parts) == 3:
                    _, rss_str, comm = parts
                    if comm in target_comms:
                        try:
                            res.setdefault(comm, []).append(int(rss_str))
                        except ValueError:
                            pass
        return res

    if "pg16" in selected_backends:
        pg_prov = backend_containers["pg16"]
        pg_cat = catalog_containers["pg16"]
        record_du(pg_cat, "/var/lib/postgresql/data/", "pg16_data")
        footprint["rss_kb"]["pg16_server"] = get_container_rss(pg_cat, ["postgres"])
        footprint["rss_kb"]["pg16_irods_provider"] = get_container_rss(
            pg_prov, ["irodsServer", "irodsAgent"]
        )

    if "l3kvg" in selected_backends:
        l3_prov = backend_containers["l3kvg"]
        l3_cat = catalog_containers["l3kvg"]
        record_du(l3_prov, "/var/lib/irods/", "l3kvg_irods")
        record_du(l3_prov, "/var/lib/irods/l3kvg_db", "l3kvg_db")
        record_du(l3_cat, "/var/lib/l3kvg/", "l3kvg_catalog")
        footprint["rss_kb"]["l3kvg"] = get_container_rss(
            l3_prov, ["l3kvg_server", "irodsServer", "irodsAgent"]
        )

    if "morphekvg" in selected_backends:
        mk_prov = backend_containers["morphekvg"]
        mk_cat = catalog_containers["morphekvg"]
        record_du(mk_prov, "/var/lib/irods/", "morphekvg_irods")
        record_du(mk_prov, "/var/lib/irods/morphekvg_db", "morphekvg_db")
        record_du(mk_cat, "/var/lib/morphekvg/", "morphekvg_catalog")
        footprint["rss_kb"]["morphekvg"] = get_container_rss(
            mk_prov, ["morphekvg_server", "irodsServer", "irodsAgent"]
        )
        cat_rss = get_container_rss(mk_cat, ["morphekvg_server"])
        if cat_rss:
            footprint["rss_kb"]["morphekvg_catalog_server"] = cat_rss

    return footprint


def run_benchmark_orchestrator(
    backends,
    tiers,
    backend_containers,
    catalog_containers,
    iterations=5,
    output_file="benchmark_3way_results.json",
    markdown_output=None,
    dry_run=False,
    query_iterations=None,
    metadata_sample=None,
    bulk=None,
):
    """
    Orchestrates 3-way macro workloads across selected backends and tiers.
    """
    selected_backends = parse_backends(backends)

    existing_data = {}
    if not dry_run and os.path.exists(output_file):
        try:
            with open(output_file, "r", encoding="utf-8") as f:
                existing_data = json.load(f)
        except Exception as e:
            print(f"[WARN] Could not parse existing results file '{output_file}': {e}. Starting fresh.")
            existing_data = {}

    existing_data.setdefault("metadata", {})
    existing_data["metadata"]["timestamp"] = time.time()
    existing_data["metadata"]["iterations"] = iterations
    existing_data["metadata"]["backends"] = selected_backends
    existing_data["metadata"]["containers"] = {b: backend_containers[b] for b in selected_backends}
    existing_data.setdefault("tiers", {})

    for tier in tiers:
        if tier not in TIER_CONFIGS:
            raise ValueError(f"Unknown tier '{tier}'. Supported tiers: {list(TIER_CONFIGS.keys())}")
        tier_cfg = TIER_CONFIGS[tier].copy()
        tier_timeout = TIER_TIMEOUTS.get(tier, 120.0)
        q_iters = query_iterations if query_iterations is not None else tier_cfg["query_iterations"]
        m_sample = metadata_sample if metadata_sample is not None else tier_cfg["metadata_sample"]
        ils_samps = tier_cfg.get("ils_samples", 5)

        print(f"\n{'=' * 78}")
        print(
            f"Tier '{tier}': {tier_cfg['num_objects']} objects, "
            f"{tier_cfg['num_colls']} colls, depth {tier_cfg['depth']}"
        )
        print(
            f"Backends: {selected_backends} | Iterations: {iterations} | Timeout: {tier_timeout}s"
        )
        print(f"{'=' * 78}")

        tier_entry = existing_data["tiers"].setdefault(
            tier,
            {
                "config": tier_cfg,
                "backends": {},
                "speedup_matrix": {},
            },
        )

        for backend in selected_backends:
            container = backend_containers[backend]
            print(f"\n>>> Running Backend: {BACKEND_LABELS[backend]} [{backend}] (container: {container})")

            mkdir_all = []
            reg_all = []
            ils_all = []
            meta_all = []
            q_avu_all = []
            q_wildcard_all = []
            q_join_all = []
            q_all = []
            cleanup_all = []

            for it in range(1, iterations + 1):
                base_coll = f"/tempZone/home/rods/bench_{uuid.uuid4().hex[:8]}"
                print(f"  Iteration {it}/{iterations} on {backend} (base_coll: {base_coll})...")

                cleanup_benchmark_data(container, base_coll, timeout=tier_timeout, allow_missing=True)

                colls, d_mkdir = benchmark_mkdir(
                    container, base_coll, tier_cfg["num_colls"], tier_cfg["depth"], timeout=tier_timeout
                )
                mkdir_all.extend(d_mkdir)

                objs, d_reg = benchmark_registration(
                    container, base_coll, colls, tier_cfg["num_objects"], timeout=tier_timeout, bulk=bulk
                )
                reg_all.extend(d_reg)

                d_ils = benchmark_ils(
                    container, base_coll, recursive=True, samples=ils_samps, timeout=tier_timeout
                )
                ils_all.extend(d_ils)

                d_meta = benchmark_metadata(
                    container, objs, avus_per_obj=3, sample_size=m_sample, timeout=tier_timeout
                )
                meta_all.extend(d_meta)

                d_query = benchmark_query(
                    container, base_coll, query_iterations=q_iters, timeout=tier_timeout
                )
                q_avu_all.extend(d_query["avu_lookup"])
                q_wildcard_all.extend(d_query["wildcard_scan"])
                q_join_all.extend(d_query["branching_join"])
                q_all.extend(d_query["all"])

                d_clean = cleanup_benchmark_data(container, base_coll, timeout=tier_timeout)
                cleanup_all.extend(d_clean)

            stats_mkdir = compute_statistics(mkdir_all, num_ops=len(mkdir_all), unit="ns")
            stats_reg = compute_statistics(reg_all, num_ops=len(reg_all), unit="ns")
            stats_ils = compute_statistics(ils_all, num_ops=len(ils_all), unit="ns")
            stats_meta = compute_statistics(meta_all, num_ops=len(meta_all), unit="ns")
            stats_q_all = compute_statistics(q_all, num_ops=len(q_all), unit="ns")
            stats_q_avu = compute_statistics(q_avu_all, num_ops=len(q_avu_all), unit="ns")
            stats_q_wildcard = compute_statistics(q_wildcard_all, num_ops=len(q_wildcard_all), unit="ns")
            stats_q_join = compute_statistics(q_join_all, num_ops=len(q_join_all), unit="ns")
            stats_clean = compute_statistics(cleanup_all, num_ops=len(cleanup_all), unit="ns")

            stats_q_all["sub_workloads"] = {
                "avu_lookup": stats_q_avu,
                "wildcard_scan": stats_q_wildcard,
                "branching_join": stats_q_join,
            }

            backend_metrics = {
                "mkdir": stats_mkdir,
                "registration": stats_reg,
                "ils": stats_ils,
                "metadata": stats_meta,
                "query": stats_q_all,
                "cleanup": stats_clean,
            }
            tier_entry["backends"][backend] = backend_metrics

            print(f"\nResults for {BACKEND_LABELS[backend]} on Tier '{tier}':")
            print(f"{'-' * 76}")
            print(f"{'Workload':<22} | {'Mean (ms)':<10} | {'Median (ms)':<11} | {'P95 (ms)':<9} | {'Ops/sec':<9}")
            print(f"{'-' * 76}")
            for name, key in (
                ("mkdir", "mkdir"),
                ("registration", "registration"),
                ("ils", "ils"),
                ("metadata", "metadata"),
                ("query (overall)", "query"),
                ("cleanup", "cleanup"),
            ):
                st = backend_metrics[key]
                print(
                    f"{name:<22} | {st['mean_ms']:<10.3f} | {st['median_ms']:<11.3f} | "
                    f"{st['p95_ms']:<9.3f} | {st['ops_per_sec']:<9.2f}"
                )
                if key == "query":
                    for sub_name, sub_st in st["sub_workloads"].items():
                        print(
                            f"  - {sub_name:<18} | {sub_st['mean_ms']:<10.3f} | "
                            f"{sub_st['median_ms']:<11.3f} | {sub_st['p95_ms']:<9.3f} | "
                            f"{sub_st['ops_per_sec']:<9.2f}"
                        )
            print(f"{'-' * 76}")

        tier_entry["speedup_matrix"] = compute_pairwise_speedups(tier_entry["backends"])

    md_report = render_markdown_comparison(existing_data)
    print("\n" + md_report)

    if dry_run:
        print("\n[DRY RUN] Completed without writing JSON/Markdown artifacts.")
    else:
        existing_data["footprint"] = measure_footprint(
            backend_containers, catalog_containers, selected_backends
        )
        with open(output_file, "w", encoding="utf-8") as f:
            json.dump(existing_data, f, indent=2)
        print(f"\n[INFO] JSON benchmark results saved to: {output_file}")

        if markdown_output:
            with open(markdown_output, "w", encoding="utf-8") as mf:
                mf.write(md_report + "\n")
            print(f"[INFO] 3-way Markdown comparison table saved to: {markdown_output}")

    return existing_data


def build_arg_parser():
    parser = argparse.ArgumentParser(
        description=(
            "3-Way iRODS Catalog Benchmark Harness "
            "(Vanilla 5.1 + PG16 vs iRODS 6 + Legacy L3KVG vs iRODS 6 + MorpheKVG + Dendron)"
        )
    )
    parser.add_argument(
        "--tiers",
        default="test_small",
        help="Comma-separated scale tiers: test_small, 1k, 10k, 50k (default: test_small)",
    )
    parser.add_argument(
        "--backends",
        "--backend",
        dest="backends",
        default="pg16,l3kvg,morphekvg",
        help=(
            "Comma-separated backends: pg16 (alias: postgres), l3kvg, morphekvg, all, both "
            "(default: pg16,l3kvg,morphekvg)"
        ),
    )
    parser.add_argument(
        "--pg16-container",
        default=DEFAULT_BACKEND_CONTAINERS["pg16"],
        help=f"Docker container for Vanilla iRODS 5.1 + PG16 provider (default: {DEFAULT_BACKEND_CONTAINERS['pg16']})",
    )
    parser.add_argument(
        "--pg16-catalog-container",
        default=DEFAULT_CATALOG_CONTAINERS["pg16"],
        help=f"Docker container for PostgreSQL 16 DB (default: {DEFAULT_CATALOG_CONTAINERS['pg16']})",
    )
    parser.add_argument(
        "--l3kvg-container",
        default=DEFAULT_BACKEND_CONTAINERS["l3kvg"],
        help=f"Docker container for iRODS 6 + Legacy L3KVG provider (default: {DEFAULT_BACKEND_CONTAINERS['l3kvg']})",
    )
    parser.add_argument(
        "--l3kvg-catalog-container",
        default=DEFAULT_CATALOG_CONTAINERS["l3kvg"],
        help=f"Docker container for Legacy L3KVG server (default: {DEFAULT_CATALOG_CONTAINERS['l3kvg']})",
    )
    parser.add_argument(
        "--morphekvg-container",
        default=DEFAULT_BACKEND_CONTAINERS["morphekvg"],
        help=f"Docker container for iRODS 6 + MorpheKVG + Dendron provider (default: {DEFAULT_BACKEND_CONTAINERS['morphekvg']})",
    )
    parser.add_argument(
        "--morphekvg-catalog-container",
        default=DEFAULT_CATALOG_CONTAINERS["morphekvg"],
        help=f"Docker container for MorpheKVG server (default: {DEFAULT_CATALOG_CONTAINERS['morphekvg']})",
    )
    parser.add_argument(
        "--iterations",
        type=int,
        default=5,
        help="Number of benchmark iterations per tier (default: 5)",
    )
    parser.add_argument(
        "--output",
        default="benchmark_3way_results.json",
        help="Output JSON filepath (default: benchmark_3way_results.json)",
    )
    parser.add_argument(
        "--markdown-output",
        default=None,
        help="Optional filepath to save the rendered 3-way Markdown speedup table",
    )
    parser.add_argument(
        "--render-markdown",
        metavar="JSON_PATH",
        default=None,
        help="Render a 3-way Markdown table from an existing JSON results file and exit",
    )
    parser.add_argument(
        "--dry-run",
        action="store_true",
        help="Run 1 iteration and print results without writing JSON/Markdown files",
    )
    parser.add_argument(
        "--query-iterations",
        type=int,
        default=None,
        help="Optional override for number of query iterations per run",
    )
    parser.add_argument(
        "--metadata-sample",
        type=int,
        default=None,
        help="Optional override for metadata object sample size",
    )
    parser.add_argument(
        "--bulk",
        action="store_true",
        default=None,
        help="Force bulk registration via iput -b -r",
    )
    parser.add_argument(
        "--no-bulk",
        action="store_false",
        dest="bulk",
        help="Disable bulk registration and use sequential itouch",
    )
    parser.add_argument(
        "--footprint",
        action="store_true",
        help="Measure on-disk sizes and RSS for selected backends, record in --output, and exit",
    )
    return parser


def main():
    parser = build_arg_parser()
    args = parser.parse_args()

    if args.render_markdown:
        with open(args.render_markdown, "r", encoding="utf-8") as f:
            data = json.load(f)
        md = render_markdown_comparison(data)
        print(md)
        if args.markdown_output:
            with open(args.markdown_output, "w", encoding="utf-8") as mf:
                mf.write(md + "\n")
        return

    backend_containers = {
        "pg16": args.pg16_container,
        "l3kvg": args.l3kvg_container,
        "morphekvg": args.morphekvg_container,
    }
    catalog_containers = {
        "pg16": args.pg16_catalog_container,
        "l3kvg": args.l3kvg_catalog_container,
        "morphekvg": args.morphekvg_catalog_container,
    }

    backend_list = [b.strip() for b in args.backends.split(",") if b.strip()]
    selected_backends = parse_backends(backend_list)

    if args.footprint:
        fp = measure_footprint(backend_containers, catalog_containers, selected_backends)
        data = {}
        if os.path.exists(args.output):
            try:
                with open(args.output, "r", encoding="utf-8") as f:
                    data = json.load(f)
            except Exception:
                data = {}
        data["footprint"] = fp
        with open(args.output, "w", encoding="utf-8") as f:
            json.dump(data, f, indent=2)
        print(json.dumps(fp, indent=2))
        return

    tier_list = [t.strip() for t in args.tiers.split(",") if t.strip()]
    iterations = 1 if args.dry_run else args.iterations

    run_benchmark_orchestrator(
        backends=selected_backends,
        tiers=tier_list,
        backend_containers=backend_containers,
        catalog_containers=catalog_containers,
        iterations=iterations,
        output_file=args.output,
        markdown_output=args.markdown_output,
        dry_run=args.dry_run,
        query_iterations=args.query_iterations,
        metadata_sample=args.metadata_sample,
        bulk=args.bulk,
    )


if __name__ == "__main__":
    main()
