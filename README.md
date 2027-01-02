<p align="center">
  <img src="irods_morphekvg_banner.jpeg" alt="iRODS MorpheKVG Database Plugin Banner" width="100%" />
</p>

# irods_database_plugin_morphekvg

iRODS 6 Hexagonal Database Plugin powered by the Z3-verified **MorpheKVG** Graph Database (`project_morphe` + `project_morphekv` + `project_morphekvg` + `project_dendron`).

## Program Status

| Phase | Scope | Status |
|---|---|---|
| **Phase 1** | `project_morphekvg` Server, `RemoteClient`, `PropertyIndex` & Dendron Pushdown (`BytecodeVM` + `CompiledLens`) | **COMPLETE** (`project_morphekvg` `fe29882`) |
| **Phase 2** | `irods` (`irods6`) → `project_morphe` + `project_dendron` Canonical `DATABASE_OP_EXECUTE_DENDRON_AST` & Fail-Closed DML | **COMPLETE** (`irods` `irods6` `1325fa752`) |
| **Phase 3** | `irods_database_plugin_morphekvg` Modular Compiler, `CatalogStore`, Hexagonal Plugin (`libmorphekvg.so`), 31/31 Real-Server & Formal Verification CTest Suites & Benchmarks | **COMPLETE** |
| **Unified Bar (U1–U5)** | Compiled Telos Core (`irods_db_telos`), Specular Dual-Loop TLC (`CatalogConcurrency.tla`), Zero-Alloc Hot Path, `irods-morphekvg-verify` CLI & Joint iRODS 6 Dual-Plugin Co-Existence (`libmorphekvg.so` + `libirods_rule_engine_plugin-dendron.so`) | **COMPLETE** |

---

## Architecture

The plugin cleanly separates Dendron AST compilation, graph catalog storage/pushdown, and the hexagonal iRODS database plugin interface into focused modules with zero legacy `lite3cpp::`/`l3kvg::` dependencies:

```text
irodsAgent / GenQuery1 / GenQuery2 / Atomic DML
                   │
                   ▼  (irods.genquery@1 / irods.dml@1 AST)
┌──────────────────────────────────────────────────────────────────────┐
│ src/plugin/  (libmorphekvg.so + libl3kvg.so compat symlink)          │
│   ├── db_plugin.cpp         Plugin factory, pthread_atfork registry  │
│   ├── db_ops_lifecycle.cpp  START/STOP/OPEN/CLOSE/INIT/COMMIT/ZONE   │
│   ├── db_ops_query.cpp      DATABASE_OP_EXECUTE_DENDRON_AST (primary)│
│   │                         GENQUERY2_BUFFER, GENQUERY2, auth/ACL    │
│   └── db_ops_dml.cpp        ATOMIC_APPLY + full 53+ DATABASE_OP_*    │
└──────────────────────────────┬───────────────────────────────────────┘
                               │
                               ▼
┌──────────────────────────────────────────────────────────────────────┐
│ src/compiler/  (Dendron Query Compiler + Optional Z3 SMT Guard)      │
│   ├── schema_tables.cpp            iRODS column/table/edge mappings  │
│   └── dendron_query_compiler.cpp   AST → SeedStrategy + BytecodeVM   │
│                                    + CompiledLens + Z3 UNSAT check   │
└──────────────────────────────┬───────────────────────────────────────┘
                               │
                               ▼
┌──────────────────────────────────────────────────────────────────────┐
│ src/catalog/  (CatalogStore over morphekvg::RemoteClient)            │
│   ├── catalog_store.cpp        Connection, fork reset, sequences     │
│   ├── catalog_entities.cpp     Zones, users, groups, rescs, colls    │
│   ├── catalog_metadata_acl.cpp AVUs + PropertyIndex, ACLs, tickets   │
│   ├── catalog_query.cpp        1-RPC server pushdown & zero-copy buf │
│   └── catalog_dml.cpp          Atomic MutationBatch & batched irm -rf│
└──────────────────────────────┬───────────────────────────────────────┘
                               │ ZeroMQ + Zero-Copy morphe::Buffer
                               ▼
                 morphekvg_server (MorpheKV + CSR Graph +
                 PropertyIndex + Dendron BytecodeVM + CompiledLens)
```

