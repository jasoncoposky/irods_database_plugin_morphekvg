# Phase 3 Implementation Plan: Clean-Slate `irods_database_plugin_morphekvg`

> **For agentic workers:** REQUIRED SUB-SKILL: Use `subagent-driven-development` to implement this plan task-by-task with fresh implementers and two-stage Spec + Code Review after every task.

**Goal:** Build the clean-slate, modular iRODS 6 database plugin in `/home/darkfell/dev/irods_database_plugin_morphekvg` (`libmorphekvg.so` + `libl3kvg.so` compatibility symlink), consuming `DATABASE_OP_EXECUTE_DENDRON_AST` (`irods.genquery@1` + `irods.dml@1` `dendron::AstModule`) directly, pushing `morphekvg.row@1` `BytecodeVM` predicates and `lite3.lens@1` `CompiledLens` flat-row projections to `morphekvg_server`, indexing AVUs into `morphekvg::PropertyIndex`, closing the `ils -r` (`0.82x`) and `irm -rf` (`0.95x`) bottlenecks, retiring `MockL3KVGServer` onto a real ephemeral `morphekvg_server` test harness, and shipping a 3-way benchmark harness.

**Architecture:** Hexagonal 3-layer modular C++20 plugin (`compiler/` → `catalog/` → `plugin/`) linking directly against Phase 1 (`project_morphekvg`, `project_morphekv`, `project_morphe`, `project_dendron`) and Phase 2 (`/home/darkfell/dev/irods` `libirods_common.so` + `libirods_server.so`). **Zero legacy `l3kvg::`, `L3KV`, `lib/lite3-cpp`, or `lite3cpp::` references** anywhere in code (all new code uses `morphe::`, `morphekvg::`, `dendron::`).

**Canonical Spec:** [`docs/superpowers/specs/2026-12-31-irods-dendron-morphekvg-design.md`](../specs/2026-12-31-irods-dendron-morphekvg-design.md)

**Key Interfaces Already Built & Verified:**
- **Phase 1 (`project_morphekvg` @ `fe29882`):**
  - `morphekvg::RemoteClient` (`include/morphekvg/remote_client.hpp`): 14 Z3-verified opcodes (`health`, `get_node_payload`, `get_node_payload_raw`, `put_node`, `del_node`, `execute_batch`, `get_neighbors`, `get_in_neighbors`, `get_raw_key`, `get_prefix_entries`, `scan_property_index`, `atomic_incr`, `execute_multi_read`, `resume_query_buffer`, `execute_dendron_query`) + fork-safe `reset_after_fork()`.
  - `morphekvg::DendronQueryExecutor` (`include/morphekvg/dendron_query.hpp`): `morphekvg.row@1` (`field`, `ctx_field`, `like`, `is_null`, `has_edge`), `lite3.lens@1` `CompiledLens`, `seed` types (`nodes`, `kv_prefix`, `prop_index`), `steps` (<= 16), `group_by`, `order_by`, `distinct`, `limit`, `offset`, `flat_rows: true`.
  - `morphekvg_server` binary (`src/server/morphekvg_server_main.cpp`).
- **Phase 2 (`irods` `irods6` @ `1325fa752`):**
  - `libirods_common.so` exports `dendron_schema()`, `classify_dendron_ast()`, `validate_irods_ast()`, `to_dendron_ast()`, `dml_batch_to_dendron_ast()`, `from_dendron_ast()`, `dml_batch_from_dendron_ast()`, `encode_ast_lite3()`, `decode_ast_lite3()`, `to_query_string()`.
  - `libirods_server.so` exports `irods::experimental::genquery2::driver::parse()`.
  - Canonical plugin op (`irods_database_constants.hpp`): `DATABASE_OP_EXECUTE_DENDRON_AST` with signature:
    `(irods::plugin_context&, const dendron::AstModule*, const irods::experimental::genquery2::options*, morphe::Buffer*) -> irods::error`.

**Untouched Reference Oracle:** `/home/darkfell/dev/irods_database_plugin_l3kvg` (read-only reference for iRODS schema columns, graph routes, and legacy `DATABASE_OP_*` semantics — NEVER modify it).

---

## Task 1: Repo Scaffolding, CMake Build, Core Models & Real `morphekvg_server` Test Fixture

**Goal:** Stand up the clean CMake build (`libmorphekvg.so` + `libl3kvg.so` symlink + self-contained `morphekvg_server` target + optional `-DMORPHEKVG_PLUGIN_ENABLE_Z3=ON` + CPack `.deb`), core key/model headers, and the real ephemeral `morphekvg_server` test fixture retiring `MockL3KVGServer`.

**Files to Create:**
- `CMakeLists.txt`
- `include/irods/morphekvg/binary_key.hpp`
- `include/irods/morphekvg/catalog_models.hpp`
- `tests/morphekvg_test_fixture.hpp`
- `tests/test_core_models_and_fixture.cpp`

