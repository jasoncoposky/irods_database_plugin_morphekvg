# Phase 1: `project_morphekvg` Native ZMQ Server, `RemoteClient` & Dendron Pushdown Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Close every client/server, atomic-counter, flat-row streaming, and Dendron pushdown gap in `/home/darkfell/dev/project_morphekvg` so multi-process iRODS agents (and Lithos/Prisma clients) can execute graph CRUD, multi-reads, `PropertyIndex` scans, and zero-alloc `BytecodeVM` + `CompiledLens` queries over ZMQ against a Z3-verified server.

**Architecture:** Add a 15th Z3-verified Telos module (`morphekvg_rpc.telos`) for 24-byte frame validation, extend `morphekvg::Engine` (`atomic_incr`, raw helpers) and `morphekvg::Query` (`execute_to_flat_buffer`, `resume`, `start_index_prefix`), build a domain-agnostic `morphekvg.row@1` Dendron `BytecodeVM` + `CompiledLens` executor with SHA-256 LRU program caching and strict `ExecLimits`, and expose all 14 opcodes over ZMQ ROUTER/DEALER via `MorphekvgRpcServer` (`morphekvg_server`) and fork-safe `morphekvg::RemoteClient`.

**Architecture Diagram:**

```mermaid
flowchart LR
    CLI["morphekvg::RemoteClient<br/>Thread-local ZMQ DEALER pool + reset_after_fork()"]
    CLI -->|"24B Telos-verified morphekvg_rpc frame"| SRV["MorphekvgRpcServer / morphekvg_server<br/>ZMQ ROUTER + ThreadPool (14 opcodes)"]
    SRV --> DQE["DendronQueryExecutor<br/>morphekvg.row@1 BytecodeVM + SHA-256 LRU + CompiledLens"]
    SRV --> ENG["morphekvg::Engine<br/>atomic_incr · apply_batch · AdjacencyStore · PropertyIndex · CdcBus"]
    DQE --> ENG
    ENG --> MKV["project_morphekv + project_morphe"]
```

**Tech Stack:** C++20, Telos IR v10 (`telos` Stage-3 fixed-point verifier/compiler), `project_morphe`, `project_morphekv`, `project_dendron` (`dendron_core`, `dendron_dialects`, `dendron_codec_lite3`, `dendron_lens_lite3`), ZeroMQ (`libzmq` / `cppzmq`), GoogleTest (`v1.17.0`), CMake 3.20+.

## Global Constraints