### Key Capabilities

- **Canonical Zero-Copy Path:** `DATABASE_OP_EXECUTE_DENDRON_AST` compiles `irods.genquery@1` ASTs once, pushes graph traversals, predicates, and flat-row projections to `morphekvg_server` (`BytecodeVM` + `CompiledLens`), and returns a zero-copy `morphe::Buffer` directly to `irodsAgent`.
- **Single-RPC Recursive Subtree Walks (`ils -r`):** `COLL_NAME = P OR COLL_NAME LIKE 'P/%'` compiles into a single server-side prefix scan + pushdown query (**1 RPC** instead of N+1 collection round-trips).
- **Batched Subtree Deletes (`irm -rf`):** `delete_collection_subtree_batched` bulk-fetches descendant objects, replicas, AVUs, ACLs, and collections and commits chunked atomic `morphekvg::MutationBatch` RPCs with zero leaked index or `PropertyIndex` keys.
- **`PropertyIndex` Secondary AVU Indexing:** Supports exact, prefix `LIKE`, numeric range (`<`, `<=`, `>`, `>=`, `BETWEEN`), and unit (`=`) AVU scans in **1 RPC** with sibling-safe update/delete maintenance.
- **Z3 Unsatisfiability Short-Circuit:** When built with `-DMORPHEKVG_PLUGIN_ENABLE_Z3=ON`, provably contradictory `WHERE` predicates (e.g. `DATA_SIZE > 1000 AND DATA_SIZE < 500`) return an empty `morphe::Buffer` immediately with **0 RPCs**.
- **Fork-Safe Multi-Process Operation:** Registers a `pthread_atfork` handler resetting active `morphekvg::RemoteClient` ZeroMQ sockets in forked `irodsAgent` child processes.

---

## Build & Verification

### Prerequisites

- C++20 compiler (GCC 13+ or Clang 16+), CMake 3.24+
- Sibling repositories (configurable via CMake cache variables `IRODS_DIR`, `MORPHEKVG_DIR`, `MORPHEKV_DIR`, `MORPHE_DIR`, `DENDRON_DIR`)
- `libzmq5`, `libzstd1`, `fmt`, and optionally `libz3-dev` (`MORPHEKVG_PLUGIN_ENABLE_Z3=ON`)

### Build

```bash
cmake -S . -B build \
  -DCMAKE_BUILD_TYPE=Release \
  -DMORPHEKVG_PLUGIN_ENABLE_Z3=ON

cmake --build build -j"$(nproc)"
```

Build outputs in `build/`:
- `libmorphekvg.so` — primary iRODS database plugin
- `libl3kvg.so` → `libmorphekvg.so` — drop-in compatibility symlink
- `morphekvg_server` — self-contained MorpheKVG catalog server binary
- `irods-morphekvg-verify` — standalone offline verification & health-probe CLI
- `bench_morphekvg_micro` — standalone real-server microbenchmark executable

### Run Full Real-Server & Formal Verification Test Suite (31/31 Suites)

Every catalog/plugin CTest suite spawns a real ephemeral `morphekvg_server` subprocess on a free localhost port (zero mocks):

```bash
ctest --test-dir build --output-on-failure
```

