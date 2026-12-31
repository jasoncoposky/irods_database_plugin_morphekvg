# iRODS 6 AST Builder → `project_dendron` & `project_morphekvg` Unified Architecture Design

**Date:** 2026-12-31
**Scope:** Multi-repo architectural unification across `project_morphekvg`, `irods` (`irods6`), and the new [`irods_database_plugin_morphekvg`](https://github.com/jasoncoposky/irods_database_plugin_morphekvg) repository.
**Status:** Design Specification (Ready for Implementation Planning)

---

## 1. Goals & Architectural Thesis

Modernize the iRODS 6 Hexagonal catalog stack end-to-end onto the Z3-verified Telos + Morphe + Dendron substrate, retiring all legacy `l3kvg`, `L3KV`, and `lib/lite3-cpp` dependencies:

1. **Single Canonical AST Across Core & Plugins (`project_dendron`):** Replace the hand-rolled `std::variant` AST inside `irods` (`genquery2_ast_types.hpp` + `atomic_apply_database_operations.hpp`) with flat-arena, 3-tier validated `dendron::AstModule` IR (`irods.genquery@1` + `irods.dml@1` + `core.*`) while keeping the ergonomic C++ fluent builder API (`builder::select`, `col(...)`, `insert_into`, `update`, `remove_from`) source-compatible for all ~28 server call sites and 93 Catch2 unit tests.
2. **Unified Zero-Copy Binary Substrate (`project_morphe`):** Upgrade `irods_common` from legacy `../lib/lite3-cpp` to `project_morphe` (preserving `namespace lite3cpp` ABI while gaining the Z3-verified `morphe_telos` B-tree core).
3. **Domain-Agnostic Graph Server & Dendron Pushdown (`project_morphekvg`):** Close the missing multi-process client/server gap in `project_morphekvg` by adding a Z3-verified Telos RPC framing module (`morphekvg_rpc`), standalone ZMQ ROUTER `morphekvg_server`, fork-safe `morphekvg::RemoteClient`, `Engine::atomic_incr`, flat-row streaming, and generic server-side **`dendron::BytecodeVM`** predicate evaluation + **`lite3.lens@1` `CompiledLens`** zero-copy row projection.
4. **Clean-Slate `irods_database_plugin_morphekvg` Repository (`libmorphekvg.so`):** Build a modular, zero-legacy catalog plugin on `project_morphekvg` + `project_dendron`, adopting `morphekvg::PropertyIndex` for numeric/string/unit AVU queries, closing the `ils -r` (`0.82x`) and `irm -rf` (`0.95x`) bottlenecks, and shipping an optional `libl3kvg.so` compatibility symlink.

### Non-Goals
- No changes to the client-facing iRODS wire protocol (`NATIVE_PROT`, `XML_PROT`, `JSON_PROT`, `LITE3_PROT`) or GenQuery2 DSL grammar syntax.
- No iRODS-specific table, ACL, or ticket logic inside `project_morphekvg` — `project_morphekvg` remains 100% domain-agnostic (serving Lithos, Prisma, and iRODS equally).
- Keep `/home/darkfell/dev/irods_database_plugin_l3kvg` untouched as an A/B benchmark and differential parity baseline.

---

## 2. End-to-End Architecture Overview

```mermaid
flowchart TB
    subgraph IRODS["Phase 2: /home/darkfell/dev/irods (branch: irods6)"]
        PROD["Producers (Source-Compatible Facades)<br/>builder::select/insert/update/remove · Bison parser.y<br/>genquery1_to_genquery2_ast · atomic_apply_database_operations"]
        DIAL["irods.genquery@1 + irods.dml@1 + core.*<br/>dendron::AstModule · 3-Tier Validator · PassManager · dendron_codec_lite3"]
        SQL["plugins/database (SQL/ODBC)<br/>genquery2_sql.cpp + atomic_apply_sql.cpp<br/>(walks dendron::NodeView -> nanodbc)"]
        PROD --> DIAL
        DIAL -->|"const genquery2::statement* / Lite3 Buffer"| SQL
    end

    subgraph PLUGIN["Phase 3: /home/darkfell/dev/irods_database_plugin_morphekvg (libmorphekvg.so)"]
        OPS["plugin/db_plugin.cpp (Hexagonal irods::database ops)"]
        COMP["compiler/dendron_query_compiler<br/>Pass 1: Index/PropertyIndex Seed · Pass 2: Graph Route · Pass 3: Dendron Predicate + Lens"]
        CAT["catalog/{store,entities,metadata_acl,query,dml}<br/>MutationBatch · Continuation Cache · Fork-Safe Client"]
        OPS --> COMP --> CAT
    end

    subgraph MKVG["Phase 1: /home/darkfell/dev/project_morphekvg"]
        CLI["morphekvg::RemoteClient (Thread-safe ZMQ DEALER pool + reset_after_fork)"]
        SRV["morphekvg_server (ZMQ ROUTER + Telos-verified morphekvg_rpc framing)"]
        DVM["Dendron Query Executor (morphekvg.row@1 BytecodeVM + ExecLimits + CompiledLens)"]
        ENG["morphekvg::Engine (AdjacencyStore · SIMDFilter · PropertyIndex · MutationBatch · CdcBus)"]
        CLI -->|"ZMQ Frames"| SRV
        SRV --> DVM --> ENG
        SRV --> ENG
    end

    DIAL -->|"DATABASE_OP_EXECUTE_GENQUERY2_BUFFER / ATOMIC_APPLY"| OPS
    CAT --> CLI
    ENG --> SUB["project_morphekv + project_morphe (Telos-Verified B+Tree / WAL / Lite3)"]
```

---

## 3. Phase 1 Design: `project_morphekvg` Server, `RemoteClient` & Dendron Pushdown

### 3.1 Verified RPC Wire Framing (`telos/modules/morphekvg_rpc.telos`)
Add a 15th Z3-verified module to `project_morphekvg/telos/telos.workspace.json`:
- Defines a fixed 24-byte little-endian binary request/response frame header:
  - `magic` (`u32`, `0x4D4B5647` `"MKVG"`), `version` (`u16`, `1`), `opcode` (`u8`), `flags` (`u8`), `cluster_id` (`u32`), `payload_len` (`u32`), `request_id` (`u64`).
- Exports verified C-ABI functions (`morphekvg_rpc_encode_header`, `morphekvg_rpc_decode_header`, `morphekvg_rpc_validate_opcode`, `morphekvg_rpc_validate_frame_bounds`) proving:
  - Zero out-of-bounds slice accesses (`slice_bounds_proved`, `0` bounds traps).
  - Exact `payload_len <= max_frame_bytes` (default 64 MiB cap) and strict opcode whitelist before any deserialization runs.
  - Round-trip header decode-after-encode identity (`ensures`).

### 3.2 Engine & Query Extensions (`include/morphekvg/engine.hpp`, `query.hpp`)
- **`Engine::atomic_incr(std::string_view key, int64_t delta)`**:
  - Sharded per-key-hash mutex (`64` stripes) wrapping a `morphekv::Engine::cas_put` loop over a little-endian `i64` payload stored at `key`, returning the post-increment `int64_t` (persisted atomically in WAL).
- **`Query::execute_to_flat_buffer(lite3cpp::Buffer& out)`**:
  - Streams projected rows directly into a single zero-copy `lite3cpp::Buffer` with root `Object{"rows": Array<Array<Scalar>>}` — matching `irods::experimental::genquery2::rows_buffer_view` without intermediate per-row `std::vector` or JSON allocation.
- **`Query::resume(const std::vector<uint64_t>& starting_nodes, lite3cpp::BufferView plan, lite3cpp::Buffer& out)`**:
  - Supports `starting_nodes` OR server-side `start_index_prefix` (raw KV prefix scan OR `PropertyIndex` string/numeric-range/unit lookup), multi-hop `steps`, `group_by`, `order_by`, `distinct`, `limit`/`offset`, flat-row output (`flat_rows: true`), and optional embedded Dendron predicate & lens payloads.

### 3.3 Domain-Agnostic Dendron Query Executor (`include/morphekvg/dendron_query.hpp`)
Binds a minimal, frozen **`morphekvg.row@1`** dialect reusing `dendron_dialects` (`core.{literal,logic,cmp,arith,control}`):
- **`morphekvg.row.field(name: str)`** — zero-copy `lite3cpp::BufferView` field lookup on the active vertex/joined-row buffer (returns `Value::from_string` borrowed `std::string_view`, `i64`, `f64`, `bool`, or `Null`).
- **`morphekvg.row.like(lhs, pattern: str)`** — SQL `%`/`_` wildcard match (delegated to Telos-verified `dendron_match`).
- **`morphekvg.row.is_null(lhs)`** — null/missing field test.
- **`morphekvg.row.has_edge(label: str, target_id: i64)`** — O(log deg) adjacency existence check against `AdjacencyStore`.

Execution flow inside `morphekvg_server`:
1. Decode the Lite3-encoded predicate `AstModule` via `dendron::decode_lite3(pred_view, *row_schema, {.verify_fingerprint = true})`.
2. Look up the compiled `BytecodeProgram` (or opt-in `AsyncNativeHandle` `.so` if `DENDRON_BUILD_NATIVE=ON` and hit count exceeds threshold) in a bounded **SHA-256 LRU program cache** (default 512 entries, avoiding re-validation/re-compilation on repeated queries).
3. On cache miss: run 3-tier `Validator` + `PassManager` (`ConstantFold`, `NormalizeInSets`, `BindLocals`) + `compile_bytecode`.
4. Evaluate each candidate row with a reusable stack-allocated `dendron::EvalFrame` under pinned `ExecLimits` (`max_steps = 10000`, `max_depth = 32`, `max_output_bytes = 64 MiB`) — **0 heap allocations per row**.
5. If a Lite3-encoded `lite3.lens@1` projection/redaction lens is attached (likewise SHA-256 LRU cached), run `CompiledLens::apply(row_view, out_buf, frame, ctx_view)` to project, compute `CONCAT`, or redact fields directly into the flat output buffer.

### 3.4 ZMQ Server (`src/server/morphekvg_server_main.cpp`) & Client (`include/morphekvg/remote_client.hpp`)
- **`morphekvg_server` CLI**:
  `morphekvg_server --db <dir> --bind tcp://127.0.0.1:5555 --cluster-id 1 --threads 8 [--cdc-pub tcp://127.0.0.1:5558] [--enable-native-jit]`
- **Wire Opcode Table (Validated by `morphekvg_rpc.telos`)**:

| Opcode | Name | Request Payload (Lite3 / Binary) | Response Payload |
| :---: | :--- | :--- | :--- |
| `'H'` | `HEALTH` | empty | `{"ok": true, "cluster_id": u32, "nodes": u64}` |
| `'G'` | `GET_NODE` | `u64 vid` | raw `lite3cpp::Buffer` node payload (or `NOT_FOUND`) |
| `'P'` | `PUT_NODE` | `u64 vid` + Lite3 payload | status |
| `'D'` | `DEL_NODE` | `u64 vid` | status |
| `'B'` | `EXEC_BATCH` | serialized `MutationBatch` ops | status + applied count |
| `'N'` | `OUT_NEIGHBORS` | `u64 vid`, `label`, `min_weight` | packed `(u64 dst, f32 weight)[]` |
| `'I'` | `IN_NEIGHBORS` | `u64 vid`, `label` | packed `(u64 src, f32 weight)[]` |
| `'K'` | `GET_RAW_KEY` | raw key bytes | raw value bytes (or `NOT_FOUND`) |
| `'S'` | `PREFIX_SCAN` | prefix bytes, optional `limit`, `keys_only` | Lite3 array of `[key, val]` or `[key]` |
| `'X'` | `PROP_INDEX_SCAN` | `PropertyIndex` query (eq / prefix / numeric range / unit) | packed `u64[]` vertex IDs |
| `'+'` | `ATOMIC_INCR` | key bytes + `i64 delta` | `i64 new_value` |
| `'M'` | `MULTI_READ` | `GraphReadOp[]` (`NodePayload`, `OutNeighbors`, `InNeighbors`, `RawKey`, `PrefixScan`) | ordered `GraphReadResult[]` |
| `'R'` | `RESUME_QUERY` | `u64[] starting_nodes` + Lite3 query plan (with optional Dendron predicate & lens) | flat-row or object-row `lite3cpp::Buffer` |
| `'Q'` | `DENDRON_QUERY` | Lite3 Dendron execution envelope (`seed`, `steps`, `predicate_l3`, `lens_l3`, `ctx_l3`, `sort`/`group`/`limit`/`offset`) | flat-row `lite3cpp::Buffer` |

- **`morphekvg::RemoteClient`**:
  - Thread-local ZMQ `DEALER` socket pool per peer endpoint (`add_peer(cluster_id, endpoint)`), configurable `timeout_ms` (default 30s), automatic socket reconnect on timeout, and explicit **`reset_after_fork()`** (closes inherited sockets without `zmq_ctx_destroy` deadlock in forked iRODS agent children, then lazily re-initializes).
  - Exposes typed C++20 methods: `get_node_payload`, `get_neighbors`, `get_in_neighbors`, `get_raw_key`, `get_prefix_entries`, `scan_property_index`, `atomic_incr`, `execute_multi_read`, `execute_batch`, `resume_query_buffer`, and `execute_dendron_query`.

### 3.5 Phase 1 Error Handling & Tests
- **Fail-closed:** Any malformed frame header, unknown opcode, oversized frame (`> 64 MiB`), invalid Dendron schema fingerprint, or `ExecLimits` exhaustion returns a typed error frame without mutating engine state or crashing worker threads.
- **CTests added to `project_morphekvg`:**
  1. `morphekvg_rpc` verified by `telos ws verify` + `telos ws test` (`0` failed VCs, `0` slice-OOB traps).
  2. `test_morphekvg_server_client`: multi-threaded ZMQ integration covering all 14 opcodes, `MutationBatch` atomicity, `execute_multi_read`, `atomic_incr` monotonic concurrency, `PropertyIndex` numeric/unit range queries, and `fork()` + `reset_after_fork()` safety.
  3. `test_morphekvg_dendron_query`: zero-alloc `BytecodeVM` predicate evaluation, SHA-256 program cache hit/miss, `CompiledLens` flat-row projection + `CONCAT`, `ExecLimits` budget rejection, and CDC event emission.

---

## 4. Phase 2 Design: `irods` (`irods6`) → `project_morphe` + `project_dendron`

### 4.1 CMake & Substrate Integration (`CMakeLists.txt`, `lib/core/CMakeLists.txt`)
- Replace `IRODS_LITE3_CPP_SOURCE_DIR` (`../lib/lite3-cpp`) with **`IRODS_MORPHE_DIR`** (default `${CMAKE_IRODS_SOURCE_DIR}/../project_morphe`):
  - Links `morphe` (with `MORPHE_USE_TELOS=AUTO`, `LITE3CPP_DISABLE_OBSERVABILITY`), preserving `namespace lite3cpp` and installing `project_morphe/include/` under `irods-dev`.
- Add **`IRODS_DENDRON_DIR`** (default `${CMAKE_IRODS_SOURCE_DIR}/../project_dendron`):
  - Embeds `dendron_core`, `dendron_dialects`, `dendron_codec_lite3`, and `dendron_lens_lite3` (with `DENDRON_BUILD_CLI=OFF`, `DENDRON_BUILD_TESTS=OFF`, `DENDRON_ENABLE_Z3=OFF` by default in `irods_common` to avoid forcing `libz3` runtime linkage on client binaries, while allowing plugins/tests to opt in).
  - Non-polymorphic value/struct ABI in `dendron_core` cleanly bridges `-fno-rtti -fno-exceptions` static libraries into Clang 16 `-Werror` `irods_common` / `irods_server` / `irods_client`.
  - Installs `genquery2_dendron_dialect.hpp` and Dendron public headers under `irods-dev` so external database plugins share the exact frozen schema fingerprint.

### 4.2 Frozen iRODS Dendron Dialects (`lib/core/include/irods/genquery2_dendron_dialect.hpp`)
Singleton `const dendron::Schema& irods::experimental::genquery2::dendron_schema()` composing Dendron's standard `core.{literal,logic,cmp,arith,control}` with:

- **`irods.genquery@1` Dialect:**
  - `irods.genquery.select` — attrs: `from_entity: str`, `distinct: bool`; named children: `projections` (`list`), `where` (optional bool expr), `group_by` (optional `list`), `order_by` (optional `list`), `range` (optional `range`).
  - `irods.genquery.col` — attrs: `name: str`, `type_name: str` (optional SQL `CAST`).
  - `irods.genquery.fn` — attrs: `name: str`, `distinct: bool`; variadic children: args (`col` | `fn` | `core.literal.*`).
  - `irods.genquery.like` — attrs: `pattern: str`, `negated: bool`; child: `lhs`.
  - `irods.genquery.between` — attrs: `low: str`, `high: str`, `negated: bool`; child: `lhs`.
  - `irods.genquery.is_null` — attrs: `negated: bool`; child: `lhs`.
  - `irods.genquery.sort_expr` — attrs: `ascending: bool`; child: `expr`.
  - `irods.genquery.range` — attrs: `offset: str`, `limit: str`.
  - `irods.genquery.list` — variadic container for projections / group_by / order_by / `IN` lists.
- **`irods.dml@1` Dialect:**
  - `irods.dml.batch` — variadic ordered sequence of `insert` / `update` / `remove` statements executed in one atomic transaction.
  - `irods.dml.insert` — attrs: `target_entity: str`; child: `assignments` (`list` of `assign`).
  - `irods.dml.update` — attrs: `target_entity: str`; children: `assignments` (`list` of `assign`), `where` (optional bool expr).
  - `irods.dml.remove` — attrs: `target_entity: str`; child: `where` (optional bool expr).
  - `irods.dml.assign` — attrs: `column: str`, `value: str` (plus optional `is_null: bool`).

- **Tier-3 Domain Validator & `PassManager`:**
  - Enforces non-empty `projections` on `select`, non-empty `target_entity` on DML, bounded node/depth budgets (`max_nodes = 4096`, `max_depth = 64`), and valid `where` predicate types.
  - Runs `dendron::constant_fold` + `dendron::normalize_in_sets` automatically at statement build time.
- **Lite3 Wire Codec:**
  - `encode_statement_lite3(const statement&, lite3cpp::Buffer&)` and `decode_statement_lite3(lite3cpp::BufferView)` wrap `dendron::encode_lite3` / `decode_lite3` with strict `schema_fingerprint` verification.

### 4.3 Source-Compatible Fluent Facade & Statement Representation
- **`genquery2::statement`** (`lib/core/include/irods/genquery2_ast_types.hpp`):
  - Holds `std::shared_ptr<const dendron::AstModule> module_` and `dendron::NodeId root_`.
  - Exposes `kind()` (`Select` | `Insert` | `Update` | `Remove` | `DmlBatch`), `ast()`, `root()`, `is_select()`, `is_dml()`, `is_batch()`, and `schema_fingerprint()`.
- **Fluent Builders & Adapters** (`genquery2_builder.hpp`, `parser.y`, `genquery1_ast_adapter.cpp`, `atomic_apply_database_operations.hpp`):
  - `builder::select(...)`, `col(...)`, `condition_builder`, `insert_into(...)`, `update(...)`, `remove_from(...)`, Bison `parser.y`, and `genquery1_to_genquery2_ast(...)` construct nodes directly via `dendron::AstBuilder`, run `Validator` + `PassManager`, and return `genquery2::statement`.
  - Existing ~28 server call sites (`try_execute_buffer`, `chl_execute_genquery2_buffer`, `atomic_apply_database_operations`) remain source-compatible.
  - `dml_batch_to_statement(const std::vector<dml::operation_type>&)` lowers `atomic_apply_database_operations` onto an `irods.dml.batch` `genquery2::statement`, allowing database plugins to handle atomic DML directly via `dendron::NodeView` (while preserving the existing `DATABASE_OP_ATOMIC_APPLY` signature for backward compatibility alongside an optional `DATABASE_OP_EXECUTE_DENDRON_DML` / `statement`-based path).
  - `to_query_string(const statement&)` traverses `dendron::NodeView` to format GenQuery2 DSL strings for cross-zone redirects.

### 4.4 SQL/ODBC Database Plugin Refactor (`server/genquery2/src/genquery2_sql.cpp`, `plugins/database/`)
- Refactor `genquery2::to_sql(const statement&, const options&)` to traverse `dendron::NodeView`:
  - Maps `core.logic.{and,or,not}`, `core.cmp.{eq,ne,lt,le,gt,ge,in}`, `irods.genquery.*`, and `irods.dml.*` directly into parameterized SQL (`?` bindings) + the existing Boost Graph join planner.
  - Preserves the 3-tier `rodsadmin` privilege invariant (`opts.admin_mode` mandatory for `Insert`/`Update`/`Remove`/`DmlBatch`).
- Refactor `plugins/database/src/atomic_apply_sql.cpp` to lower `irods.dml.batch` `NodeView`s through the same validated allowlist and `nanodbc::transaction`.

### 4.5 Phase 2 Error Handling & Verification
- Any `Validator` failure throws/returns `SYS_INVALID_INPUT_PARAM` with the exact Dendron `Diagnostic` path & message before invoking any database plugin.
- **Verification in `/home/darkfell/dev/irods/build` (Clang 16, `-Werror`):**
  - Build `all-lib`, `all-server`, `all-plugins-database`, and run Catch2 targets: `irods_genquery2_builder`, `irods_genquery2_dml_ast`, `irods_genquery2_sql_dml`, `irods_genquery2_ast_dispatch`, `irods_rc_genquery2`, `irods_genquery1_flex_bison_parser`, `irods_nanodbc_executor`, `irods_lite3_internal_structs`, `irods_lite3_wire_transcoder`, plus all 7 `irods_chl_*_modern` suites.
  - Add new Catch2 test `irods_genquery2_dendron_roundtrip` verifying Lite3 `encode_statement_lite3`/`decode_statement_lite3` round-trip, fingerprint tamper rejection, depth/cycle budget rejection, and constant-folding optimization.

---

## 5. Phase 3 Design: New `irods_database_plugin_morphekvg` Repository

Clone and initialize [`https://github.com/jasoncoposky/irods_database_plugin_morphekvg`](https://github.com/jasoncoposky/irods_database_plugin_morphekvg) at `/home/darkfell/dev/irods_database_plugin_morphekvg`.

### 5.1 Repository Layout & Build Targets
```text
irods_database_plugin_morphekvg/
├── CMakeLists.txt                       # Links project_morphe, project_morphekv, project_morphekvg, project_dendron, irods
├── include/irods/morphekvg/
│   ├── binary_key.hpp                   # EntityType (13 types) + SnowflakeID via morphekvg::FederationID
│   ├── catalog_models.hpp               # POD entity models
│   ├── dendron_query_compiler.hpp       # irods.genquery@1 / irods.dml@1 -> MorpheKVG QueryPlan / DmlPlan
│   └── catalog_store.hpp                # CatalogFacade pImpl over morphekvg::RemoteClient
├── src/
│   ├── compiler/
│   │   ├── schema_tables.cpp            # COLUMN_NAME_MAP (~270 cols) & ROUTING_TABLE (72 graph routes)
│   │   └── dendron_query_compiler.cpp   # 3-pass compiler: Index Seed + Graph Route + Dendron Predicate/Lens
│   ├── catalog/
│   │   ├── catalog_store.cpp            # RemoteClient, fork reset, TTL caches, write-gen counter
│   │   ├── catalog_entities.cpp         # Zone, User, Group, Resc, Coll, DataObj, Replica, Token, Config, SpecQuery, Rule
│   │   ├── catalog_metadata_acl.cpp     # AVUs (PropertyIndex string/numeric/unit), ACLs, Tickets
│   │   ├── catalog_query.cpp            # Single-RPC execute_dendron_query, zero-copy Buffer move, LRU continuation cache
│   │   └── catalog_dml.cpp              # irods.dml@1 single & atomic batch -> MutationBatch + subtree unlink
│   └── plugin/
│       ├── db_plugin.cpp                # plugin_factory, init_morphekvg_catalog, pthread_atfork
│       ├── db_ops_query.cpp             # DATABASE_OP_EXECUTE_GENQUERY2_BUFFER, GENQUERY2, SPECIFIC_QUERY
│       ├── db_ops_dml.cpp               # DATABASE_OP_ATOMIC_APPLY + minimal legacy compat ops
│       └── db_ops_lifecycle.cpp         # OPEN, CLOSE, COMMIT, ROLLBACK, GET_CATALOG_VERSION, INITIALIZE_CATALOG
├── tests/                               # Real morphekvg_server harness + 31 ported GTest suites + new Dendron/PropertyIndex tests
└── benchmarks/                          # 3-way benchmark harness (Vanilla 5.1 PG16 vs Legacy L3KVG vs MorpheKVG+Dendron)
```

- **Build artifacts:** `libmorphekvg.so` + CMake install symlink `libl3kvg.so -> libmorphekvg.so` (drop-in compatibility for existing `server_config.json` files) + CPack `.deb` package.

### 5.2 Three-Pass Dendron Query Compilation (`dendron_query_compiler.cpp`)
Walks `irods.genquery@1` `dendron::NodeView` directly (zero `std::variant` visitors):
1. **Pass 1 — Index & `PropertyIndex` Seeding:**
   - Priority order: exact `COLL_NAME + DATA_NAME` composite key → **`morphekvg::PropertyIndex`** AVU scan (exact string, sortable IEEE-754 numeric range `>`/`<`/`BETWEEN`, or unit match on `META_*_ATTR_{NAME,VALUE,UNITS}`) → `COLL_NAME = X OR LIKE 'X/%'` subtree prefix (`idx:DataObject:pn:` / `idx:Collection:path:`) → exact ID/name lookup → zone root fallback.
2. **Pass 2 — Multi-Hop Graph Routing:**
   - Resolves root entity and shortest multi-hop edge path via `ROUTING_TABLE` (denormalizing `COLL_NAME`/`COLL_ID` directly from `DataObject` `pn`/`cid` fields to avoid unnecessary `IN_COLLECTION` hops).
3. **Pass 3 — Server-Side Dendron Predicate & `CompiledLens` Lowering:**
   - Translates residual WHERE predicates into a **`morphekvg.row@1`** `dendron::AstModule` serialized via `dendron::encode_lite3` (executed zero-alloc in `morphekvg_server`'s `BytecodeVM` with `_access_user` ACL enforcement injected for non-admin sessions).
   - Translates projections, `CONCAT`, cell normalization, and ticket restrictions into a **`lite3.lens@1`** `CompiledLens` serialized via `dendron::encode_lite3`, emitting flat-row `lite3cpp::Buffer`s directly from `morphekvg_server` so `db_execute_genquery2_buffer_op` performs a single zero-copy `std::move` into `*_output`.
   - **Optional Z3 Short-Circuit (`-DMORPHEKVG_PLUGIN_ENABLE_Z3=ON`):** Runs `dendron_smt_z3` on compound WHERE predicates; if `UNSAT` (contradiction), immediately returns an empty `lite3cpp::Buffer` with 0 ZMQ RPCs.

### 5.3 Closing the Known Benchmark Bottlenecks
1. **`ils -r` (`0.82x` at `1k` in legacy L3KVG → target `>2.0x`):**
   - Recognize recursive subtree queries (`COLL_NAME = P OR COLL_NAME LIKE 'P/%'`) and satisfy them in a **single `Q` (`DENDRON_QUERY`) RPC** using `idx:Collection:path:P/` and `idx:DataObject:pn:P/` prefix seeding + server-side `CompiledLens` flat-row projection + thread-local continuation cache (`tl_cont_cache`), eliminating the ~100 sequential round-trips per recursive listing.
2. **`irm -rf` (`0.95x` at `1k` in legacy L3KVG → target `>3.0x`):**
   - Batch pre-delete metadata/edge lookups via `execute_multi_read` and commit node, edge, raw-index, and `PropertyIndex` deletions in chunked atomic `MutationBatch` RPCs instead of 1-RPC-per-object deletes.

### 5.4 Verification & 3-Way Benchmarking
- **Real `morphekvg_server` Test Harness (`tests/morphekvg_test_fixture.hpp`):** Spawns an ephemeral local `morphekvg_server` on a free TCP port for every test suite — retiring the 1,024-line hand-rolled `MockL3KVGServer` emulator so every unit and integration test exercises the real Telos-verified `morphekvg::Engine` and `BytecodeVM`.
- **Test Suites:**
  - Port all 31 GTest suites from `irods_database_plugin_l3kvg` (`test_plugin_{identity,data,acls,metadata,federation,resources,collections,misc,environment,genquery2}`, `test_catalog_facade_dml`, `test_gq2_dml_compiler`, `test_repro_{imkdir,icp}`, `test_real_morphekvg_integration`, `test_e2e_lite3_zero_copy_benchmark`, etc.).
  - Add new suites: `test_property_index_avu_ranges` (numeric `>`/`<`/`BETWEEN` + units), `test_dendron_pushdown_and_lens` (server-side `BytecodeVM` + `CompiledLens` + `ExecLimits` guard), `test_z3_contradiction_short_circuit`, and `test_subtree_walk_and_batch_delete`.
- **3-Way Head-to-Head Benchmark:** Run `benchmarks/bench_catalog_comparison.py` across `test_small`, `1k`, and `10k` tiers comparing **Vanilla iRODS 5.1.0 + PostgreSQL 16**, **iRODS 6 + legacy L3KVG**, and **iRODS 6 + MorpheKVG + Dendron**, verifying both zero regressions and positive speedups on `ils -r` and `irm -rf`.

---

## 6. Execution & Rollout Order

| Phase | Repository | Exit Gate Before Advancing |
| :---: | :--- | :--- |
| **Phase 1** | `/home/darkfell/dev/project_morphekvg` | `telos ws verify` + `telos ws test` (`15/15` modules, `0` failed VCs); all existing + 3 new CTests (`morphekvg_rpc`, `server_client`, `dendron_query`) passing. |
| **Phase 2** | `/home/darkfell/dev/irods` (`irods6`) | Clean Clang 16 `-Werror` build against `project_morphe` + `project_dendron`; all GenQuery2/DML/SQL/Lite3/CHL Catch2 suites passing (`0` regressions). |
| **Phase 3** | `/home/darkfell/dev/irods_database_plugin_morphekvg` | `libmorphekvg.so` (+ `libl3kvg.so` symlink) built cleanly with zero legacy `l3kvg`/`L3KV`/`lib/lite3-cpp` references; all ported + new GTest suites passing against real `morphekvg_server`; 3-way benchmark report published. |