**Implementation Details:**
1. **`CMakeLists.txt`:**
   - CMake `>= 3.24`, C++20, `CMAKE_POSITION_INDEPENDENT_CODE ON`.
   - Configurable paths: `IRODS_DIR` (`../irods`), `IRODS_BUILD_DIR` (`${IRODS_DIR}/build`), `MORPHEKVG_DIR` (`../project_morphekvg`), `MORPHEKV_DIR` (`../project_morphekv`), `MORPHE_DIR` (`../project_morphe`), `DENDRON_DIR` (`../project_dendron`).
   - Option `MORPHEKVG_PLUGIN_ENABLE_Z3` (default `ON` if `z3` is found via `pkg-config`, else `OFF`).
   - **Subproject ordering (critical for Z3 opt-in without editing `project_morphekvg`):**
     1. Add `project_morphekv` first (`MORPHEKV_BUILD_TESTS OFF`) so `morphe::morphe` and `morphekv::engine` exist.
     2. Add `project_dendron` second (`DENDRON_BUILD_CLI OFF`, `DENDRON_BUILD_TESTS OFF`, `DENDRON_ENABLE_Z3 ${MORPHEKVG_PLUGIN_ENABLE_Z3}`, `LITE3CPP_DIR ${MORPHE_DIR}`) so `dendron_lens_lite3` (and optionally `dendron_smt_z3`) exist before `project_morphekvg` checks `if(NOT TARGET dendron_lens_lite3)`.
     3. Add `project_morphekvg` third (`MORPHEKVG_BUILD_TESTS OFF`, `MORPHEKVG_ENABLE_DENDRON_QUERY ON`).
     4. Define `morphekvg_server` executable (`${MORPHEKVG_DIR}/src/server/morphekvg_server_main.cpp` linked against `morphekvg::engine Threads::Threads`) if `NOT TARGET morphekvg_server` so tests and CPack packaging are 100% self-contained.
   - Build static core library `irods_morphekvg_core` (so unit tests can link compiler/catalog directly without duplicate compilation) and shared plugin `irods_database_plugin_morphekvg` (`PREFIX "lib"`, `OUTPUT_NAME "morphekvg"`, `IRODS_SERVER` define, links `irods_morphekvg_core`, `morphekvg::engine`, `irods_common`, `irods_server`, `fmt`, and `dendron_smt_z3` when `MORPHEKVG_PLUGIN_ENABLE_Z3=ON`).
   - Post-build `cmake -E create_symlink libmorphekvg.so libl3kvg.so` in build dir AND install rule installing `libmorphekvg.so` + `libl3kvg.so` symlink into `lib/irods/plugins/database` and `morphekvg_server` into `bin`.
   - Set `BUILD_RPATH` including `${IRODS_BUILD_DIR}/lib:${IRODS_BUILD_DIR}/server` so `ctest` runs cleanly without manual `LD_LIBRARY_PATH`.
   - Fetch/find GoogleTest (`find_package(GTest QUIET)` with fallback to `FetchContent` v1.17.0 matching `project_morphekvg`), plus a clean `add_morphekvg_test(<name> <sources...>)` helper macro that passes `MORPHEKVG_SERVER_BIN="$<TARGET_FILE:morphekvg_server>"` and `MORPHEKVG_PLUGIN_SO="$<TARGET_FILE:irods_database_plugin_morphekvg>"` and `L3KVG_COMPAT_SO="${CMAKE_CURRENT_BINARY_DIR}/libl3kvg.so"`.
   - CPack `.deb` configuration (`irods-database-plugin-morphekvg`, `Provides: irods-database-plugin-l3kvg`).
2. **`include/irods/morphekvg/binary_key.hpp`:**
   - Namespace `irods::morphekvg_catalog` (using `morphekvg::FederationID`, `XXH3_64bits`).
   - `EntityType` enum (`Zone = 1`, `User = 2`, `Group = 3`, `Resource = 4`, `Collection = 5`, `DataObject = 6`, `Replica = 7`, `Metadata = 8`, `Access = 9`, `Token = 10`, `Rule = 11`, `SpecificQuery = 12`, `Ticket = 13`).
   - `snowflake_id_t = uint64_t`, `make_snowflake_id(uint16_t cluster_id, EntityType type, uint64_t irods_id)` using `morphekvg::FederationID::pack(cluster_id, hash48)` and `entity_type_name(EntityType)` / `parse_entity_type(std::string_view)`.
   - Canonical index key builders (`index_key_id`, `index_key_name`, `index_key_type_prefix`, `index_key_coll_path`, `index_key_data_path`, `index_key_data_parent_name`, `avu_property_scope`) ensuring zero ad-hoc string concatenation bugs across catalog & compiler.
3. **`include/irods/morphekvg/catalog_models.hpp`:**
   - Clean POD structs: `data_object`, `replica`, `collection`, `user`, `resource`, `avu`, `zone`, `rule_exec`, `AclEntry`, `FederatedZone`, `ResultSet`, `CatalogConfig`.
   - Strict namespace rule: ZERO `lite3cpp::` or `l3kvg::` identifiers.
4. **`tests/morphekvg_test_fixture.hpp`:**
   - `MorphekvgServerProcess`: binds an ephemeral IPv4 socket on `127.0.0.1:0` to discover a free TCP port, closes probe socket, creates a unique `/tmp/morphekvg_plugin_test_<pid>_<seq>` dir, `fork()`+`execv()`s `MORPHEKVG_SERVER_BIN --db <dir> --bind tcp://127.0.0.1:<port> --cluster-id <cid> --threads 4`, polls `RemoteClient::health(cid)` with bounded 5s timeout, and in destructor sends `SIGTERM`, `waitpid` (with `SIGKILL` fallback after 3s), and removes the temp dir.
   - `MorphekvgCatalogFixture`: owns `MorphekvgServerProcess` + configured `morphekvg::RemoteClient`.
   - `MorphekvgPluginFixture`: owns `MorphekvgServerProcess`, `dlopen`s `MORPHEKVG_PLUGIN_SO` (or `L3KVG_COMPAT_SO`), invokes `plugin_factory`, tears down cleanly.
