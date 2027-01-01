# Benchmark Report: iRODS 6 + MorpheKVG + Dendron (`libmorphekvg.so`)

**Date:** 2026-12-31  
**Microbenchmark Binary:** `build/bench_morphekvg_micro` (`benchmarks/bench_morphekvg_micro.cpp`)  
**Zero-Copy E2E Test:** `build/test_e2e_lite3_zero_copy_benchmark` (`tests/test_e2e_lite3_zero_copy_benchmark.cpp`)  
**3-Way Docker Harness:** `benchmarks/bench_catalog_comparison.py`  
**Build Profile:** Release (`-O3`), `MORPHEKVG_PLUGIN_ENABLE_Z3=ON`, real ephemeral `morphekvg_server` subprocess (`--threads 4`, zero mocks)

---

## 1. Executive Summary

This report records the **actual measured numbers** from running `libmorphekvg.so` and `CatalogStore` against a real `morphekvg_server` process with Dendron `BytecodeVM` + `CompiledLens` server-side pushdown, `PropertyIndex` secondary indexing, batched `MutationBatch` subtree deletes, and Z3 SMT unsatisfiability short-circuiting.

Key verified measurements (every invariant checked — exact row counts, exact RPC counts, zero leaked index entries, exact cell-by-cell buffer/JSON parity):

- **`ils -r` Recursive Subtree Walk (`COLL_NAME = P OR COLL_NAME LIKE 'P/%'`):**
  - **200 objects (25 collections):** **`14.754 ms`** median (**`13,489.6 rows/s`**) in **exactly `1` RPC**.
  - **1,000 objects (61 collections):** **`17.118 ms`** median (**`45,850.1 rows/s`**) in **exactly `1` RPC** (compared to 102 per-collection queries/walk in legacy L3KVG).
- **`irm -rf` Batched Subtree Delete (`delete_collection_subtree_batched`):**
  - **200 objects + 25 colls + 200 replicas + 200 AVUs:** **`19.334 ms`** total (**`10,344.3 objs/s`**) in **`18` RPCs** (**`12.5x`** fewer RPCs than 225 naive 1-RPC-per-item deletes; zero index or `PropertyIndex` leaks).
  - **1,000 objects + 61 colls + 1,000 replicas + 1,000 AVUs:** **`124.488 ms`** total (**`8,032.9 objs/s`**) in **`73` RPCs** (**`14.5x`** fewer RPCs than 1,061 naive 1-RPC-per-item deletes; zero index or `PropertyIndex` leaks).
- **`PropertyIndex` AVU Numeric Range & Unit Scans (1,000 AVUs, uncached):**
  - Numeric `BETWEEN [100.0, 199.9]` (100 rows): **`15.257 ms`** median, **exactly `1` RPC**.
  - Numeric `>` (`> 750.0`, 50 rows): **`14.985 ms`** median, **exactly `1` RPC**.
  - Unit `=` (`units = 'C'`, 100 rows): **`13.055 ms`** median, **exactly `1` RPC**.
- **Z3 UNSAT Short-Circuit (`DATA_SIZE > 1000 AND DATA_SIZE < 500`, 500 uncached iterations):**
  - **`13,416.58 us`** median (**`13,939.60 us`** mean, `71.7 q/s`), **exactly `0` RPCs** across all 500 queries (proven unsatisfiable before touching the network or graph engine).