- Target repository: `/home/darkfell/dev/project_morphekvg` (branch `main`, clean working tree).
- Domain agnosticism: zero iRODS-specific table names, ACL rules, or ticket semantics inside `project_morphekvg`.
- Every new Telos module must stay `< 85,000` B and pass `telos ws verify` + `telos ws test` with `0` failed VCs and `0` slice-OOB traps.
- All existing `project_morphekvg` tests (`test_morphekvg_wave1..4`, `test_morphekvg_cdc_relay`) must remain 100% green.
- Live daemons on `:8080`, `:4174`, and `:8090/:5558` must NOT be disturbed.
- Design specification: [2026-12-31-irods-dendron-morphekvg-design.md](file:///home/darkfell/dev/irods_database_plugin_morphekvg/docs/superpowers/specs/2026-12-31-irods-dendron-morphekvg-design.md).

---

### Task 1: Z3-Verified RPC Wire Framing (`morphekvg_rpc.telos`) & C++ Protocol Helpers

**Files:**
- Create: `/home/darkfell/dev/project_morphekvg/telos/modules/morphekvg_rpc.telos`
- Modify: `/home/darkfell/dev/project_morphekvg/telos/telos.workspace.json`
- Create: `/home/darkfell/dev/project_morphekvg/include/morphekvg/rpc_protocol.hpp`
- Create: `/home/darkfell/dev/project_morphekvg/tests/test_rpc_protocol.cpp`
- Modify: `/home/darkfell/dev/project_morphekvg/CMakeLists.txt`

**Interfaces:**
- Consumes: `morphekvg_telos` workspace build (`telos_add_library`), `morphe::Buffer` / `morphe::BufferView`.
- Produces:
  - Telos C-ABI exports: `morphekvg_rpc_is_valid_opcode(u8) -> bool`, `morphekvg_rpc_validate_bounds(u32 payload_len, u32 max_len, i64 frame_len) -> bool`, `morphekvg_rpc_encode_header(u8 opcode, u8 flags, u32 cluster_id, u32 payload_len, u64 req_id, mut_slice<u8> dst) -> i64`, `morphekvg_rpc_decode_header(slice<u8> src, mut_slice<u64> out5) -> i64` (`out5[0]=opcode, out5[1]=flags, out5[2]=cluster_id, out5[3]=payload_len, out5[4]=req_id`).
  - C++ types in `namespace morphekvg`: `RpcOpcode` (14 opcodes `H,G,P,D,B,N,I,K,S,X,+,M,R,Q`), `RpcStatus` (`Ok=0, NotFound=1, InvalidFrame=2, BudgetExceeded=3, InternalError=4, Unauthorized=5`), `RpcHeader`, `kRpcHeaderSize = 24`, `kRpcMaxPayloadBytes = 64u * 1024u * 1024u`, `GraphReadKind`, `GraphReadOp`, `GraphReadResult`, `encode_rpc_frame(...)`, `decode_rpc_frame(...)`.

- [ ] **Step 1: Write the failing unit test (`tests/test_rpc_protocol.cpp`)**

Create `/home/darkfell/dev/project_morphekvg/tests/test_rpc_protocol.cpp`:
```cpp
#include "morphekvg/rpc_protocol.hpp"
#include <gtest/gtest.h>
#include <cstring>
#include <string>
#include <vector>

using namespace morphekvg;

TEST(MorphekvgRpcProtocolTest, HeaderRoundTripAndOpcodeWhitelist) {
    const RpcOpcode valid_ops[] = {
        RpcOpcode::Health, RpcOpcode::GetNode, RpcOpcode::PutNode, RpcOpcode::DelNode,
        RpcOpcode::ExecBatch, RpcOpcode::OutNeighbors, RpcOpcode::InNeighbors,
        RpcOpcode::GetRawKey, RpcOpcode::PrefixScan, RpcOpcode::PropIndexScan,
        RpcOpcode::AtomicIncr, RpcOpcode::MultiRead, RpcOpcode::ResumeQuery,
        RpcOpcode::DendronQuery,
    };
    for (RpcOpcode op : valid_ops) {
        EXPECT_TRUE(is_valid_rpc_opcode(static_cast<uint8_t>(op)));
        RpcHeader hdr{};
        hdr.opcode = op;
        hdr.flags = 0x03;
        hdr.cluster_id = 42;
        hdr.payload_len = 5;
        hdr.request_id = 0x1122334455667788ULL;

        std::string frame = encode_rpc_frame(hdr, "hello");
        ASSERT_EQ(frame.size(), kRpcHeaderSize + 5);

        RpcHeader out{};
        std::string_view payload;
        ASSERT_TRUE(decode_rpc_frame(frame, out, payload));
        EXPECT_EQ(out.opcode, hdr.opcode);
        EXPECT_EQ(out.flags, hdr.flags);
        EXPECT_EQ(out.cluster_id, hdr.cluster_id);
        EXPECT_EQ(out.payload_len, 5u);
        EXPECT_EQ(out.request_id, hdr.request_id);
        EXPECT_EQ(payload, "hello");
    }
    EXPECT_FALSE(is_valid_rpc_opcode('Z'));
    EXPECT_FALSE(is_valid_rpc_opcode(0));
}

TEST(MorphekvgRpcProtocolTest, RejectsBadMagicTruncatedAndOversizedFrames) {
    RpcHeader hdr{};
    hdr.opcode = RpcOpcode::Health;
    hdr.cluster_id = 1;
    hdr.payload_len = 3;
    hdr.request_id = 7;

    std::string good = encode_rpc_frame(hdr, "abc");
    RpcHeader parsed{};
    std::string_view payload;

    // Bad magic
    std::string bad_magic = good;
    bad_magic[0] ^= 0xFF;
    EXPECT_FALSE(decode_rpc_frame(bad_magic, parsed, payload));

    // Truncated payload
    EXPECT_FALSE(decode_rpc_frame(std::string_view(good).substr(0, good.size() - 1), parsed, payload));

    // Truncated header
    EXPECT_FALSE(decode_rpc_frame(std::string_view(good).substr(0, 12), parsed, payload));

    // Oversized payload_len (> 64 MiB)
    std::string huge = good;
    uint32_t over = kRpcMaxPayloadBytes + 1u;
    std::memcpy(huge.data() + 12, &over, sizeof(over));
    EXPECT_FALSE(decode_rpc_frame(huge, parsed, payload));
}
```

- [ ] **Step 2: Implement `telos/modules/morphekvg_rpc.telos` and register it in `telos/telos.workspace.json`**

Create `/home/darkfell/dev/project_morphekvg/telos/modules/morphekvg_rpc.telos` (pure Z3-verified `ir_version 10` module with 24-byte LE header layout `[magic:u32][version:u16][opcode:u8][flags:u8][cluster_id:u32][payload_len:u32][request_id:u64]`, `magic = 0x4D4B5647`, `version = 1`, `max_payload = 67108864`, plus built-in `(test ...)` blocks).

Add to `/home/darkfell/dev/project_morphekvg/telos/telos.workspace.json`:
```json
    {
      "name": "morphekvg_rpc",
      "path": "modules/morphekvg_rpc.telos"
    }
```

- [ ] **Step 3: Implement `include/morphekvg/rpc_protocol.hpp` and wire `test_morphekvg_rpc` in `CMakeLists.txt`**

Create `/home/darkfell/dev/project_morphekvg/include/morphekvg/rpc_protocol.hpp` wrapping `telos_abi::morphekvg_rpc_*`, defining `RpcOpcode`, `RpcStatus`, `RpcHeader`, `encode_rpc_frame`, `decode_rpc_frame`, `GraphReadKind`, `GraphReadOp`, `GraphReadResult`, and Lite3 serializers for `GraphReadOp[]` / `GraphReadResult[]` / `PropertyIndexScanRequest`.
Add `test_morphekvg_rpc` executable + `add_test(NAME test_morphekvg_rpc COMMAND test_morphekvg_rpc)` to `CMakeLists.txt`.

- [ ] **Step 4: Run Telos verify/test + build + CTest**

Run:
```bash
cd /home/darkfell/dev/project_morphekvg
/home/darkfell/dev/project_telos/build/telos ws verify --dir telos --json
/home/darkfell/dev/project_telos/build/telos ws test --dir telos
cmake --build build --target test_morphekvg_rpc -j
ctest --test-dir build -R test_morphekvg_rpc --output-on-failure
```
Expected: `15/15` modules verified (`0` failed VCs), Telos unit tests PASS, `test_morphekvg_rpc` 100% PASS.

- [ ] **Step 5: Commit**

```bash
cd /home/darkfell/dev/project_morphekvg
git add telos/modules/morphekvg_rpc.telos telos/telos.workspace.json include/morphekvg/rpc_protocol.hpp tests/test_rpc_protocol.cpp CMakeLists.txt
git commit -m "feat(rpc): add Z3-verified morphekvg_rpc framing module and C++ protocol helpers"
```

---

### Task 2: Engine `atomic_incr` & Query `execute_to_flat_buffer` / `resume` Extensions

**Files:**
- Modify: `/home/darkfell/dev/project_morphekvg/include/morphekvg/engine.hpp`
- Modify: `/home/darkfell/dev/project_morphekvg/include/morphekvg/query.hpp`
- Create: `/home/darkfell/dev/project_morphekvg/tests/test_engine_query_ext.cpp`
- Modify: `/home/darkfell/dev/project_morphekvg/CMakeLists.txt`

**Interfaces:**
- Consumes: `morphekv::Engine::cas_put`, `morphekv::Engine::get`, `morphekv::Engine::put`, `morphekvg::PropertyIndex`, `morphekvg::AdjacencyStore`.
- Produces:
  - `Engine::atomic_incr(std::string_view key, int64_t delta, uint32_t principal_id = INTERNAL_UID) -> int64_t`
  - `Engine::get_node_payload_raw(uint64_t id, uint32_t principal_id = INTERNAL_UID) -> std::optional<std::string>`
  - `Engine::get_raw_key(std::string_view key, uint32_t principal_id = INTERNAL_UID) -> std::optional<std::string>`
  - `Engine::get_out_neighbors_weighted(uint64_t src, std::string_view label, double min_weight = -999999.0) -> std::vector<std::pair<uint64_t, float>>`
  - `Engine::get_in_neighbors_weighted(uint64_t dst, std::string_view label) -> std::vector<std::pair<uint64_t, float>>`
  - `Query::start_index_prefix(std::string prefix) -> Query&`
  - `Query::start_property_query(std::string scope, PropertyQuery q, size_t limit = 100000) -> Query&`
  - `Query::execute_to_flat_buffer(morphe::Buffer& out)` (writes `{"rows": [[col0, ...], ...]}`)
  - `Query::resume(Engine& engine, const std::vector<uint64_t>& starting_nodes, morphe::BufferView plan, morphe::Buffer& out) -> bool`

- [ ] **Step 1: Write failing tests (`tests/test_engine_query_ext.cpp`)**

Create `/home/darkfell/dev/project_morphekvg/tests/test_engine_query_ext.cpp` testing:
1. `AtomicIncrConcurrentAndPersistent`: 8 threads each call `engine.atomic_incr("seq:data_id", 1)` 250 times (`expected == 2000`, all returned IDs strictly unique `1..2000`), close and reopen `Engine` on the same directory, verify next `atomic_incr("seq:data_id", 1) == 2001`.
2. `FlatRowExecutionAndResumePlan`: Seed 5 nodes with raw index prefix `"idx:item:grpA:"`, execute `Query::resume(engine, {}, plan_buf, out_buf)` with `start_index_prefix`, `flat_rows = true`, projections, sort, limit/offset, and verify `out_buf` decodes as `Object{"rows": Array<Array<String>>}` with exact expected values.
3. `PropertyIndexFrontierQuery`: Index numeric values (`10`, `50`, `100`) and unit `"MB"` into `PropertyIndex`, run `Query::start_property_query("zone", PropertyQuery{..., PropertyOp::Between, 20, 80})` + `execute_to_flat_buffer`, verify only the `50` vertex is returned.

- [ ] **Step 2: Implement `Engine` extensions in `include/morphekvg/engine.hpp`**

Add `std::array<std::mutex, 64> atomic_incr_locks_;` and:
- `atomic_incr(std::string_view key, int64_t delta, uint32_t principal_id = INTERNAL_UID)`: hashes `key` to stripe `h & 63`, locks stripe mutex, reads current value from `store_->get_raw(key)` (or `store_->get`), parses little-endian `int64_t` (default `0` if absent, also supports decimal string legacy values), computes `next = cur + delta`, writes 8-byte little-endian `int64_t` via `store_->put(std::string(key), bytes, principal_id)`, returns `next`.
- `get_node_payload_raw`, `get_raw_key`, `get_out_neighbors_weighted`, `get_in_neighbors_weighted`.

- [ ] **Step 3: Implement `Query` extensions in `include/morphekvg/query.hpp`**

Add:
- `start_index_prefix_` + `start_prop_scope_` / `start_prop_query_` in `resolve_frontier()`: when `start_index_prefix_` is set, scans `store_->scan_prefix_kv(...)` and parses 16-hex vertex IDs from values (or trailing `:hex16` key suffixes); when `start_prop_query_` is set, queries `PropertyIndex(store_).query(...)` and parses vertex IDs.
- `execute_to_flat_buffer(morphe::Buffer& out)`: sets `flat_rows_ = true`, executes, clears `out`, initializes root object + `"rows"` array, appends one inner array per row with projected scalar strings.
- Static `Query::resume(Engine& engine, const std::vector<uint64_t>& starting_nodes, morphe::BufferView plan, morphe::Buffer& out)`: deserializes `root_alias`, `start_index_prefix`, `steps` (`out`/`in`), `filters` (nested `and`/`or` groups), `projections` (`alias`, `prop`, `agg`, `distinct`), `sorts`, `groups`, `distinct`, `limit`, `offset`, `flat_rows`, executes, and writes into `out`.

- [ ] **Step 4: Wire `test_morphekvg_engine_query_ext` in `CMakeLists.txt`, build & run CTest**

Run:
```bash
cd /home/darkfell/dev/project_morphekvg
cmake --build build --target test_morphekvg_engine_query_ext -j
ctest --test-dir build -R test_morphekvg_engine_query_ext --output-on-failure
```
Expected: 100% PASS (`3/3` GoogleTest cases).

- [ ] **Step 5: Commit**

```bash
cd /home/darkfell/dev/project_morphekvg
git add include/morphekvg/engine.hpp include/morphekvg/query.hpp tests/test_engine_query_ext.cpp CMakeLists.txt
git commit -m "feat(engine,query): add atomic_incr, flat-row streaming, PropertyIndex frontier, and Query::resume"
```

---

### Task 3: Domain-Agnostic Dendron Query Executor (`morphekvg.row@1` `BytecodeVM` + `CompiledLens`)

**Files:**
- Modify: `/home/darkfell/dev/project_morphekvg/CMakeLists.txt`
- Create: `/home/darkfell/dev/project_morphekvg/include/morphekvg/dendron_query.hpp`
- Create: `/home/darkfell/dev/project_morphekvg/tests/test_dendron_query.cpp`

**Interfaces:**
- Consumes: `project_dendron` (`dendron_core`, `dendron_dialects`, `dendron_codec_lite3`, `dendron_lens_lite3`, optional `dendron_native`), `morphekvg::Engine`, `morphekvg::PropertyIndex`, `morphekvg::Query`.
- Produces:
  - `morphekvg::morphekvg_row_schema() -> std::shared_ptr<const dendron::Schema>` (frozen `core.*` + `morphekvg.row@1`: `field(name)` / `alias_field(alias, name)` / `like(lhs, pattern)` / `is_null(lhs)` / `has_edge(label, target_id)`).
  - `morphekvg::DendronRowContext` (bound to `HostContext` slot 0: active alias→`Node*` table, `Engine*`, optional `ctx` `BufferView`).
  - `morphekvg::DendronQueryExecutor` (thread-safe 512-entry SHA-256 LRU cache of validated `BytecodeProgram` + `CompiledLens`; `execute(Engine&, morphe::BufferView envelope, morphe::Buffer& out, std::string* err = nullptr) -> RpcStatus`).

- [ ] **Step 1: Wire optional `project_dendron` discovery in `project_morphekvg/CMakeLists.txt`**

Add `MORPHEKVG_ENABLE_DENDRON_QUERY` (default `ON` when `../project_dendron/CMakeLists.txt` exists). When enabled:
- `set(DENDRON_BUILD_CLI OFF CACHE BOOL "" FORCE)` / `set(DENDRON_BUILD_TESTS OFF CACHE BOOL "" FORCE)` / `set(DENDRON_ENABLE_Z3 OFF CACHE BOOL "" FORCE)` / `set(LITE3CPP_DIR "${MORPHEKV_DIR}/../project_morphe" CACHE PATH "" FORCE)`
- `if(NOT TARGET dendron_lens_lite3)`: `add_subdirectory("${DENDRON_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/project_dendron")`
- Link `dendron_lens_lite3` (which transitively brings `dendron_codec_lite3`, `dendron_dialects`, `dendron_core`) and define `MORPHEKVG_HAS_DENDRON_QUERY=1` on `morphekvg_engine`.

- [ ] **Step 2: Write failing tests (`tests/test_dendron_query.cpp`)**

Create `/home/darkfell/dev/project_morphekvg/tests/test_dendron_query.cpp` testing:
1. `PredicateBytecodePushdownAndCache`: Build a `morphekvg.row@1` predicate AST `(size >= 100 AND name LIKE "report_%") OR tag == "vip"`, encode via `dendron::encode_lite3`, attach to a `DENDRON_QUERY` envelope with `seed.type = "kv_prefix"` + `flat_rows = true`, execute twice via `DendronQueryExecutor`, verify exact matching rows AND `executor.predicate_cache_hits() >= 1`.
2. `CompiledLensFlatRowProjection`: Attach a `lite3.lens@1` lens (`copy_all` + `drop("secret")` + `set("label", ...)`), execute with `ctx` buffer, verify flat-row projected output contains transformed fields and zero `"secret"` leakage.
3. `HasEdgeAndMultiHopTraversal`: Seed from vertex A, traverse `CONTAINS` to B, filter with `morphekvg.row.has_edge("OWNED_BY", owner_vid)`, verify exact match.
4. `ExecLimitsFailClosed`: Submit a predicate exceeding `max_steps` (e.g. tight `ExecLimits{max_steps = 2}`), verify `execute(...)` returns `RpcStatus::BudgetExceeded` and clears `out`.
5. `InvalidFingerprintFailClosed`: Corrupt schema fingerprint in Lite3 AST bytes, verify `execute(...)` returns `RpcStatus::InvalidFrame`.

- [ ] **Step 3: Implement `include/morphekvg/dendron_query.hpp`**

Implement:
- `register_morphekvg_row_dialect(dendron::SchemaRegistry&)`, `bind_morphekvg_row_handlers(dendron::ExecutionEngine&, const dendron::Schema&)`, `morphekvg_row_schema()` (frozen singleton).
- `DendronQueryExecutor`:
  - `compile_or_get_predicate(std::string_view l3_bytes)` — computes FNV/SHA-256 cache key (using `dendron::sha256_bytes` or `XXH3_64bits` + byte-equality check to prevent collisions!), decodes via `dendron::decode_lite3(morphe::Buffer::from_view(...), *schema, {.verify_fingerprint = true})`, runs `PassManager` (`constant_fold`, `normalize_in_sets`, `enable_bind_locals(true)`), compiles `BytecodeProgram`, caches in mutex-guarded 512-entry LRU.
  - `compile_or_get_lens(std::string_view l3_bytes)` — compiles via `dendron::CompiledLens::compile_lite3(...)`, caches in 512-entry LRU.
  - `execute(Engine& engine, morphe::BufferView envelope, morphe::Buffer& out, std::string* err)`:
    - Resolves frontier from `seed` (`nodes` array | `kv_prefix` string | `prop_index` object `{scope, attr, op, val, num_min, num_max, limit}`).
    - Traverses optional `steps` (`out` / `in` edge hops via `AdjacencyStore`).
    - Evaluates `BytecodeVM::run(*pred_prog, frame, host_ctx, limits)` per candidate tuple (0 heap allocs; returns `RpcStatus::BudgetExceeded` immediately on `ExecStatus::StepLimitExceeded` / `DepthLimitExceeded`).
    - Applies optional `CompiledLens::apply(row_view, lens_out, frame, ctx_view)` per matched row.
    - Applies optional `group_by`, `order_by`, `distinct`, `offset`, `limit` and serializes flat rows into `out` (`{"rows": [[...], ...]}`).

- [ ] **Step 4: Build & run `test_morphekvg_dendron_query`**

Run:
```bash
cd /home/darkfell/dev/project_morphekvg
cmake -B build -S . -DCMAKE_BUILD_TYPE=Release
cmake --build build --target test_morphekvg_dendron_query -j
ctest --test-dir build -R test_morphekvg_dendron_query --output-on-failure
```
Expected: `5/5` GoogleTest cases PASS.

- [ ] **Step 5: Commit**

```bash
cd /home/darkfell/dev/project_morphekvg
git add CMakeLists.txt include/morphekvg/dendron_query.hpp tests/test_dendron_query.cpp
git commit -m "feat(query): add morphekvg.row@1 Dendron BytecodeVM predicate and CompiledLens executor"
```

---

### Task 4: Standalone ZMQ Server (`morphekvg_server`) & Fork-Safe `morphekvg::RemoteClient`

**Files:**
- Create: `/home/darkfell/dev/project_morphekvg/include/morphekvg/rpc_server.hpp`
- Create: `/home/darkfell/dev/project_morphekvg/src/server/morphekvg_server_main.cpp`
- Create: `/home/darkfell/dev/project_morphekvg/include/morphekvg/remote_client.hpp`
- Create: `/home/darkfell/dev/project_morphekvg/tests/test_server_client.cpp`
- Modify: `/home/darkfell/dev/project_morphekvg/CMakeLists.txt`

**Interfaces:**
- Consumes: `rpc_protocol.hpp` (Task 1), `Engine` & `Query::resume` (Task 2), `DendronQueryExecutor` (Task 3).
- Produces:
  - `morphekvg::MorphekvgRpcServer` (`start()`, `stop()`, `bound_endpoint()`, `engine()`, `dendron_executor()`) — usable both by the standalone `morphekvg_server` daemon and embedded in-process in tests on `tcp://127.0.0.1:0` (OS-assigned ephemeral port!).
  - Standalone executable `morphekvg_server` (`--db`, `--bind`, `--cluster-id`, `--threads`, `--cdc-pub`).
  - `morphekvg::RemoteClient`:
    - `add_peer(uint32_t cluster_id, std::string endpoint)`
    - `set_timeout_ms(int ms)`
    - `reset_after_fork()` (for `pthread_atfork` in iRODS agents)
    - `health(uint32_t cluster_id) -> bool`
    - `get_node_payload(uint32_t cluster_id, uint64_t vid) -> std::optional<morphe::Buffer>`
    - `put_node(uint32_t cluster_id, uint64_t vid, std::string_view payload) -> bool`
    - `del_node(uint32_t cluster_id, uint64_t vid) -> bool`
    - `execute_batch(uint32_t cluster_id, const MutationBatch& batch) -> bool`
    - `get_neighbors(uint32_t cluster_id, uint64_t src, std::string_view label, double min_weight = -999999.0) -> std::vector<uint64_t>`
    - `get_in_neighbors(uint32_t cluster_id, uint64_t dst, std::string_view label) -> std::vector<uint64_t>`
    - `get_raw_key(uint32_t cluster_id, std::string_view key) -> std::optional<std::string>`
    - `get_prefix_entries(uint32_t cluster_id, std::string_view prefix, size_t limit = 100000) -> std::vector<std::pair<std::string, std::string>>`
    - `scan_property_index(uint32_t cluster_id, std::string_view scope, const PropertyQuery& q, size_t limit = 100000) -> std::vector<std::string>`
    - `atomic_incr(uint32_t cluster_id, std::string_view key, int64_t delta = 1) -> int64_t`
    - `execute_multi_read(uint32_t cluster_id, std::span<const GraphReadOp> ops) -> std::vector<GraphReadResult>`
    - `resume_query_buffer(uint32_t cluster_id, const std::vector<uint64_t>& starting_nodes, morphe::BufferView plan) -> morphe::Buffer`
    - `execute_dendron_query(uint32_t cluster_id, morphe::BufferView envelope, RpcStatus* out_status = nullptr) -> morphe::Buffer`

- [ ] **Step 1: Write failing integration test (`tests/test_server_client.cpp`)**

Create `/home/darkfell/dev/project_morphekvg/tests/test_server_client.cpp` spinning up an in-process `MorphekvgRpcServer` on `tcp://127.0.0.1:0` and verifying:
1. `AllFourteenOpcodesRoundTrip`: `health`, `put_node`/`get_node_payload`/`del_node`, `execute_batch` (`PutNode` + `AddEdge` + `PutRaw` + `IncNodeInt`), `get_neighbors`/`get_in_neighbors`, `get_raw_key`, `get_prefix_entries`, `scan_property_index` (string + numeric range + unit), `atomic_incr`, `execute_multi_read` (mixed `NodePayload` + `OutNeighbors` + `InNeighbors` + `RawKey`), `resume_query_buffer`, and `execute_dendron_query` (with `BytecodeVM` predicate + `CompiledLens` flat-row output).
2. `ConcurrentClientsMultiThreaded`: 8 client threads concurrently performing `atomic_incr`, `execute_batch`, `execute_multi_read`, and `execute_dendron_query` without error or race.
3. `ForkSafetyResetAfterFork`: Parent calls `health(1)`, calls `fork()`, child calls `client.reset_after_fork()` and performs `atomic_incr` + `get_node_payload` + `_exit(0)`, parent waits and verifies exit code `0` and incremented counter visible from parent!
4. `MalformedFrameRejectedWithoutCrashingServer`: Raw ZMQ DEALER sends garbage magic + invalid opcode `'Z'`, receives `InvalidFrame` response, and subsequent `health(1)` still returns `true`.

- [ ] **Step 2: Implement `include/morphekvg/rpc_server.hpp` and `src/server/morphekvg_server_main.cpp`**

- `MorphekvgRpcServer`:
  - Owns (or borrows) `Engine&`, `DendronQueryExecutor`, `zmq::context_t`, `zmq::socket_t` (`ZMQ_ROUTER`), and an I/O + worker dispatch loop using `zmq::poll` (50 ms shutdown check) + an internal `inproc://morphekvg-replies` push/pull or lock-guarded outbound reply queue so worker threads NEVER touch the `ZMQ_ROUTER` socket concurrently (strict ZMQ thread-safety invariant!).
  - Every inbound frame is validated via `decode_rpc_frame(...)` (`telos_abi::morphekvg_rpc_*`) before dispatch.
  - Exposes `bound_endpoint()` via `ZMQ_LAST_ENDPOINT` so `tcp://127.0.0.1:0` resolves cleanly to the OS-assigned port.
- `src/server/morphekvg_server_main.cpp`: parses `--db`, `--bind`, `--cluster-id`, `--threads`, `--cdc-pub`, installs `SIGINT`/`SIGTERM` handlers, starts `MorphekvgRpcServer`, and flushes `Engine` cleanly on exit.

- [ ] **Step 3: Implement `include/morphekvg/remote_client.hpp`**

- Uses a per-`RemoteClient`-instance generation counter (`fork_epoch_`) + thread-local socket cache keyed by `(client_id, fork_epoch, cluster_id)`.
- `reset_after_fork()` bumps `fork_epoch_` and abandons inherited pre-fork `zmq::context_t*` without calling `zmq_ctx_term` (preventing libzmq's classic post-fork destructor hang!), lazily allocating a fresh `zmq::context_t` in the child process.
- Sets `ZMQ_RCVTIMEO`, `ZMQ_SNDTIMEO`, and `ZMQ_LINGER = 0` on every `DEALER` socket; on timeout, resets the socket cleanly before returning failure.

- [ ] **Step 4: Wire `morphekvg_server` & `test_morphekvg_server_client` in `CMakeLists.txt`, build & run CTest**

Run:
```bash
cd /home/darkfell/dev/project_morphekvg
cmake --build build --target morphekvg_server test_morphekvg_server_client -j
ctest --test-dir build -R test_morphekvg_server_client --output-on-failure
```
Expected: `4/4` GoogleTest cases PASS (including real POSIX `fork()` + `reset_after_fork()` test).

- [ ] **Step 5: Commit**

```bash
cd /home/darkfell/dev/project_morphekvg
git add include/morphekvg/rpc_server.hpp src/server/morphekvg_server_main.cpp include/morphekvg/remote_client.hpp tests/test_server_client.cpp CMakeLists.txt
git commit -m "feat(server,client): add morphekvg_server ZMQ daemon and fork-safe RemoteClient"
```

---

### Task 5: Full Phase 1 Verification Gate, Standalone Daemon Smoke Test & Push

**Files:**
- Verify: entire `/home/darkfell/dev/project_morphekvg` workspace

- [ ] **Step 1: Run full Telos verification + full CTest suite**

Run:
```bash
cd /home/darkfell/dev/project_morphekvg
/home/darkfell/dev/project_telos/build/telos ws verify --dir telos --json
/home/darkfell/dev/project_telos/build/telos ws test --dir telos
cmake --build build -j
ctest --test-dir build --output-on-failure
```
Expected:
- `15/15` Telos modules verified with `0` failed VCs and `0` diagnostics.
- `100%` of CTests passing (`test_morphekvg_wave1..4`, `test_morphekvg_cdc_relay`, `test_morphekvg_rpc`, `test_morphekvg_engine_query_ext`, `test_morphekvg_dendron_query`, `test_morphekvg_server_client`).

- [ ] **Step 2: Smoke-test standalone `morphekvg_server` binary & verify live daemons untouched**

Run:
```bash
TMPDB=$(mktemp -d)
/home/darkfell/dev/project_morphekvg/build/morphekvg_server --db "$TMPDB" --bind tcp://127.0.0.1:15555 --cluster-id 1 --threads 2 &
PID=$!
sleep 0.5
kill -TERM $PID && wait $PID || true
rm -rf "$TMPDB"
curl -sf http://127.0.0.1:8080/healthz
curl -sf http://127.0.0.1:4174/api/studio/health
```
Expected: Clean SIGTERM shutdown with exit `0` + WAL flushed; `:8080` and `:4174` remain healthy.

- [ ] **Step 3: Push Phase 1 commits to `origin/main`**

```bash
cd /home/darkfell/dev/project_morphekvg
git push origin main
git status --short
```