5. **`tests/test_core_models_and_fixture.cpp`:**
   - Tests `make_snowflake_id` determinism, cluster extraction, collision-free distinct `EntityType`s for identical numeric IDs, canonical index key helpers, and full real `morphekvg_server` spawn + `health()` + `put_node`/`get_node_payload` + `atomic_incr` + clean teardown.

**Verification Gate (Task 1):**
- `cmake -S /home/darkfell/dev/irods_database_plugin_morphekvg -B /home/darkfell/dev/irods_database_plugin_morphekvg/build -DMORPHEKVG_PLUGIN_ENABLE_Z3=ON`
- `cmake --build build --target morphekvg_server test_core_models_and_fixture -j$(nproc)`
- `ctest --test-dir build -R test_core_models_and_fixture --output-on-failure` (`100%` PASS).
- Commit Task 1 cleanly to `irods_database_plugin_morphekvg`.

---

## Task 2: Schema Tables & 3-Pass Dendron Query/DML Compiler (with `PropertyIndex` + Optional Z3 Short-Circuit)

**Goal:** Implement the complete iRODS catalog schema mapping (`~270` columns, `72+` multi-hop graph routes) and a clean 3-pass compiler that walks `irods.genquery@1` and `irods.dml@1` `dendron::AstModule` directly via `dendron::NodeView` — emitting `DendronQuery` envelopes (`seed`, `steps`, `morphekvg.row@1` `BytecodeVM` predicate, `lite3.lens@1` `CompiledLens` flat-row projection) and `CompiledDmlPlan`s, with optional Z3 unsatisfiability short-circuiting.

**Files to Create:**
- `include/irods/morphekvg/schema_tables.hpp`
- `src/compiler/schema_tables.cpp`
- `include/irods/morphekvg/dendron_query_compiler.hpp`
- `src/compiler/dendron_query_compiler.cpp`
- `tests/test_dendron_compiler.cpp`
- `tests/test_z3_contradiction_short_circuit.cpp`

**Implementation Details:**
1. **`schema_tables.{hpp,cpp}`:**
   - Complete `COLUMN_MAP` (GenQuery1 `COL_*` IDs -> `{entity_type, field_key}`) and `COLUMN_NAME_MAP` (all ~270 GenQuery2 column names including `DATA_*`, `COLL_*`, `USER_*`, `RESC_*`, `ZONE_*`, `META_{DATA,COLL,RESC,USER}_*`, `USER_GROUP_*`, `DATA_ACCESS_*`, `COLL_ACCESS_*`, `RULE_EXEC_*`, `TICKET_*`, `TOKEN_*`, `QUOTA_*`, `SPECIFIC_QUERY_*`, `GRID_CONFIGURATION_*`, `SERVER_LOAD_*`).
   - Complete `ROUTING_TABLE` (all 72+ shortest multi-hop graph paths between entity types, e.g., `DataObject <-> Collection` (`IN_COLLECTION`), `DataObject <-> Replica` (`HAS_REPLICA`), `Replica <-> Resource` (`STORED_ON`), `DataObject/Collection/User/Resource <-> Metadata` (`HAS_METADATA`), `User <-> Group` (`MEMBER_OF`), `User/DataObject/Collection <-> Access` (`HAS_ACCESS`/`GRANTED_TO`), `Ticket <-> DataObject/Collection/User`, `Zone <-> *`).
   - `ENTITY_NAME_MAP` mapping GenQuery2 SQL table/entity names (`R_DATA_MAIN`, `R_COLL_MAIN`, `R_USER_MAIN`, `R_RESC_MAIN`, `R_META_MAIN`, `R_OBJT_METAMAP`, `R_OBJT_ACCESS`, `R_ZONE_MAIN`, `R_RULE_EXEC`, `R_TICKET_MAIN`, `R_TOKN_MAIN`, `R_QUOTA_MAIN`, `R_GRID_CONFIGURATION`, `R_SPECIFIC_QUERY`, `R_USER_GROUP`, etc.) to graph entity types.
   - Helper `resolve_column(std::string_view col_name)` (case-insensitive normalization) and `find_route(std::string_view src, std::string_view dst)`.