- **8 Core / Compiler / Catalog / Hot-Path suites:** `test_core_models_and_fixture`, `test_dendron_compiler`, `test_z3_contradiction_short_circuit`, `test_catalog_entities_and_dml`, `test_property_index_avu_ranges`, `test_dendron_pushdown_and_lens`, `test_subtree_walk_and_batch_delete`, `test_zero_alloc_hot_path`
- **16 Plugin suites (via real `dlopen` of `libmorphekvg.so`, `libl3kvg.so`, and co-resident `libirods_rule_engine_plugin-dendron.so`):** `test_plugin_dendron_ast`, `test_plugin_identity`, `test_plugin_data`, `test_plugin_acls`, `test_plugin_metadata`, `test_plugin_collections`, `test_plugin_resources`, `test_plugin_federation`, `test_plugin_misc`, `test_plugin_environment`, `test_plugin_genquery2`, `test_repro_imkdir`, `test_repro_icp`, `test_e2e_lite3_zero_copy_benchmark`, `test_real_morphekvg_integration`, `test_dual_plugin_coexistence`
- **7 Formal Verification, Model Checking, CLI & Operational Parity suites:** `test_db_telos_verify`, `test_db_telos_differential`, `test_catalog_specular`, `modelcheck_catalog_concurrency`, `test_cli_verify`, `test_plugin_symbol`, `test_zero_legacy_audit`

---

## Unified Verification & Formal Proof Bar

`irods_database_plugin_morphekvg` shares the unified formal verification, horizontal model checking, zero-allocation, and operational parity bar with `irods_rule_engine_plugin_dendron`:

| Verification Layer | Scope & Artifact | CTest Target(s) | Verified Result |
| --- | --- | --- | --- |
| **Compiled Z3-Verified Telos AST Core** | [telos/modules/irods_db_core.telos](telos/modules/irods_db_core.telos) (`irods_db_ticket_check_uses`, `irods_db_ticket_check_write_files`, `irods_db_ticket_check_write_bytes`, `irods_db_validate_limit_offset`, `irods_db_normalize_access_rank`) linked via `TelosMacros.cmake` (`IRODS_DB_USE_TELOS=AUTO\|ON\|OFF`) | `test_db_telos_verify`, `test_db_telos_differential` | **94 VCs passed**, **0 failed** (`--strict-overflow`), **5/5 `strong`** exported C-ABI kernels, **0 uncontracted TCB** calls, 100% differential parity vs. C++ reference |
| **Specular Dual-Loop Horizontal Model Checking** | [specs/tla/CatalogConcurrency.tla](specs/tla/CatalogConcurrency.tla) & [CatalogConcurrencyTrace.tla](specs/tla/CatalogConcurrencyTrace.tla) covering atomic CAS ticket consumption, collection migration, and concurrent subtree delete | `modelcheck_catalog_concurrency`, `test_catalog_specular` | **Loop B** exhaustive TLC PASS (**4,268** states generated, **900** distinct states, depth 17); **Counterexample → Telos IR v7 `@test` replay** (`ce_steps=5`, `buggy_rc=1`, `fixed_test_rc=0`, `verify_rc=0`); **Loop A** real `CatalogStore` NDJSON trace validation PASS (**7/7** = 100% action coverage); **Live 4-client CAS ticket linearizability** PASS (`uses=5/5`, `bytes=1000/1000`) |
| **Zero-Allocation Hot Path** | Steady-state `BytecodeVM` predicate evaluation + `CompiledLens` zero-copy row projection | `test_zero_alloc_hot_path` | **0 heap allocations** across **1,000** steady-state `BytecodeVM` + `CompiledLens` evaluations |
| **Standalone Offline Verification CLI** | `irods-morphekvg-verify` (`validate-config`, `compile-query`, `check-unsat`, `health`) | `test_cli_verify` | JSON output for config validation, Dendron pushdown plan inspection, Z3 UNSAT contradiction checks, and live `morphekvg_server` health probes |
| **Symbol & Zero-Legacy Hygiene** | Exported `plugin_factory` symbol check (`nm -D`) + automated legacy identifier scan (`scripts/zero_legacy_audit.sh`) | `test_plugin_symbol`, `test_zero_legacy_audit` | Valid `plugin_factory` export; **0** legacy `lite3cpp::`/`l3kvg::`/`L3KV`/`lib/lite3-cpp`/`MockL3KVGServer` matches |
| **Joint iRODS 6 Dual-Plugin Co-Existence** | Simultaneous `dlopen(..., RTLD_NOW \| RTLD_GLOBAL)` of `libmorphekvg.so` + `libirods_rule_engine_plugin-dendron.so` (both DB-first and REP-first load orders) + side-by-side CLI checks | `test_dual_plugin_coexistence` | **0** symbol/ODR conflicts, distinct `plugin_factory` resolution, live `DATABASE_OP_EXECUTE_DENDRON_AST` (SELECT + Z3 UNSAT) + fail-closed REP `rule_exists`/`list_rules`/`exec_rule` in the same process, clean teardown |