- **Zero-Copy `DATABASE_OP_EXECUTE_DENDRON_AST` (`morphe::Buffer`) vs. `DATABASE_OP_EXECUTE_GENQUERY2` (JSON):**
  - `bench_morphekvg_micro` (200 × 300-row queries, real `dlopen`'d `libmorphekvg.so`): **`2.004 ms`** median (**`145,725 rows/s`**) vs. **`2.578 ms`** median (**`116,133 rows/s`**) — **`1.25x` speedup**, 100% cell-by-cell parity.
  - `test_e2e_lite3_zero_copy_benchmark` (200 × 300-row queries): **`294.102 ms`** total vs. **`384.126 ms`** total — **`1.31x` speedup**, 100% cell-by-cell parity.

---

## 2. Measured Real-`morphekvg_server` Microbenchmarks

All query microbenchmarks below explicitly flush client-side result caches (`CatalogStore::reset_caches()`) before every timed iteration so that every measurement reflects true uncached compilation + server round-trip execution.

### 2.1 Recursive Subtree Walk (`ils -r`) & Batched Subtree Delete (`irm -rf`)

| Workload | Scale | Median | Mean | P95 | Throughput | Measured RPCs |
|---|---|---:|---:|---:|---:|---:|
| **`ils -r` (data objects)** | 200 objs / 25 colls | **14.754 ms** | 14.826 ms | 15.599 ms | **13,489.6 rows/s** | **1** |
| **`ils -r` (collections)** | 25 colls | **14.395 ms** | 14.273 ms | 14.858 ms | — | **1** |
| **`irm -rf` (batched delete)** | 200 objs + 25 colls + 200 repls + 200 AVUs | — | **19.334 ms** (total) | — | **10,344.3 objs/s** | **18** (vs. 225 naive = **12.5x** fewer) |
| **`ils -r` (data objects)** | 1,000 objs / 61 colls | **17.118 ms** | 21.810 ms | 45.336 ms | **45,850.1 rows/s** | **1** |
| **`ils -r` (collections)** | 61 colls | **13.804 ms** | 20.658 ms | 36.887 ms | — | **1** |
| **`irm -rf` (batched delete)** | 1,000 objs + 61 colls + 1,000 repls + 1,000 AVUs | — | **124.488 ms** (total) | — | **8,032.9 objs/s** | **73** (vs. 1,061 naive = **14.5x** fewer) |

*Note on scaling:* Moving from 200 objects to 1,000 objects (5× more rows) increases `ils -r` median latency by only **2.36 ms** (`14.754 ms` → `17.118 ms`), keeping the entire recursive subtree traversal within a single `execute_dendron_query` RPC.

### 2.2 `PropertyIndex` AVU Numeric Range & Unit Scans (1,000 AVUs, 25 Uncached Iterations)

| Query Pattern (`irods.genquery@1`) | Matched Rows | Median (ms) | Mean (ms) | P95 (ms) | Throughput (q/s) | Measured RPCs |
|---|---:|---:|---:|---:|---:|---:|
| **Numeric `BETWEEN` (`100.0` .. `199.9`)** | 100 | **15.257** | 15.427 | 16.678 | 64.8 | **1** |
| **Numeric `>` (`> 750.0`)** | 50 | **14.985** | 14.957 | 15.763 | 66.9 | **1** |
| **Unit `=` (`units = 'C'`)** | 100 | **13.055** | 13.150 | 13.763 | 76.0 | **1** |

### 2.3 Z3 UNSAT Contradiction Short-Circuit (500 Uncached Iterations)

| Query | Iterations | Median (µs) | Mean (µs) | P95 (µs) | Throughput (q/s) | Total RPCs |
|---|---:|---:|---:|---:|---:|---:|
| `DATA_SIZE > 1000 AND DATA_SIZE < 500` | 500 | **13,416.58** | 13,939.60 | 15,176.27 | 71.7 | **0** |

*Implementation note:* The ~13.4 ms uncached floor shared by `WHERE`-bearing queries (`ils -r`, `PropertyIndex` scans, and Z3 UNSAT) reflects instantiating a fresh per-query `z3::context` and `z3::solver` when `MORPHEKVG_PLUGIN_ENABLE_Z3=ON` and client caches are cold. On queries without a `WHERE` clause (or after compilation), `morphekvg_server` executes full 300-row flat-buffer queries in **~2.0 ms** (`>145,000 rows/s`).

### 2.4 Zero-Copy `DATABASE_OP_EXECUTE_DENDRON_AST` vs. `DATABASE_OP_EXECUTE_GENQUERY2` (JSON)

Measured via `dlopen`'d `libmorphekvg.so` over 200 interleaved executions of `SELECT DATA_NAME, DATA_SIZE, COLL_NAME ORDER BY DATA_NAME ASC` returning 300 rows (180,000 cells verified with 100% cell-by-cell parity):

| Benchmark Executable | Path | Total (200 queries) | Median / Query | Mean / Query | Throughput | Speedup |
|---|---|---:|---:|---:|---:|---:|
| **`bench_morphekvg_micro`** | `DATABASE_OP_EXECUTE_DENDRON_AST` (`morphe::Buffer`) | **411.736 ms** | **2.004 ms** | **2.059 ms** | **145,725 rows/s** | **1.25x** |
| **`bench_morphekvg_micro`** | `DATABASE_OP_EXECUTE_GENQUERY2` (JSON str + parse) | 516.648 ms | 2.578 ms | 2.583 ms | 116,133 rows/s | 1.00x |
| **`test_e2e_lite3_zero_copy_benchmark`** | `DATABASE_OP_EXECUTE_DENDRON_AST` (`morphe::Buffer`) | **294.102 ms** | — | **1.471 ms** | **204,011 rows/s** | **1.31x** |
| **`test_e2e_lite3_zero_copy_benchmark`** | `DATABASE_OP_EXECUTE_GENQUERY2` (JSON str + parse) | 384.126 ms | — | 1.921 ms | 156,199 rows/s | 1.00x |

---

## 3. Historical Baseline Context & Live 3-Way Docker Benchmark Methodology

In the prior end-to-end Docker comparison (`irods_database_plugin_l3kvg/benchmarks/BENCHMARK_VANILLA51_VS_IRODS6_L3KVG.md`, untouched baseline reference), **iRODS 6.0 + Legacy L3KVG** outperformed **Vanilla iRODS 5.1.0 + PostgreSQL 16** on interactive queries (**2.34x–3.70x**), metadata writes (**3.21x–3.28x**), `imkdir` (**2.15x–2.16x**), and registration (**1.25x–2.31x**), but exhibited two structural regressions at the **`1k`** tier (1,000 objects, 50 collections, depth 2):

| Historical `1k` Workload (`BENCHMARK_VANILLA51_VS_IRODS6_L3KVG.md`) | Vanilla 5.1 + PG16 Mean (ms) | Legacy L3KVG Mean (ms) | Legacy L3KVG Speedup | Architectural Root Cause Fixed in MorpheKVG + Dendron |
|---|---:|---:|---:|---|
| **`ils -r`** (51 collections / 1,000 objects) | 333.575 | 404.356 | **0.82x** | Legacy L3KVG issued 102 sequential client-side queries per walk; MorpheKVG compiles `COLL_NAME = P OR COLL_NAME LIKE 'P/%'` into **1 `execute_dendron_query` RPC** (**17.118 ms** median at 1,000 objects in microbenchmark). |
| **`irm -rf` cleanup** (1,000 objects + 51 collections) | 13,832.939 | 14,620.221 | **0.95x** | Legacy L3KVG deleted objects one RPC at a time; MorpheKVG batches bulk reads + chunked atomic `MutationBatch` deletes (**73 RPCs**, **124.488 ms** total catalog delete at 1,000 objects + replicas + AVUs in microbenchmark). |
| **`query (overall)`** | 141.685 | 60.540 | 2.34x | MorpheKVG adds `PropertyIndex` O(log N) numeric/prefix/unit AVU range pushdown (**1 RPC**), server-side `BytecodeVM` + `CompiledLens` flat-row `morphe::Buffer`, and Z3 UNSAT **0-RPC** short-circuiting. |

### Reproducing the Local Microbenchmarks

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DMORPHEKVG_PLUGIN_ENABLE_Z3=ON
cmake --build build -j"$(nproc)" --target bench_morphekvg_micro test_e2e_lite3_zero_copy_benchmark
./build/bench_morphekvg_micro
./build/test_e2e_lite3_zero_copy_benchmark
```

### Running the Live 3-Way Docker Comparison (`pg16` vs. `l3kvg` vs. `morphekvg`)

When all three iRODS catalog provider containers are running, execute `benchmarks/bench_catalog_comparison.py` to generate live 3-way end-to-end iCommands JSON metrics and a Markdown speedup comparison table:

```bash
# 3-way comparison across test_small and 1k tiers (3 iterations each)
python3 benchmarks/bench_catalog_comparison.py \
  --backends pg16,l3kvg,morphekvg \
  --tiers test_small,1k \
  --iterations 3 \
  --pg16-container test-postgres-bench-irods-catalog-provider-1 \
  --l3kvg-container test-l3kvg-bench-irods-catalog-provider-1 \
  --morphekvg-container test-morphekvg-bench-irods-catalog-provider-1 \
  --output benchmarks/benchmark_3way_results.json \
  --markdown-output benchmarks/benchmark_3way_table.md

# Single-backend run (e.g. morphekvg only) or re-rendering Markdown from existing JSON
python3 benchmarks/bench_catalog_comparison.py \
  --backends morphekvg \
  --tiers 1k \
  --morphekvg-container test-morphekvg-bench-irods-catalog-provider-1 \
  --output benchmarks/benchmark_morphekvg_1k.json

python3 benchmarks/bench_catalog_comparison.py \
  --render-markdown benchmarks/benchmark_3way_results.json
```