2. **`dendron_query_compiler.{hpp,cpp}`:**
   - **Data Structures:**
     - `SeedPlan`: `ExactKey` (single KV index lookup), `ExactComposite` (e.g., `idx:DataObject:path:<C>/<N>`), `SubtreePrefix` (`kv_prefix` + optional `exact_root_key` for `COLL_NAME = P OR COLL_NAME LIKE 'P/%'`), `PropertyIndexScan` (`scope`, `morphekvg::PropertyQuery` supporting `StrEq`, `StrPrefix`, `NumRange`, `UnitEq`), `KvPrefix` (e.g., `idx:type:<Entity>:`), `ExplicitNodes` (caller-provided starting VIDs).
     - `CompiledQuery`: `root_entity`, `root_alias`, `SeedPlan seed`, `bool is_unsat = false`, `bool requires_acl_filter = false`, `morphe::Buffer envelope` (complete Lite3 envelope ready for `RemoteClient::execute_dendron_query`), `std::vector<std::string> output_columns`, `bool has_aggregates = false`, `bool is_distinct = false`.
     - `DmlCondition`, `CompiledDmlPlan` (`Insert` | `Update` | `Remove`, `entity_type`, `properties`, `conditions`).
   - **Pass 1 — AST Walk & Seed Extraction (strictly `dendron::NodeView`):**
     - Validate input `dendron::AstModule` via `irods::experimental::genquery2::validate_irods_ast(mod)`.
     - Walk `projections`, `where`, `group_by`, `order_by`, `range` children of `irods.genquery.select`.
     - Collect referenced entity types + denormalize `COLL_NAME` / `COLL_ID` onto `DataObject` (`pn` / `cid`) when `DataObject` is already referenced and no other `Collection`-only column is needed (avoiding an unnecessary `IN_COLLECTION` hop!).
     - Extract conjunction/disjunction seed candidates in strict priority order:
       1. `COLL_NAME = C AND DATA_NAME = N` → `ExactComposite("idx:DataObject:path:" + C + "/" + N)`.
       2. **`PropertyIndex` AVU Seeding:** When `META_{DATA,COLL,USER,RESC}_ATTR_NAME = A` is paired with:
          - `META_*_ATTR_VALUE = V` → `PropertyOp::StrEq` (and `NumRange` if numeric equality),
          - `META_*_ATTR_VALUE LIKE 'pfx%'` (with no inner `%`/`_`) → `PropertyOp::StrPrefix`,
          - `META_*_ATTR_VALUE > / >= / < / <= / BETWEEN` with finite numeric literal(s) → `PropertyOp::NumRange` (`num_min`, `num_max`, `min_inclusive`, `max_inclusive`),
          - `META_*_ATTR_UNITS = U` → `PropertyOp::UnitEq`.
          Scope is `avu_property_scope(target_entity)` (e.g., `"avu:DataObject"`, `"avu:Collection"`, `"avu:User"`, `"avu:Resource"`).
       3. **Recursive Subtree Recognition (`ils -r` fast path):** Recognizes `(COLL_NAME = 'P' OR COLL_NAME LIKE 'P/%')` or `COLL_NAME LIKE 'P/%'` (normalizing trailing slashes):
          - When root is `DataObject`: `kv_prefix = "idx:DataObject:pn:" + P + "/"` (plus exact `idx:DataObject:pn:<P>\0` or prefix `"idx:DataObject:pn:" + P` filtered cleanly by predicate!) — single-RPC `Q` execution!
          - When root is `Collection`: `kv_prefix = "idx:Collection:path:" + P + "/"` + optional `exact_root_key = "idx:Collection:n:" + P` (when `COLL_NAME = P` branch is present).
       4. Exact ID / Name lookup (`DATA_ID`, `COLL_ID`, `COLL_NAME`, `USER_ID`, `USER_NAME`, `RESC_ID`, `RESC_NAME`, `ZONE_NAME`, `RULE_EXEC_ID`, `TICKET_STRING`, etc.).
       5. Type prefix fallback (`idx:type:<root_entity>:`).
   - **Pass 2 — Multi-Hop Graph Routing:**
     - Choose optimal `root_entity` (from `from_entity` override, seed entity, or primary projected entity).
     - Build deduplicated traversal `steps` array (`dir`, `label`, `from`, `as`) via `ROUTING_TABLE` so every referenced entity has a bound alias in the `DendronQuery` envelope.
   - **Pass 3 — Server-Side `morphekvg.row@1` Predicate + `lite3.lens@1` `CompiledLens` Lowering:**
     - **Predicate AST (`morphekvg.row@1`):** Translate the `irods.genquery.select` `where` subtree into a `dendron::AstModule` over `morphekvg::morphekvg_row_schema()`:
       - `irods.genquery.col` → `morphekvg.row.field(name, alias)`
       - `core.literal.*` → preserved directly (numeric coercion when comparing against numeric columns like `DATA_SIZE`, `DATA_REPL_NUM`, `DATA_ID`, `COLL_ID`, etc.)
       - `core.logic.{and,or,not}` → `core.logic.{all_of,any_of,not}`
       - `core.cmp.{eq,ne,lt,le,gt,ge}` → `core.cmp.{eq,neq,lt,lte,gt,gte}`
       - `core.cmp.in` → `core.logic.any_of` of `core.cmp.eq` (or `core.cmp.in`)
       - `irods.genquery.like` → `morphekvg.row.like` (wrapped in `core.logic.not` if `negated`)
       - `irods.genquery.between` → `core.logic.all_of(gte(lhs, low), lte(lhs, high))` (wrapped in `core.logic.not` if `negated`)
       - `irods.genquery.is_null` → `morphekvg.row.is_null` (wrapped in `core.logic.not` if `negated`)
       - Encode via `dendron::encode_lite3(pred_mod, *morphekvg_row_schema(), pred_buf)` and embed as `"predicate_l3"` bytes in the envelope.
     - **Projection Lens (`lite3.lens@1`) & Envelope Metadata:**
       - For non-aggregate flat projections, emit a validated **`lite3.lens@1`** `CompiledLens` (encoded via `dendron::encode_lite3`) mapping each projected column/alias (including `CONCAT` via lens expressions) into flat-row string output, AND populate envelope `"projections"` / `"group_by"` / `"order_by"` / `"distinct"` / `"limit"` / `"offset"` / `"flat_rows": true` so `DendronQueryExecutor` handles both lens-projected flat rows and aggregate (`COUNT`, `SUM`, `MIN`, `MAX`, `AVG`) queries seamlessly.
     - **Optional Z3 Contradiction Short-Circuit (`#ifdef MORPHEKVG_PLUGIN_ENABLE_Z3`):**
       - Lower pure column-vs-literal boolean conjunctions from `where` into `dendron::smt::Z3Checker` (using `dendron_smt_z3`) with tight solver timeout (e.g., 25ms) and bounded expression depth; if `Status::Unsat`, set `compiled.is_unsat = true`! Fail-open to normal execution on `Unknown`/timeout or unsupported ops (e.g. `LIKE` regexes).
   - **DML Compilation (`compile_dml`, `compile_dml_batch`):**
     - Walks `irods.dml.{insert,update,remove,batch}` `NodeView`s directly into `CompiledDmlPlan` / `std::vector<CompiledDmlPlan>`.
