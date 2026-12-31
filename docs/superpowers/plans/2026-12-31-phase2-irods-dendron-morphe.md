# Phase 2: `irods` (`irods6`) → `project_morphe` + `project_dendron` Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Upgrade `/home/darkfell/dev/irods` (`irods6`) from legacy `../lib/lite3-cpp` to `project_morphe` (`morphe_telos`), embed `project_dendron` (`irods.genquery@1` + `irods.dml@1` dialects, 3-tier `Validator`, `PassManager`, `dendron_codec_lite3`), route query/DML dispatch through validated `dendron::AstModule` (`DATABASE_OP_EXECUTE_DENDRON_AST`), and refactor the SQL/ODBC plugin to lower directly from `dendron::NodeView`.

**Architecture:** `irods_common` links `project_morphe` and `project_dendron` (`dendron_core`, `dendron_dialects`, `dendron_codec_lite3`, `dendron_lens_lite3`) cleanly with `-fPIC` under Clang 16 `-Werror`. A frozen singleton `irods::experimental::genquery2::dendron_schema()` defines `irods.genquery@1` and `irods.dml@1` on top of `core.*`, keeping `builder::select(...)`/`col(...)`/Bison `parser.y`/`genquery1_to_genquery2_ast`/`atomic_apply_database_operations` 100% source-compatible while lowering every query and DML batch to a validated `dendron::AstModule`. `icatHighLevelRoutines.cpp` dispatches `DATABASE_OP_EXECUTE_DENDRON_AST` directly to modern plugins (both the refactored SQL/ODBC plugin and Phase 3's `libmorphekvg.so`) while keeping legacy fallback paths intact so untouched `irods_database_plugin_l3kvg` remains runnable as an A/B benchmark oracle.

**Architecture Diagram:**

```mermaid
flowchart TB
    subgraph Producers["iRODS Core Producers (Source-Compatible)"]
        BLD["builder::select / insert / update / remove"]
        PRS["Bison parser.y & genquery1_to_genquery2_ast"]
        DML["atomic_apply_database_operations(vector<dml::operation_type>)"]
    end

    Producers -->|"to_dendron_ast() + Validator + PassManager"| MOD["dendron::AstModule<br/>irods.genquery@1 + irods.dml@1 + core.*<br/>(dendron_codec_lite3 wire codec)"]

    MOD -->|"DATABASE_OP_EXECUTE_DENDRON_AST"| SQL["plugins/database (SQL/ODBC)<br/>genquery2_sql.cpp + atomic_apply_sql.cpp<br/>(walks dendron::NodeView)"]
    MOD -->|"DATABASE_OP_EXECUTE_DENDRON_AST"| MKVG["Phase 3: libmorphekvg.so"]
    Producers -.->|"compat fallback for legacy plugins"| LEG["Untouched irods_database_plugin_l3kvg (A/B oracle)"]
```

**Tech Stack:** C++20, Clang 16 (`/opt/irods-externals/clang16.0.6-0`, GCC 13 `libstdc++`, `-Werror`), CMake 3.20+, `project_morphe` (`morphe_telos`), `project_dendron` (`dendron_core`, `dendron_dialects`, `dendron_codec_lite3`, `dendron_lens_lite3`), Boost Graph, `nanodbc`, Catch2.

## Global Constraints

- Target repository: `/home/darkfell/dev/irods` (branch `irods6`, build dir `/home/darkfell/dev/irods/build`).
- Must compile with Clang 16 `-Werror` and `-fPIC` across `all-lib`, `all-server`, `all-plugins-database`, and Catch2 unit tests.
- Do NOT link `libz3` into `irods_common` or `irods_client` (`DENDRON_ENABLE_Z3=OFF` inside `irods` build).
- Preserve source compatibility for existing ~28 server callers and all existing Catch2 tests, AND preserve the legacy `DATABASE_OP_EXECUTE_GENQUERY2_BUFFER` / `DATABASE_OP_ATOMIC_APPLY` fallback so untouched `irods_database_plugin_l3kvg` remains usable for 3-way A/B benchmarking.
- Do NOT disturb live daemons on `:8080`, `:4174`, or `:8090/:5558`.
- Design specification: [2026-12-31-irods-dendron-morphekvg-design.md](file:///home/darkfell/dev/irods_database_plugin_morphekvg/docs/superpowers/specs/2026-12-31-irods-dendron-morphekvg-design.md).

---

### Task 1: Upgrade `irods` CMake Substrate to `project_morphe` + `project_dendron`

**Files:**
- Modify: `/home/darkfell/dev/irods/CMakeLists.txt`
- Modify: `/home/darkfell/dev/irods/lib/core/CMakeLists.txt`

**Interfaces:**
- Consumes: `/home/darkfell/dev/project_morphe` (`morphe` / `lite3-cpp` alias, `morphe_telos`), `/home/darkfell/dev/project_dendron` (`dendron_core`, `dendron_dialects`, `dendron_codec_lite3`, `dendron_lens_lite3`).
- Produces:
  - CMake cache paths `IRODS_MORPHE_DIR` (default `${CMAKE_IRODS_SOURCE_DIR}/../project_morphe`) and `IRODS_DENDRON_DIR` (default `${CMAKE_IRODS_SOURCE_DIR}/../project_dendron`).
  - `irods_common` / `irods_common_core` / `irods_lib_core_{client,server}` / `irods_plugin_dependencies` transparently linking `morphe` and `dendron_lens_lite3` (with `POSITION_INDEPENDENT_CODE ON` and zero Clang 16 `-Werror` failures in third-party subprojects).
  - `irods-dev` install rules exporting `project_morphe/include/` and `project_dendron/include/`.

- [ ] **Step 1: Inspect `irods/CMakeLists.txt` where `irods_common` is defined and `CMAKE_CXX_FLAGS` / `-Werror` are configured**

Read lines around `irods_common` and `-Werror` in `/home/darkfell/dev/irods/CMakeLists.txt` and `/home/darkfell/dev/irods/lib/core/CMakeLists.txt`.

- [ ] **Step 2: Wire `project_morphe` and `project_dendron` cleanly into `irods` CMake**

In `/home/darkfell/dev/irods/CMakeLists.txt` (before `add_subdirectory(lib/core)`):
- Define `IRODS_MORPHE_DIR` (default `${CMAKE_IRODS_SOURCE_DIR}/../project_morphe`) and `IRODS_DENDRON_DIR` (default `${CMAKE_IRODS_SOURCE_DIR}/../project_dendron`).
- Temporarily save/clear any global `-Werror` flag if set via directory `add_compile_options` before `add_subdirectory` for `project_morphe` and `project_dendron`, ensure `CMAKE_POSITION_INDEPENDENT_CODE ON` for all Morphe/Dendron static targets, set:
  - `MORPHE_BUILD_TESTS OFF`, `MORPHE_DISABLE_OBSERVABILITY ON`, `MORPHE_USE_TELOS AUTO`
  - `DENDRON_BUILD_CLI OFF`, `DENDRON_BUILD_TESTS OFF`, `DENDRON_ENABLE_Z3 OFF`, `DENDRON_BUILD_NATIVE OFF`, `LITE3CPP_DIR "${IRODS_MORPHE_DIR}"`
- In `/home/darkfell/dev/irods/lib/core/CMakeLists.txt`:
  - Remove the manual 11-file `IRODS_LITE3_CPP_SOURCES` compilation block (lines 224–250) and instead link `morphe::morphe` and `dendron_lens_lite3` (transitively bringing `dendron_codec_lite3`, `dendron_dialects`, `dendron_core`) into `irods_common` (and propagate public include directories on `irods_common_core`, `irods_plugin_dependencies_obj`, `irods_lib_core_*`).
  - Update the `install(DIRECTORY ...)` block at lines 561–565 to install `${IRODS_MORPHE_DIR}/include/` and `${IRODS_DENDRON_DIR}/include/`.

- [ ] **Step 3: Reconfigure `/home/darkfell/dev/irods/build` and verify `irods_common` + Lite3 Catch2 tests**

Run:
```bash
cd /home/darkfell/dev/irods
cmake -S . -B build
cmake --build build --target irods_common irods_lite3_internal_structs irods_lite3_wire_transcoder -j$(nproc)
./build/unit_tests/irods_lite3_internal_structs
./build/unit_tests/irods_lite3_wire_transcoder
```
Expected: Clean Clang 16 `-Werror` compile (`0` errors, `0` warnings in iRODS sources), both Lite3 Catch2 test binaries 100% PASS, and `ldd ./build/lib/core/libirods_common.so` shows zero `libz3` linkage!

- [ ] **Step 4: Commit on `irods6`**

```bash
cd /home/darkfell/dev/irods
git add CMakeLists.txt lib/core/CMakeLists.txt
git commit -m "build(core): migrate irods_common from legacy lite3-cpp to project_morphe and embed project_dendron"
```

---

### Task 2: Frozen `irods.genquery@1` + `irods.dml@1` Dendron Dialect, Validator & Bidirectional Codec

**Files:**
- Create: `/home/darkfell/dev/irods/lib/core/include/irods/genquery2_dendron_dialect.hpp`
- Create: `/home/darkfell/dev/irods/lib/core/src/genquery2_dendron_dialect.cpp`
- Modify: `/home/darkfell/dev/irods/lib/core/CMakeLists.txt` (add `.cpp` + public header)
- Create: `/home/darkfell/dev/irods/unit_tests/src/test_genquery2_dendron_dialect.cpp`
- Modify: `/home/darkfell/dev/irods/unit_tests/CMakeLists.txt` (register `irods_genquery2_dendron_dialect`)

**Interfaces:**
- Consumes: `dendron/{ast,schema,validator,pass,dialects,codec_lite3}.hpp`, `irods/genquery2_ast_types.hpp`, `irods/atomic_apply_database_operations.hpp` (or lightweight DML batch DTOs so `lib/core` does NOT take a circular dependency on `server/core` — check header include paths carefully: `server/core/include` is already in `irods_common_core`'s include paths at line 321 of `lib/core/CMakeLists.txt`, and `atomic_apply_database_operations.hpp` is header-only structs!).
- Produces (in `namespace irods::experimental::genquery2`):
  - `void register_irods_genquery_dialects(dendron::SchemaRegistry& reg);`
  - `std::shared_ptr<const dendron::Schema> dendron_schema();` (frozen singleton: `core.*` + `irods.genquery@1` + `irods.dml@1`)
  - Dialect ops:
    - **`irods.genquery@1`**: `irods.genquery.select` (attrs: `from_entity: str`, `distinct: bool`; children: `projections`, optional `where`, `group_by`, `order_by`, `range`), `irods.genquery.col` (`name: str`, optional `type_name: str`), `irods.genquery.fn` (`name: str`, `distinct: bool`, variadic args), `irods.genquery.like` (`pattern: str`, `negated: bool`, child `lhs`), `irods.genquery.between` (`low: str`, `high: str`, `negated: bool`, child `lhs`), `irods.genquery.is_null` (`negated: bool`, child `lhs`), `irods.genquery.in_list` (`negated: bool`, child `lhs` + variadic literal children — or `core.cmp.in` + `core.logic.not`!), `irods.genquery.sort_expr` (`ascending: bool`, child `expr`), `irods.genquery.range` (`offset: str`, `limit: str`), `irods.genquery.list` (variadic container).
    - **`irods.dml@1`**: `irods.dml.batch` (variadic ordered `insert`|`update`|`remove` children), `irods.dml.insert` (`target_entity: str`, child `assignments`), `irods.dml.update` (`target_entity: str`, children `assignments`, optional `where`), `irods.dml.remove` (`target_entity: str`, optional child `where`), `irods.dml.assign` (`column: str`, `value: str`).
  - `dendron::Result<void> validate_irods_ast(const dendron::AstModule& mod);` (3-tier `Validator` + domain checks: `max_nodes = 4096`, `max_depth = 64`, single valid root, non-empty `projections` on `select`, non-empty `target_entity` on DML, non-empty `assignments` on `insert`/`update`, valid `batch` child ops).
  - `dendron::Result<dendron::AstModule> to_dendron_ast(const genquery2::statement& stmt);` (lowers `select|insert|update|remove` into `AstBuilder`, runs `validate_irods_ast` + `PassManager` `constant_fold` & `normalize_in_sets`).
  - `dendron::Result<dendron::AstModule> to_dendron_ast(const genquery2::select& s);`
  - `dendron::Result<dendron::AstModule> dml_batch_to_dendron_ast(const std::vector<irods::experimental::dml::operation_type>& ops);`
  - `dendron::Result<genquery2::statement> from_dendron_ast(const dendron::AstModule& mod);` (lossless round-trip for `select`/`insert`/`update`/`remove`).
  - `dendron::Result<std::vector<irods::experimental::dml::operation_type>> dml_batch_from_dendron_ast(const dendron::AstModule& mod);`
  - `dendron::Result<void> encode_ast_lite3(const dendron::AstModule& mod, lite3cpp::Buffer& out);`
  - `dendron::Result<dendron::AstModule> decode_ast_lite3(lite3cpp::BufferView view);` (copies to aligned `lite3cpp::Buffer` if needed, decodes with `verify_fingerprint = true`, runs `validate_irods_ast`).
  - `std::string to_query_string(const dendron::AstModule& mod);` (walks `dendron::NodeView` directly for `irods.genquery.select`).

- [ ] **Step 1: Implement `genquery2_dendron_dialect.hpp` and `genquery2_dendron_dialect.cpp` and register in `lib/core/CMakeLists.txt`**

Note carefully how `genquery2::conditions` models boolean expressions:
- In `genquery2_ast_types.hpp`, `conditions = std::vector<condition_wrapper>` is a flat token-like sequence: `[cond1, logical_and{cond2}, logical_or{cond3}]` or `logical_grouping{...}` or `logical_not{...}`!
- Fold `conditions` cleanly into a proper binary/n-ary `core.logic.and` / `core.logic.or` / `core.logic.not` tree when lowering to `dendron::AstModule` (preserving exact operator precedence and grouping parentheses!), and preserve exact semantics on `from_dendron_ast` and `to_query_string(const dendron::AstModule&)`!
- Ensure zero Clang 16 `-Werror` warnings (`-Wall -Wextra -Wpedantic` clean).

- [ ] **Step 2: Write comprehensive Catch2 test `unit_tests/src/test_genquery2_dendron_dialect.cpp` and register `irods_genquery2_dendron_dialect`**

Test cases:
1. Complex `select` with `from_entity`, `distinct`, `CAST` column, nested `fn` (`COUNT(DISTINCT ...)` + `CONCAT(...)`), all comparison ops (`=`, `!=`, `<`, `<=`, `>`, `>=`), `LIKE`/`NOT LIKE`, `IN`/`NOT IN`, `BETWEEN`/`NOT BETWEEN`, `IS NULL`/`IS NOT NULL`, nested `AND`/`OR`/`NOT`/grouping, `GROUP BY`, `ORDER BY` (ASC/DESC), `LIMIT`/`OFFSET`: `to_dendron_ast` -> `encode_ast_lite3` -> `decode_ast_lite3` -> `from_dendron_ast` + `to_query_string(ast)` exact parity!
2. `insert`, `update`, `remove` single DML statements round-trip & validation (rejects empty `target_entity` or empty `assignments`).
3. `dml_batch_to_dendron_ast` with mixed `insert_op`, `update_op`, `delete_op` (including `in` condition list) -> Lite3 encode/decode -> `dml_batch_from_dendron_ast` exact parity!
4. Security / fail-closed tests: tampered `schema_fingerprint` rejected by `decode_ast_lite3`, empty `projections` rejected by `validate_irods_ast`, depth > 64 rejected, malformed Lite3 root rejected.

- [ ] **Step 3: Build & run `irods_genquery2_dendron_dialect`**

Run:
```bash
cd /home/darkfell/dev/irods
cmake --build build --target irods_genquery2_dendron_dialect -j$(nproc)
./build/unit_tests/irods_genquery2_dendron_dialect
```
Expected: Clean Clang 16 `-Werror` compile, 100% Catch2 assertions PASS.

- [ ] **Step 4: Commit on `irods6`**

```bash
cd /home/darkfell/dev/irods
git add lib/core/include/irods/genquery2_dendron_dialect.hpp lib/core/src/genquery2_dendron_dialect.cpp lib/core/CMakeLists.txt unit_tests/src/test_genquery2_dendron_dialect.cpp unit_tests/CMakeLists.txt
git commit -m "feat(genquery2): add frozen irods.genquery@1 and irods.dml@1 Dendron dialects, validator, and Lite3 codec"
```

---

### Task 3: Wire `dendron::AstModule` into Fluent Builders & Database Plugin Dispatch (`DATABASE_OP_EXECUTE_DENDRON_AST`)

**Files:**
- Modify: `/home/darkfell/dev/irods/server/core/include/irods/irods_database_constants.hpp`
- Modify: `/home/darkfell/dev/irods/lib/core/include/irods/genquery2_builder.hpp`
- Modify: `/home/darkfell/dev/irods/server/icat/include/irods/icatHighLevelRoutines.hpp`
- Modify: `/home/darkfell/dev/irods/server/icat/src/icatHighLevelRoutines.cpp`
- Modify: `/home/darkfell/dev/irods/unit_tests/src/test_genquery2_builder.cpp` (add `.build_dendron()` test cases)

**Interfaces:**
- Consumes: `irods/genquery2_dendron_dialect.hpp` (Task 2).
- Produces:
  - `DATABASE_OP_EXECUTE_DENDRON_AST = "database_execute_dendron_ast"` in `irods_database_constants.hpp` — canonical plugin operation signature: `(irods::plugin_context&, const dendron::AstModule*, const irods::experimental::genquery2::options*, lite3cpp::Buffer*)`.
  - `.build_dendron()` on `select_builder`, `insert_builder`, `update_builder`, `remove_builder` in `genquery2_builder.hpp` (returning `dendron::AstModule`, throwing `irods::exception(SYS_INVALID_INPUT_PARAM, ...)` on validation failure).
  - `chl_execute_dendron_ast(const dendron::AstModule& _ast, const genquery2::options& _opts, lite3cpp::Buffer& _output) -> int` in `icatHighLevelRoutines.hpp/.cpp`.
  - Updated `chl_execute_genquery2_buffer`, `chl_execute_genquery2`, and `chl_atomic_apply_operations` in `icatHighLevelRoutines.cpp`:
    - When `db->has_operation(DATABASE_OP_EXECUTE_DENDRON_AST)` is `true`, lowers the query / DML batch via `to_dendron_ast` / `dml_batch_to_dendron_ast` (failing closed with `SYS_INVALID_INPUT_PARAM` on invalid AST) and dispatches straight to `DATABASE_OP_EXECUTE_DENDRON_AST`!
    - When `db->has_operation(DATABASE_OP_EXECUTE_DENDRON_AST)` is `false` (legacy plugins like untouched `irods_database_plugin_l3kvg`), preserves the exact existing `DATABASE_OP_EXECUTE_GENQUERY2_BUFFER` / `DATABASE_OP_ATOMIC_APPLY` path so A/B benchmarks continue working unmodified!

- [ ] **Step 1: Add `DATABASE_OP_EXECUTE_DENDRON_AST` and builder `.build_dendron()` helpers**

Update `irods_database_constants.hpp` and `genquery2_builder.hpp`.

- [ ] **Step 2: Wire `chl_execute_dendron_ast` and dispatch integration in `icatHighLevelRoutines.hpp/.cpp`**

Inspect lines 4870–5100 of `/home/darkfell/dev/irods/server/icat/src/icatHighLevelRoutines.cpp` before editing to match exact `irods::database_factory` / `db->has_operation` / error-code conventions.

- [ ] **Step 3: Build & run builder + dispatch Catch2 tests**

Run:
```bash
cd /home/darkfell/dev/irods
cmake --build build --target irods_server irods_genquery2_builder irods_genquery2_dml_ast irods_genquery2_ast_dispatch irods_rc_genquery2 irods_genquery1_flex_bison_parser -j$(nproc)
./build/unit_tests/irods_genquery2_builder
./build/unit_tests/irods_genquery2_dml_ast
./build/unit_tests/irods_genquery2_ast_dispatch
./build/unit_tests/irods_genquery1_flex_bison_parser
```
Expected: Clean Clang 16 `-Werror` compile, 100% PASS across all 4 suites.

- [ ] **Step 4: Commit on `irods6`**

```bash
cd /home/darkfell/dev/irods
git add server/core/include/irods/irods_database_constants.hpp lib/core/include/irods/genquery2_builder.hpp server/icat/include/irods/icatHighLevelRoutines.hpp server/icat/src/icatHighLevelRoutines.cpp unit_tests/src/test_genquery2_builder.cpp
git commit -m "feat(icat,genquery2): add DATABASE_OP_EXECUTE_DENDRON_AST dispatch and builder .build_dendron() facade"
```

---

### Task 4: Refactor SQL/ODBC Database Plugin to Lower Directly from `dendron::AstModule`

**Files:**
- Modify: `/home/darkfell/dev/irods/server/genquery2/include/irods/private/genquery2_sql.hpp`
- Modify: `/home/darkfell/dev/irods/server/genquery2/src/genquery2_sql.cpp`
- Modify: `/home/darkfell/dev/irods/plugins/database/include/irods/private/atomic_apply_sql.hpp` (check exact header path first)
- Modify: `/home/darkfell/dev/irods/plugins/database/src/atomic_apply_sql.cpp`
- Modify: `/home/darkfell/dev/irods/plugins/database/src/db_plugin.cpp`
- Modify: `/home/darkfell/dev/irods/unit_tests/src/test_genquery2_sql_dml.cpp`

**Interfaces:**
- Consumes: `irods/genquery2_dendron_dialect.hpp` (Task 2), `DATABASE_OP_EXECUTE_DENDRON_AST` (Task 3).
- Produces:
  - `to_sql(const dendron::AstModule& _ast, const options& _opts) -> std::tuple<std::string, std::vector<std::string>>` in `genquery2_sql.hpp/.cpp`:
    - Walks `dendron::NodeView` directly for `irods.genquery.select`, `irods.dml.insert`, `irods.dml.update`, `irods.dml.remove` (and rejects `irods.dml.batch` in single-statement `to_sql` cleanly).
    - Preserves the exact Boost Graph join planner, `CAST` column handling, recursive CTE `cte_drh`, metadata/ACL/ticket/user-group joins, `?` positional bind values, AND the 3-tier `rodsadmin` security invariant (`_opts.admin_mode` mandatory for DML!).
    - Existing `to_sql(const select|insert|update|remove|statement&, const options&)` overloads convert via `to_dendron_ast(...)` and delegate straight to `to_sql(const dendron::AstModule&, _opts)` — **ONE single SQL lowering path!**
  - `apply_atomic_dendron_batch(nanodbc::connection&, const std::string& db_instance, const dendron::AstModule&)` in `atomic_apply_sql.cpp` walking `irods.dml.batch` `dendron::NodeView`s through the existing table/column allowlists inside a `nanodbc::transaction`.
  - `db_execute_dendron_ast_op` registered as `DATABASE_OP_EXECUTE_DENDRON_AST` in `plugins/database/src/db_plugin.cpp` handling:
    - `irods.genquery.select`: compiles via `to_sql(*_ast, *_opts)` and executes via `nanodbc_executor` directly into flat-row `lite3cpp::Buffer` (`{"rows": [[...], ...]}`).
    - `irods.dml.batch`: executes via `apply_atomic_dendron_batch(...)` (enforcing `admin_mode` / transaction semantics).
    - Single `irods.dml.{insert,update,remove}`: rejects unless `_opts->admin_mode` is `true`, matching `db_execute_genquery2_buffer_op` security invariants!

- [ ] **Step 1: Refactor `genquery2_sql.hpp/.cpp` to lower from `dendron::NodeView`**

Read `genquery2_sql.cpp` carefully (especially `to_sql(select)`, `to_sql(insert/update/remove)`, `resolve_table_name`, and `ast_column_ptrs` for `CAST`!) so every single edge case passes `irods_genquery2_sql_dml` identically.

- [ ] **Step 2: Add `apply_atomic_dendron_batch` in `atomic_apply_sql.cpp` and register `DATABASE_OP_EXECUTE_DENDRON_AST` in `plugins/database/src/db_plugin.cpp`**

Keep `db_atomic_apply_op` delegating via `dml_batch_to_dendron_ast` → `apply_atomic_dendron_batch` so there is zero duplicated SQL DML code!

- [ ] **Step 3: Add direct `dendron::AstModule` SQL lowering tests in `test_genquery2_sql_dml.cpp`, build & run**

Run:
```bash
cd /home/darkfell/dev/irods
cmake --build build --target irods_database_plugin irods_genquery2_sql_dml irods_nanodbc_executor -j$(nproc)
./build/unit_tests/irods_genquery2_sql_dml
```
Expected: Clean Clang 16 `-Werror` compile, 100% PASS on `irods_genquery2_sql_dml` (both existing and new direct `dendron::AstModule` + non-admin DML rejection tests).

- [ ] **Step 4: Commit on `irods6`**

```bash
cd /home/darkfell/dev/irods
git add server/genquery2/include/irods/private/genquery2_sql.hpp server/genquery2/src/genquery2_sql.cpp plugins/database/ unit_tests/src/test_genquery2_sql_dml.cpp
git commit -m "refactor(genquery2,database): lower SQL and atomic DML directly from dendron::AstModule"
```

---

### Task 5: Full Phase 2 Verification Gate (`all-lib`, `all-server`, `all-plugins-database`, All Affected Catch2 Suites)

**Files:**
- Verify: entire `/home/darkfell/dev/irods` (`irods6`) build & Catch2 unit tests

- [ ] **Step 1: Full build of core libs, server, database plugins, and all affected Catch2 suites**

Run:
```bash
cd /home/darkfell/dev/irods
cmake --build build --target all-lib all-server all-plugins-database \
  irods_genquery2_dendron_dialect irods_genquery2_builder irods_genquery2_dml_ast \
  irods_genquery2_sql_dml irods_genquery2_ast_dispatch irods_genquery1_flex_bison_parser \
  irods_lite3_internal_structs irods_lite3_wire_transcoder \
  irods_chl_coll_modern irods_chl_data_obj_modern irods_chl_delay_rule_modern \
  irods_chl_metadata_access_modern irods_chl_misc_modern irods_chl_resc_modern irods_chl_user_group_modern \
  -j$(nproc)
```
Expected: Clean Clang 16 `-Werror` build (`0` errors).

- [ ] **Step 2: Run all offline Catch2 unit test binaries & verify zero `libz3` linkage on `libirods_common.so`**

Run:
```bash
cd /home/darkfell/dev/irods
for t in irods_genquery2_dendron_dialect irods_genquery2_builder irods_genquery2_dml_ast \
         irods_genquery2_sql_dml irods_genquery2_ast_dispatch irods_genquery1_flex_bison_parser \
         irods_lite3_internal_structs irods_lite3_wire_transcoder; do
  echo "=== $t ==="
  "./build/unit_tests/$t"
done
! ldd ./build/lib/core/libirods_common.so | grep -i z3
git status -sb
git log --oneline e006791e4..HEAD
```
Expected: All 8 offline Catch2 test binaries 100% PASS, zero `libz3` linkage on `libirods_common.so`, clean working tree on `irods6`.

- [ ] **Step 3: Verify live daemons remain healthy**

```bash
curl -sf http://127.0.0.1:8080/healthz
curl -sf http://127.0.0.1:4174/api/studio/health
```