**Assurance scope.** The 5 Telos kernels are functionally verified (`strong`, 94 VCs). `CatalogConcurrency` is model-checked within bounds and trace-validated on tested paths. The rest of the plugin (catalog operations, GenQuery compilation, ACL filtering, the iRODS plugin ABI) is hand-written C++ (part of ~32.4k LOC across both iRODS plugins): tested and reviewed, not proven. See [ASSURANCE.md](https://github.com/jasoncoposky/project_dendron/blob/main/docs/ASSURANCE.md).

### Standalone CLI Examples (`irods-morphekvg-verify`)

```bash
# Validate server_config.json database stanza offline
./build/irods-morphekvg-verify validate-config /etc/irods/server_config.json

# Inspect compiled Dendron pushdown plan (seed strategy, traversal hops, predicate & lens bytecode sizes)
./build/irods-morphekvg-verify compile-query \
  "SELECT DATA_NAME, RESC_NAME WHERE COLL_NAME = '/tempZone/home/rods' AND DATA_NAME = 'a.txt'"

# Check whether a GenQuery2 predicate is provably UNSAT via Z3 (0-RPC short-circuit)
./build/irods-morphekvg-verify check-unsat \
  "SELECT DATA_NAME WHERE DATA_SIZE > '1000' AND DATA_SIZE < '500'"

# Probe a live morphekvg_server endpoint
./build/irods-morphekvg-verify health tcp://127.0.0.1:5555 1
```

### Install & Packaging

```bash
# Stage install tree (installs libmorphekvg.so, libl3kvg.so symlink, and morphekvg_server)
DESTDIR=/tmp/mkvg_stage cmake --install build

# Build Debian package (provides/replaces irods-database-plugin-l3kvg)
cpack --config build/CPackConfig.cmake -G DEB
```

---

## Deployment & Migration from Legacy `l3kvg`

`irods_database_plugin_morphekvg` is a drop-in replacement for legacy `irods_database_plugin_l3kvg`:

1. **Compatibility Symlink:** Both the build tree and `cmake --install` create `libl3kvg.so -> libmorphekvg.so` in `lib/irods/plugins/database/`, so existing iRODS servers configured with `"technology": "l3kvg"` load `libmorphekvg.so` seamlessly.
2. **Configuration (`server_config.json`):** Use `plugin_configuration.database.morphekvg` (with automatic fallback to legacy `plugin_configuration.database.l3kvg` if present):
   ```json
   "plugin_configuration": {
     "database": {
       "technology": "morphekvg",
       "morphekvg": {
         "endpoints": ["tcp://127.0.0.1:5555"],
         "local_cluster_id": 1,
         "timeout_ms": 5000
       }
     }
   }
   ```
   Endpoints can also be overridden via the `IRODS_MORPHEKVG_ENDPOINTS` environment variable (comma-separated list of ZeroMQ endpoints).

---

## Measured Real-`morphekvg_server` Microbenchmarks

Exact numbers measured against a real ephemeral `morphekvg_server` (`build/bench_morphekvg_micro` and `build/test_e2e_lite3_zero_copy_benchmark`, Release `-O3`, `MORPHEKVG_PLUGIN_ENABLE_Z3=ON`, client caches flushed before every timed query):

| Benchmark | Scale / Workload | Measured Latency | Throughput | Verified RPCs |
|---|---|---:|---:|---:|
| **`ils -r` subtree walk** | 200 objects (25 colls) | **14.754 ms** median | **13,489.6 rows/s** | **1** |
| **`ils -r` subtree walk** | 1,000 objects (61 colls) | **17.118 ms** median | **45,850.1 rows/s** | **1** |
| **`irm -rf` batched delete** | 200 objs + 25 colls + 200 repls + 200 AVUs | **19.334 ms** total | **10,344.3 objs/s** | **18** (12.5x fewer vs. 225) |
| **`irm -rf` batched delete** | 1,000 objs + 61 colls + 1,000 repls + 1,000 AVUs | **124.488 ms** total | **8,032.9 objs/s** | **73** (14.5x fewer vs. 1,061) |
| **`PropertyIndex` AVU `BETWEEN`** | 1,000 AVUs → 100 rows | **15.257 ms** median | 64.8 q/s | **1** |
| **`PropertyIndex` AVU `>`** | 1,000 AVUs → 50 rows | **14.985 ms** median | 66.9 q/s | **1** |
| **`PropertyIndex` AVU unit `=`** | 1,000 AVUs → 100 rows | **13.055 ms** median | 76.0 q/s | **1** |
| **Z3 UNSAT short-circuit** | `DATA_SIZE > 1000 AND DATA_SIZE < 500` (500 iters) | **13,416.58 µs** median | 71.7 q/s | **0** |
| **Zero-copy `EXECUTE_DENDRON_AST` vs. JSON** | 200 × 300-row queries (`bench_morphekvg_micro`) | **2.004 ms** vs. 2.578 ms | **145,725 rows/s** | **1.25x** speedup (100% parity) |
| **Zero-copy E2E (`test_e2e_lite3_zero_copy_benchmark`)** | 200 × 300-row queries | **294.102 ms** vs. 384.126 ms | **204,011 rows/s** | **1.31x** speedup (100% parity) |

See the full benchmark report and 3-way Docker comparison harness instructions (`pg16` vs. `l3kvg` vs. `morphekvg`) in [benchmarks/BENCHMARK_MORPHEKVG_DENDRON.md](benchmarks/BENCHMARK_MORPHEKVG_DENDRON.md).

---

## Documentation

- **Unified Architecture Design Spec:** [docs/superpowers/specs/2026-12-31-irods-dendron-morphekvg-design.md](docs/superpowers/specs/2026-12-31-irods-dendron-morphekvg-design.md)
- **Phase 1 Implementation Plan (`project_morphekvg` Server, `RemoteClient` & Dendron Pushdown):** [docs/superpowers/plans/2026-12-31-phase1-morphekvg-server-client-dendron.md](docs/superpowers/plans/2026-12-31-phase1-morphekvg-server-client-dendron.md) *(Completed — `project_morphekvg` `fe29882`)*
- **Phase 2 Implementation Plan (`irods` `irods6` → `project_morphe` + `project_dendron`):** [docs/superpowers/plans/2026-12-31-phase2-irods-dendron-morphe.md](docs/superpowers/plans/2026-12-31-phase2-irods-dendron-morphe.md) *(Completed — `irods` `irods6` `1325fa752`)*
- **Phase 3 Implementation Plan (`irods_database_plugin_morphekvg`):** [docs/superpowers/plans/2026-12-31-phase3-morphekvg-db-plugin.md](docs/superpowers/plans/2026-12-31-phase3-morphekvg-db-plugin.md) *(Completed)*
- **Benchmark Report:** [benchmarks/BENCHMARK_MORPHEKVG_DENDRON.md](benchmarks/BENCHMARK_MORPHEKVG_DENDRON.md)