3. **Tests:**
   - `tests/test_dendron_compiler.cpp`: Tests all seed strategies (`ExactComposite`, `PropertyIndex` string/prefix/numeric-range/unit, `ils -r` subtree prefix, exact ID/name, type fallback), multi-hop routing (`DataObject -> Replica -> Resource`, `DataObject -> Metadata`, `Collection -> Access -> User`), `DataObject` denormalized `COLL_NAME` hop elision, `morphekvg.row@1` predicate decoding + validation against `morphekvg_row_schema()`, `lite3.lens@1` lens decoding, aggregates/GROUP BY/ORDER BY/DISTINCT/LIMIT/OFFSET, and `irods.dml.{insert,update,remove,batch}` compilation.
   - `tests/test_z3_contradiction_short_circuit.cpp`: Verifies `DATA_SIZE > 1000 AND DATA_SIZE < 500` and `DATA_NAME = 'a' AND DATA_NAME = 'b'` set `is_unsat = true`, while satisfiable queries (`DATA_SIZE >= 100 AND DATA_SIZE <= 1000`) and `LIKE` queries set `is_unsat = false`.

**Verification Gate (Task 2):**
- Build & pass `test_dendron_compiler` and `test_z3_contradiction_short_circuit` (`100%` PASS).
- Commit Task 2 cleanly to `irods_database_plugin_morphekvg`.

---

## Task 3: Modular Catalog Layer (`src/catalog/{store,entities,metadata_acl,query,dml}.cpp`)

**Goal:** Build the clean, modular catalog layer over `morphekvg::RemoteClient` (replacing the legacy 395 KB `catalog_facade.cpp` monolith with 5 cohesive files), featuring `PropertyIndex` AVU indexing, single-RPC `execute_dendron_query` + continuation caching (`ils -r`), and multi-read + chunked `MutationBatch` subtree delete (`irm -rf`).

**Files to Create:**
- `include/irods/morphekvg/catalog_store.hpp`
- `src/catalog/catalog_internal.hpp`
- `src/catalog/catalog_store.cpp`
- `src/catalog/catalog_entities.cpp`
- `src/catalog/catalog_metadata_acl.cpp`
- `src/catalog/catalog_query.cpp`
- `src/catalog/catalog_dml.cpp`
- `tests/test_catalog_entities_and_dml.cpp`
- `tests/test_property_index_avu_ranges.cpp`
- `tests/test_dendron_pushdown_and_lens.cpp`
- `tests/test_subtree_walk_and_batch_delete.cpp`

**Implementation Details:**
1. **`catalog_store.hpp` & `catalog_store.cpp`:**
   - `CatalogStore` (pImpl `CatalogImpl`) configured with `CatalogConfig` (`endpoints`, `local_cluster_id`, `local_zone_name`, `rpc_timeout_ms`, `federated_zones`).
   - Owns `morphekvg::RemoteClient` (`add_peer` for local + federated clusters, `reset_after_fork()`).
   - `get_next_sequence_value(seq_name, out_val)` using `RemoteClient::atomic_incr(cluster_id, "seq:" + seq_name, 1)` (monotonically persistent across restarts/processes!).
   - `initialize_catalog()`: idempotently bootstraps local zone, `rods` (`rodsadmin`), `public` (`rodsgroup`), root collections `/`, `/<zone>`, `/<zone>/home`, `/<zone>/home/rods`, `/<zone>/home/public`, catalog schema version (`seq:catalog_version` = 12).
   - `resolve_id_from_index`, `resolve_path`, `resolve_target_entity_sid`, thread-local collection cache with atomic `write_generation` invalidation.
2. **`catalog_entities.cpp`:**
   - Full CRUD + secondary index maintenance (`MutationBatch` atomic commits) for:
     - **Zones:** `register_zone`, `modify_zone`, `delete_zone`, `rename_local_zone`.
     - **Users & Groups:** `register_user`, `modify_user`, `delete_user`, `resolve_user`, `check_auth`, `get_user_password_and_priv`, `check_auth_credentials`, `make_temp_password`, `make_limited_password`, `update_pam_password`, `add_user_to_group`, `remove_user_from_group`.
     - **Resources:** `register_resource`, `modify_resource`, `delete_resource`, `resolve_resource_name`, `add_child_resource`, `remove_child_resource`, `get_hierarchy_for_resource`, `update_resource_object_count`.
     - **Collections:** `register_collection`, `modify_collection`, `rename_collection`, `delete_collection`, `is_collection_empty`, `get_collection_subtree_ids`, `get_child_collection_ids`.
       - Maintains `idx:Collection:id:<id>`, `idx:Collection:n:<full_path>`, `idx:Collection:path:<full_path>`, `idx:Collection:pn:<parent_path>/<name>`, `idx:type:Collection:<sid>`, and `CHILD_OF` / `PARENT_OF` edges.
     - **DataObjects & Replicas:** `register_data_object`, `modify_data_object`, `rename_object`, `move_data_object`, `register_replica`, `unregister_replica`, `update_replica_access_time`, `modify_replicas_for_data_object`, `modify_data_object_and_replica`, `get_next_replica_number`, `finalize_data_object`.
       - Maintains `idx:DataObject:id:<id>`, `idx:DataObject:path:<coll>/<name>`, `idx:DataObject:pn:<coll>/<name>`, `idx:type:DataObject:<sid>`, `IN_COLLECTION` edge, `HAS_REPLICA` edge, `STORED_ON` edge.
     - **Tokens, Quotas, Logical Quotas, Server Load, Grid Config, Rules, Specific Queries:** full parity with legacy `CatalogFacade` API.
3. **`catalog_metadata_acl.cpp`:**
   - **AVU Metadata (`add`, `delete`, `modify`, `copy`, `set`, `delete_unused_avus`):**
     - Stores `Metadata` node (`id`, `a`, `v`, `u`, `ct`, `mt`), `HAS_METADATA` edge from target entity to `Metadata` node, `idx:Metadata:av:<a>\x1f<v>` index, **AND `morphekvg::PropertyIndex` keys** via `MutationBatch::put_raw_key` using `morphekvg::PropertyIndex::encode_str_key`, `encode_num_key` (whenever `v` parses strictly as finite `double`), and `encode_unit_key` (when `u` non-empty) under `avu_property_scope(target_type)` pointing to the target entity's packed 8-byte `snowflake_id_t`!
     - On `delete` / `modify`, cleanly removes the exact corresponding `PropertyIndex` raw keys in the same atomic `MutationBatch`.
   - **ACLs (`set_access`, `check_permission`, `check_permission_to_modify_data_object`, `get_collection_acls`):**
     - `Access` nodes + `HAS_ACCESS` / `GRANTED_TO` edges, group membership expansion (`MEMBER_OF`), collection inheritance traversal, recursive `set_access` using `execute_multi_read` + chunked `MutationBatch`.
   - **Tickets (`create`, `delete`, `modify`, `get_restrictions`, `validate`, `check_access`, `update_write_bytes`, `increment_uses`):**
     - `Ticket` nodes + `idx:Ticket:str:<ticket_string>` + `idx:Ticket:id:<id>`, restriction lists (`hosts`, `users`, `groups`, `uses_limit`, `write_file_limit`, `write_byte_limit`, `expire_time`), atomic `uses_count`/`write_byte_count` updates.
4. **`catalog_query.cpp`:**
   - **`execute_dendron_query(const dendron::AstModule& ast, const options* opts, morphe::Buffer& out_buf)`:**
     1. Compiles via `DendronQueryCompiler::compile_select(ast, opts)`.
     2. If `compiled.is_unsat`: initializes empty `{"rows": []}` `morphe::Buffer` and returns immediately (**0 ZMQ RPCs**).
     3. Checks thread-local continuation/result cache (`tl_query_cache`, keyed by `(write_generation, query_fingerprint)`) for repeated/paginated scans.
     4. For `ExactKey` / `ExactComposite`: resolves 1 key (`get_raw_key`) and executes `RemoteClient::execute_dendron_query` with packed `seed.type = "nodes"`.
     5. For `SubtreePrefix` (`ils -r` fast path) & `PropertyIndexScan` & `KvPrefix`: sends the compiled envelope directly in **a single `RemoteClient::execute_dendron_query` (`'Q'`) RPC** (when `exact_root_key` is also present for `COLL_NAME = P OR COLL_NAME LIKE 'P/%'`, merges/prepends the exact root match cleanly without N+1 round trips).
     6. Enforces non-admin ACL filtering (either via server-side `ctx_l3` `_access_user` context or post-check against `check_permission` when ACL graph traversal is needed for inherited collection permissions).
     7. Moves the flat-row `morphe::Buffer` directly into `out_buf` (zero intermediate JSON/vector copies!).
   - Also provides `execute_dendron_query_to_resultset` (for internal callers / compatibility helpers).
5. **`catalog_dml.cpp`:**
   - **`execute_dendron_dml(const dendron::AstModule& ast, morphe::Buffer& out_buf)`** & **`execute_dendron_dml_batch(const dendron::AstModule& ast)`:**
     - Walks `CompiledDmlPlan`(s) for `Insert`, `Update`, `Remove`, and `DmlBatch`.
     - Accumulates all node/edge/index/`PropertyIndex` writes and deletes into a single atomic `morphekvg::MutationBatch` per batch, bumping `write_generation` on commit.
   - **`delete_collection_subtree_batched(std::string_view coll_path)` (`irm -rf` fast path):**
     - Uses `get_prefix_entries` on `idx:DataObject:pn:<path>/` and `idx:Collection:path:<path>/` + `execute_multi_read` to fetch all descendant replicas, AVU edges, and ACL edges in bulk, then deletes every node, edge, raw index, and `PropertyIndex` key in chunked atomic `MutationBatch` RPCs (e.g., 512 ops/batch) instead of 1-RPC-per-object!
6. **Tests (all against real ephemeral `morphekvg_server`):**
   - `tests/test_catalog_entities_and_dml.cpp`: Full CRUD for zones, users, groups, resources, collections, data objects, replicas, tokens, quotas, rules, specific queries, tickets, and `irods.dml.{insert,update,remove,batch}` atomic commits.
   - `tests/test_property_index_avu_ranges.cpp`: Adds 200+ AVUs (string, numeric floats/negatives/integers, units), executes `irods.genquery@1` queries with `=`, `LIKE 'prefix%'`, `>`, `<`, `BETWEEN`, and `META_DATA_ATTR_UNITS = 'kg'` via `execute_dendron_query`, verifies exact results AND verifies `PropertyIndex` cleanup after AVU modify/delete.
   - `tests/test_dendron_pushdown_and_lens.cpp`: Executes multi-hop (`DataObject -> Replica -> Resource`, `DataObject -> Metadata`), complex nested `AND`/`OR`/`NOT`/`LIKE`/`BETWEEN`/`IS NULL`, `COUNT`/`SUM`/`MIN`/`MAX`, `GROUP BY`, `ORDER BY`, `DISTINCT`, `LIMIT`/`OFFSET`, and `CONCAT` queries end-to-end through `morphekvg_server`'s `BytecodeVM` + `CompiledLens` into flat-row `morphe::Buffer`.
   - `tests/test_subtree_walk_and_batch_delete.cpp`: Seeds a 3-level nested directory tree with 200 data objects + replicas + AVUs, runs recursive `ils -r` (`COLL_NAME = P OR COLL_NAME LIKE 'P/%'`) verifying single-RPC completion and exact row count, then runs `delete_collection_subtree_batched` (`irm -rf`) verifying complete zero-leak removal of all nodes, edges, raw indexes, and `PropertyIndex` entries.

**Verification Gate (Task 3):**
- Build & pass all 4 new catalog GTest suites + Task 1 & 2 suites (`100%` PASS against real `morphekvg_server`).
- Commit Task 3 cleanly to `irods_database_plugin_morphekvg`.

---

## Task 4: Hexagonal Database Plugin (`src/plugin/*.cpp`) & Full Ported Plugin GTest Suite

**Goal:** Implement the clean 4-file Hexagonal `irods::database` plugin (`libmorphekvg.so` + `libl3kvg.so` compat symlink) registering `DATABASE_OP_EXECUTE_DENDRON_AST` as the primary canonical entry point plus full legacy iRODS `DATABASE_OP_*` parity, fork-safe `pthread_atfork`, and port the full plugin GTest suite onto the real ephemeral `morphekvg_server` harness.

**Files to Create:**
- `src/plugin/plugin_internal.hpp`
- `src/plugin/db_plugin.cpp`
- `src/plugin/db_ops_lifecycle.cpp`
- `src/plugin/db_ops_query.cpp`
- `src/plugin/db_ops_dml.cpp`
- Ported & New Plugin Test Suites (`tests/`):
  - `tests/test_plugin_dendron_ast.cpp` (primary `DATABASE_OP_EXECUTE_DENDRON_AST` SELECT/DML/batch, `admin_mode` security gate, zero-copy `morphe::Buffer`, `fork()` safety)
  - `tests/test_plugin_identity.cpp`
  - `tests/test_plugin_data.cpp`
  - `tests/test_plugin_acls.cpp`
  - `tests/test_plugin_metadata.cpp`
  - `tests/test_plugin_collections.cpp`
  - `tests/test_plugin_resources.cpp`
  - `tests/test_plugin_federation.cpp`
  - `tests/test_plugin_misc.cpp`
  - `tests/test_plugin_environment.cpp`
  - `tests/test_plugin_genquery2.cpp`
  - `tests/test_repro_imkdir.cpp`
  - `tests/test_repro_icp.cpp`
  - `tests/test_e2e_lite3_zero_copy_benchmark.cpp`
  - `tests/test_real_morphekvg_integration.cpp` (loads both `libmorphekvg.so` and `libl3kvg.so` symlink via `dlopen`, exercises real POSIX `fork()` agent child + post-fork queries/mutations)

**Implementation Details:**
1. **`src/plugin/db_plugin.cpp`:**
   - Global fork-safe `CatalogStore` registry + `pthread_atfork(nullptr, nullptr, on_child_after_fork)` calling `store->reset_after_fork()` on every active `CatalogStore` in forked iRODS agent children.
   - Reads config from `IRODS_MORPHEKVG_ENDPOINTS` / `server_config.json` (`plugin_configuration.database.morphekvg` with fallback key `l3kvg` for seamless drop-in migration!).
   - Registers **`DATABASE_OP_EXECUTE_DENDRON_AST`** (`(irods::plugin_context&, const dendron::AstModule*, const irods::experimental::genquery2::options*, morphe::Buffer*)`) plus all 53+ `DATABASE_OP_*` operations matching legacy `irods_database_plugin_l3kvg` (`START`, `STOP`, `OPEN`, `CLOSE`, `COMMIT`, `ROLLBACK`, `GET_LOCAL_ZONE`, `GET_CATALOG_VERSION`, `INITIALIZE_CATALOG`, `EXECUTE_GENQUERY2_BUFFER`, `EXECUTE_GENQUERY2`, `ATOMIC_APPLY`, `SPECIFIC_QUERY`, `REG/MOD/DEL/RENAME/MOVE` for data/replica/coll/resc/user/group/avu/acl/token/quota/logical_quota/zone/ticket/rule/grid_config/server_load/auth/passwords/finalize).
   - Exports `extern "C" irods::database* plugin_factory(const std::string&, const std::string&)`.
2. **`src/plugin/db_ops_query.cpp`:**
   - **`db_execute_dendron_ast_op`:**
     - Validates non-null `ast` and `output` (for SELECT).
     - Enforces `admin_mode` (`CAT_INSUFFICIENT_PRIVILEGE_LEVEL`) for `insert`, `update`, `remove`, and `dml_batch` (mirroring Phase 2's fail-closed security gate!).
     - Dispatches `select` -> `store->execute_dendron_query(*ast, opts, *output)` (zero-copy `morphe::Buffer`!), `insert`/`update`/`remove` -> `store->execute_dendron_dml(*ast, *output)`, `dml_batch` -> `store->execute_dendron_dml_batch(*ast)`.
     - Exception boundary catching `std::exception` and returning `ERROR(SYS_LIBRARY_ERROR, ...)`.
   - **`db_execute_genquery2_buffer_op`:** Lowers `const genquery2::statement*` via `to_dendron_ast(*stmt)` and delegates directly to `db_execute_dendron_ast_op` (single code path!).
   - **`db_execute_genquery2_op`:** Delegates to `db_execute_genquery2_buffer_op`, then serializes the flat-row `morphe::Buffer` into a `strdup`/`malloc` JSON string `[["..."], ...]` for legacy string callers.
   - `db_specific_query_op`, `db_check_auth_op`, `db_check_auth_credentials_op`, `db_check_and_get_object_id_op`, `db_check_permission_to_modify_data_object_op`, `db_check_data_object_access_op`, `db_get_hierarchy_for_resc_op`.
3. **`src/plugin/db_ops_dml.cpp` & `db_ops_lifecycle.cpp`:**
   - `db_atomic_apply_op`: Lowers `const std::vector<dml::operation_type>*` via `dml_batch_to_dendron_ast(*ops)` and delegates directly to `store->execute_dendron_dml_batch(ast)`.
   - Clean, concise wrappers for all remaining `DATABASE_OP_*` handlers delegating to `CatalogStore`, with strict null-pointer checks, iRODS error codes (`CAT_NO_ROWS_FOUND`, `CAT_INSUFFICIENT_PRIVILEGE_LEVEL`, `CAT_INVALID_ARGUMENT`, `CATALOG_ALREADY_HAS_ITEM_BY_THAT_NAME`, `CAT_COLLECTION_NOT_EMPTY`, etc.), and exception boundaries.
4. **Ported & New GTest Suites:**
   - Every single test suite uses `MorphekvgPluginFixture` (real ephemeral `morphekvg_server`, ZERO `MockL3KVGServer`).
   - `test_plugin_dendron_ast`: Directly invokes `DATABASE_OP_EXECUTE_DENDRON_AST` for SELECT, INSERT, UPDATE, REMOVE, DML_BATCH, non-admin DML rejection (`CAT_INSUFFICIENT_PRIVILEGE_LEVEL`), Z3 UNSAT 0-RPC short-circuit, and `fork()` safety.
   - `test_real_morphekvg_integration`: Loads both `libmorphekvg.so` and `libl3kvg.so` symlink via `dlopen`, runs end-to-end catalog bootstrap, collections, data objects, AVU numeric range queries, ACLs, tickets, GenQuery2, and `fork()` child safety.

**Verification Gate (Task 4):**
- Build full `libmorphekvg.so`, `libl3kvg.so` symlink, and all test binaries cleanly.
- `ctest --test-dir build --output-on-failure`: `100%` PASS (every single suite green against real `morphekvg_server`).
- Commit Task 4 cleanly to `irods_database_plugin_morphekvg`.

---

## Task 5: Phase 3 Verification Gate, 3-Way Benchmark Harness, Docs & GitHub Push

**Goal:** Run the full zero-legacy and linkage audit, port and upgrade the 3-way benchmark harness (`Vanilla 5.1 + PG16` vs `Legacy L3KVG` vs `MorpheKVG + Dendron`), execute local real-`morphekvg_server` benchmarks proving `ils -r`, `irm -rf`, `PropertyIndex` AVU ranges, and zero-copy Lite3 throughput, update `README.md`, and push `irods_database_plugin_morphekvg`.

**Files to Create / Update:**
- `benchmarks/bench_catalog_comparison.py` (ported and upgraded for 3-way comparison with `--backend {pg16,l3kvg,morphekvg}` + 3-way summary table)
- `benchmarks/bench_morphekvg_micro.cpp` (standalone real-`morphekvg_server` benchmark measuring `ils -r` subtree walk, `irm -rf` batched delete, `PropertyIndex` numeric AVU range scan, Z3 UNSAT short-circuit, and zero-copy `DATABASE_OP_EXECUTE_DENDRON_AST` flat-row `morphe::Buffer` ops/sec)
- `benchmarks/BENCHMARK_MORPHEKVG_DENDRON.md` (measured benchmark report + 3-way comparison methodology)
- `README.md` (complete architecture diagram, build/test/deploy instructions, `libl3kvg.so` compatibility note, Phase 1–3 completion status)

**Verification Gate (Task 5 — Final Phase 3 Exit Gate):**
1. **Zero-Legacy Audit:** `grep -rnE "lite3cpp::|l3kvg::|L3KV|lib/lite3-cpp|MockL3KVGServer" include/ src/ tests/ CMakeLists.txt` returns **0 matches**.
2. **Linkage & Symlink Check:** `ldd build/libmorphekvg.so` resolves cleanly with zero missing libraries; `readlink build/libl3kvg.so` points to `libmorphekvg.so`.
3. **Full Test Suite:** `ctest --test-dir build --output-on-failure` passes `100%` of suites against real `morphekvg_server`.
4. **Benchmark Evidence:** Run `build/bench_morphekvg_micro` and `build/test_e2e_lite3_zero_copy_benchmark` and record actual measured numbers in `benchmarks/BENCHMARK_MORPHEKVG_DENDRON.md`.
5. **CPack Check:** Verify `cpack --config build/CPackConfig.cmake -G DEB` succeeds cleanly (or verify install tree via `DESTDIR=/tmp/mkvg_stage cmake --install build`).
6. **Git Push:** Commit and push `irods_database_plugin_morphekvg` (`main`) cleanly.
