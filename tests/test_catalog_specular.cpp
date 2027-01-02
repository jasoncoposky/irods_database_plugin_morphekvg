#include "irods/morphekvg/catalog_store.hpp"
#include "morphekvg_test_fixture.hpp"

#include "irods/genquery2_builder.hpp"
#include "irods/rodsErrorTable.h"

#include <dendron/modelcheck_tla.hpp>
#include <dendron/trace_sink.hpp>
#include <gtest/gtest.h>
#include <morphe/morphe.hpp>

#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace irods::morphekvg_catalog {
namespace {

using namespace dendron;
using namespace dendron::modelcheck;
using namespace morphe::literals;

struct TempDirGuard {
    std::filesystem::path path;

    TempDirGuard() {
        std::string tmpl = "/tmp/morphekvg_specular_XXXXXX";
        char* dir = ::mkdtemp(tmpl.data());
        if (dir != nullptr) {
            path = dir;
        }
    }

    ~TempDirGuard() {
        if (!path.empty()) {
            std::error_code ec;
            std::filesystem::remove_all(path, ec);
        }
    }

    TempDirGuard(const TempDirGuard&) = delete;
    TempDirGuard& operator=(const TempDirGuard&) = delete;
};

struct SpecularEnvGuard {
    bool had_prev = false;
    std::string prev;

    SpecularEnvGuard() {
        if (const char* v = std::getenv("SPECULAR_TRACE_FILE")) {
            had_prev = true;
            prev = v;
        }
    }

    void set(const std::string& path) const {
        ::setenv("SPECULAR_TRACE_FILE", path.c_str(), 1);
        dendron::trace::reload_from_env();
    }

    void unset() const {
        ::unsetenv("SPECULAR_TRACE_FILE");
        dendron::trace::reload_from_env();
    }

    ~SpecularEnvGuard() {
        if (had_prev) {
            ::setenv("SPECULAR_TRACE_FILE", prev.c_str(), 1);
        } else {
            ::unsetenv("SPECULAR_TRACE_FILE");
        }
        dendron::trace::reload_from_env();
    }

    SpecularEnvGuard(const SpecularEnvGuard&) = delete;
    SpecularEnvGuard& operator=(const SpecularEnvGuard&) = delete;
};

bool write_text_file(const std::filesystem::path& p, std::string_view content) {
    std::error_code ec;
    std::filesystem::create_directories(p.parent_path(), ec);
    std::FILE* f = std::fopen(p.c_str(), "wb");
    if (f == nullptr) {
        return false;
    }
    const size_t n = std::fwrite(content.data(), 1, content.size(), f);
    std::fclose(f);
    return n == content.size();
}

std::string read_text_file(const std::filesystem::path& p) {
    std::FILE* f = std::fopen(p.c_str(), "rb");
    if (f == nullptr) {
        return {};
    }
    std::string out;
    char buf[4096];
    while (true) {
        const size_t n = std::fread(buf, 1, sizeof(buf), f);
        if (n > 0) {
            out.append(buf, n);
        }
        if (n < sizeof(buf)) {
            break;
        }
    }
    std::fclose(f);
    return out;
}

struct CmdResult {
    int exit_code = -1;
    std::string output;
};

std::string shell_quote(std::string_view s) {
    std::string out = "'";
    for (char c : s) {
        if (c == '\'') {
            out += "'\\''";
        } else {
            out.push_back(c);
        }
    }
    out.push_back('\'');
    return out;
}

CmdResult run_cmd(const std::string& cmd) {
    CmdResult res;
    std::string full = cmd + " 2>&1";
    std::FILE* pipe = ::popen(full.c_str(), "r");
    if (pipe == nullptr) {
        return res;
    }
    char buf[4096];
    while (true) {
        const size_t n = std::fread(buf, 1, sizeof(buf), pipe);
        if (n > 0) {
            res.output.append(buf, n);
        }
        if (n < sizeof(buf)) {
            break;
        }
    }
    const int status = ::pclose(pipe);
    if (WIFEXITED(status)) {
        res.exit_code = WEXITSTATUS(status);
    } else {
        res.exit_code = -1;
    }
    return res;
}

bool extract_json_int(std::string_view json, std::string_view key, int64_t& out) {
    const std::string needle = "\"" + std::string(key) + "\":";
    const size_t pos = json.find(needle);
    if (pos == std::string_view::npos) {
        return false;
    }
    size_t i = pos + needle.size();
    while (i < json.size() && (json[i] == ' ' || json[i] == '\t')) {
        ++i;
    }
    bool neg = false;
    if (i < json.size() && json[i] == '-') {
        neg = true;
        ++i;
    }
    if (i >= json.size() || json[i] < '0' || json[i] > '9') {
        return false;
    }
    int64_t val = 0;
    while (i < json.size() && json[i] >= '0' && json[i] <= '9') {
        val = val * 10 + (json[i] - '0');
        ++i;
    }
    out = neg ? -val : val;
    return true;
}

bool extract_json_string(std::string_view json, std::string_view key, std::string& out) {
    const std::string needle = "\"" + std::string(key) + "\":";
    const size_t pos = json.find(needle);
    if (pos == std::string_view::npos) {
        return false;
    }
    size_t i = pos + needle.size();
    while (i < json.size() && (json[i] == ' ' || json[i] == '\t')) {
        ++i;
    }
    if (i >= json.size() || json[i] != '"') {
        return false;
    }
    ++i;
    out.clear();
    while (i < json.size()) {
        char c = json[i++];
        if (c == '"') {
            return true;
        }
        if (c == '\\' && i < json.size()) {
            char esc = json[i++];
            switch (esc) {
                case '"':  out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case 'n':  out.push_back('\n'); break;
                case 'r':  out.push_back('\r'); break;
                case 't':  out.push_back('\t'); break;
                default:   out.push_back(esc); break;
            }
        } else {
            out.push_back(c);
        }
    }
    return false;
}

// Builds the canonical `dendron.protocol@1` AST for CatalogConcurrency.
// When `buggy_uses_race == true`, omits the atomic `uses < UsesLimit` guard in `UseTicket`,
// reproducing a concurrent ticket overuse race that violates `NoTicketUsesOverrun`.
AstModule build_catalog_concurrency_protocol_ast(const std::string& module_name,
                                                 bool buggy_uses_race) {
    const Schema& s = protocol_schema();
    const OpId op_spec = *s.find_op("dendron.protocol.spec");
    const OpId op_var = *s.find_op("dendron.protocol.var");
    const OpId op_act = *s.find_op("dendron.protocol.action");
    const OpId op_inv = *s.find_op("dendron.protocol.invariant");

    AstBuilder b;
    b.set_schema_fingerprint(s.fingerprint());

    const NodeId v_uses = b.node(op_var, NodeCategory::Stmt)
                              .attr("name", Value::from_string("uses"))
                              .attr("init_expr", Value::from_string("0"))
                              .build();
    const NodeId v_write_files = b.node(op_var, NodeCategory::Stmt)
                                     .attr("name", Value::from_string("writeFiles"))
                                     .attr("init_expr", Value::from_string("0"))
                                     .build();
    const NodeId v_write_bytes = b.node(op_var, NodeCategory::Stmt)
                                     .attr("name", Value::from_string("writeBytes"))
                                     .attr("init_expr", Value::from_string("0"))
                                     .build();
    const NodeId v_seq = b.node(op_var, NodeCategory::Stmt)
                             .attr("name", Value::from_string("seq"))
                             .attr("init_expr", Value::from_string("0"))
                             .build();
    const NodeId v_prev_seq = b.node(op_var, NodeCategory::Stmt)
                                  .attr("name", Value::from_string("prevSeq"))
                                  .attr("init_expr", Value::from_string("0"))
                                  .build();
    const NodeId v_batch_ver = b.node(op_var, NodeCategory::Stmt)
                                   .attr("name", Value::from_string("batchVersion"))
                                   .attr("init_expr", Value::from_string("0"))
                                   .build();
    const NodeId v_index_ver = b.node(op_var, NodeCategory::Stmt)
                                   .attr("name", Value::from_string("indexVersion"))
                                   .attr("init_expr", Value::from_string("0"))
                                   .build();
    const NodeId v_ticket_active = b.node(op_var, NodeCategory::Stmt)
                                       .attr("name", Value::from_string("ticketActive"))
                                       .attr("init_expr", Value::from_string("FALSE"))
                                       .build();

    const NodeId a_create_ticket =
        b.node(op_act, NodeCategory::Stmt)
            .attr("name", Value::from_string("CreateTicket"))
            .attr("guard", Value::from_string("~ticketActive /\\ batchVersion < MaxBatches"))
            .attr("effect", Value::from_string(
                                "ticketActive' = TRUE /\\ uses' = 0 /\\ writeFiles' = 0 /\\ "
                                "writeBytes' = 0 /\\ batchVersion' = batchVersion + 1 /\\ "
                                "indexVersion' = indexVersion + 1"))
            .build();

    const std::string use_guard =
        buggy_uses_race
            ? "ticketActive /\\ uses <= UsesLimit"
            : "ticketActive /\\ uses < UsesLimit";

    const NodeId a_use_ticket =
        b.node(op_act, NodeCategory::Stmt)
            .attr("name", Value::from_string("UseTicket"))
            .attr("guard", Value::from_string(use_guard))
            .attr("effect", Value::from_string("uses' = uses + 1"))
            .build();

    const NodeId a_record_write_file =
        b.node(op_act, NodeCategory::Stmt)
            .attr("name", Value::from_string("RecordWriteFile"))
            .attr("guard", Value::from_string("ticketActive /\\ writeFiles < WriteFileLimit"))
            .attr("effect", Value::from_string("writeFiles' = writeFiles + 1"))
            .build();

    const NodeId a_record_write_bytes =
        b.node(op_act, NodeCategory::Stmt)
            .attr("name", Value::from_string("RecordWriteBytes"))
            .attr("guard", Value::from_string("ticketActive /\\ writeBytes < WriteByteLimit"))
            .attr("effect", Value::from_string(
                                "\\E delta \\in 1..(WriteByteLimit - writeBytes) : "
                                "writeBytes' = writeBytes + delta"))
            .build();

    const NodeId a_commit_batch =
        b.node(op_act, NodeCategory::Stmt)
            .attr("name", Value::from_string("CommitBatch"))
            .attr("guard", Value::from_string("batchVersion < MaxBatches"))
            .attr("effect", Value::from_string(
                                "batchVersion' = batchVersion + 1 /\\ "
                                "indexVersion' = indexVersion + 1"))
            .build();

    const NodeId a_atomic_incr_seq =
        b.node(op_act, NodeCategory::Stmt)
            .attr("name", Value::from_string("AtomicIncrSeq"))
            .attr("guard", Value::from_string("seq < MaxSeq"))
            .attr("effect", Value::from_string("prevSeq' = seq /\\ seq' = seq + 1"))
            .build();

    const NodeId a_delete_ticket =
        b.node(op_act, NodeCategory::Stmt)
            .attr("name", Value::from_string("DeleteTicket"))
            .attr("guard", Value::from_string("ticketActive /\\ batchVersion < MaxBatches"))
            .attr("effect", Value::from_string(
                                "ticketActive' = FALSE /\\ uses' = 0 /\\ writeFiles' = 0 /\\ "
                                "writeBytes' = 0 /\\ batchVersion' = batchVersion + 1 /\\ "
                                "indexVersion' = indexVersion + 1"))
            .build();

    const NodeId inv_uses = b.node(op_inv, NodeCategory::Stmt)
                                .attr("name", Value::from_string("NoTicketUsesOverrun"))
                                .attr("expr", Value::from_string("uses <= UsesLimit"))
                                .build();
    const NodeId inv_files = b.node(op_inv, NodeCategory::Stmt)
                                 .attr("name", Value::from_string("NoWriteFileOverrun"))
                                 .attr("expr", Value::from_string("writeFiles <= WriteFileLimit"))
                                 .build();
    const NodeId inv_bytes = b.node(op_inv, NodeCategory::Stmt)
                                 .attr("name", Value::from_string("NoWriteByteOverrun"))
                                 .attr("expr", Value::from_string("writeBytes <= WriteByteLimit"))
                                 .build();
    const NodeId inv_batch = b.node(op_inv, NodeCategory::Stmt)
                                 .attr("name", Value::from_string("AtomicBatchVisibility"))
                                 .attr("expr", Value::from_string("batchVersion = indexVersion"))
                                 .build();
    const NodeId inv_seq = b.node(op_inv, NodeCategory::Stmt)
                               .attr("name", Value::from_string("MonotonicSequence"))
                               .attr("expr", Value::from_string("seq >= prevSeq /\\ prevSeq >= 0"))
                               .build();

    const NodeId root =
        b.node(op_spec, NodeCategory::Stmt)
            .attr("name", Value::from_string(module_name))
            .attr("constants",
                  Value::from_string("UsesLimit, WriteFileLimit, WriteByteLimit, MaxSeq, MaxBatches"))
            .attr("const_assignments",
                  Value::from_string(
                      "UsesLimit = 2; WriteFileLimit = 2; WriteByteLimit = 2; MaxSeq = 3; MaxBatches = 8"))
            .attr("check_deadlock", Value::from_bool(false))
            .child(v_uses)
            .child(v_write_files)
            .child(v_write_bytes)
            .child(v_seq)
            .child(v_prev_seq)
            .child(v_batch_ver)
            .child(v_index_ver)
            .child(v_ticket_active)
            .child(a_create_ticket)
            .child(a_use_ticket)
            .child(a_record_write_file)
            .child(a_record_write_bytes)
            .child(a_commit_batch)
            .child(a_atomic_incr_seq)
            .child(a_delete_ticket)
            .child(inv_uses)
            .child(inv_files)
            .child(inv_bytes)
            .child(inv_batch)
            .child(inv_seq)
            .build();

    b.add_root(root);
    return b.build_mutable();
}

// Intentionally buggy pre-fix ticket uses check: omits `uses_count < uses_limit`,
// reproducing a concurrent read-modify-write race that permits uses > uses_limit.
const char* kBuggyTicketCoreTelos = R"TELOS((module "irods_db_core"
  (ir_version 7)

  (fn "fn:irods_db_ticket_check_uses"
    (name "irods_db_ticket_check_uses")
    (export_c true)
    (vis public)
    (params (uses_count i64) (uses_limit i64))
    (ret i64)
    (effects pure)
    (body
      (let _ignored_limit i64 (var uses_limit))
      (if (or (lt (var uses_count) (i64 0)) (gte (var uses_count) (i64 9223372036854775807)))
        (then (ret (i64 -1))))
      (ret (add (var uses_count) (i64 1)))))
)
)TELOS";

const char* kReplayWorkspaceJson = R"JSON({
  "build": {
    "artifact_kind": "lib",
    "cpu": "generic",
    "lto": false,
    "opt_level": "O0"
  },
  "default_format": "sexpr",
  "modules": [
    {
      "name": "irods_db_core",
      "path": "modules/irods_db_core.telos"
    },
    {
      "name": "replay_ticket_overuse_race",
      "path": "modules/replay_ticket_overuse_race.telos"
    }
  ],
  "schema_version": 1,
  "workspace_name": "irods_db_specular_replay"
}
)JSON";

bool check_specular_prerequisites(std::string& missing_reason) {
    if (!std::filesystem::exists(MORPHEKVG_SPECULAR_RUNNER)) {
        missing_reason = std::string("specular_run.py not found at ") + MORPHEKVG_SPECULAR_RUNNER;
        return false;
    }
    if (!std::filesystem::exists(MORPHEKVG_TLA2TOOLS_JAR)) {
        missing_reason = std::string("tla2tools.jar not found at ") + MORPHEKVG_TLA2TOOLS_JAR;
        return false;
    }
    if (run_cmd("command -v python3").exit_code != 0) {
        missing_reason = "python3 not found on PATH";
        return false;
    }
    if (run_cmd("command -v java").exit_code != 0) {
        missing_reason = "java not found on PATH";
        return false;
    }
    return true;
}

bool check_telos_prerequisite(std::string& missing_reason) {
    const std::string_view telos_bin{MORPHEKVG_TELOS_BIN};
    if (telos_bin.empty() || !std::filesystem::exists(telos_bin)) {
        missing_reason = std::string("telos binary not found at '") + std::string(telos_bin) + "'";
        return false;
    }
    return true;
}

// =============================================================================
// Pillar 1 — Loop B: Exhaustive TLC Model Check + Committed Spec Drift Guard
// =============================================================================
TEST(CatalogSpecularTest, LoopBExhaustiveTlcModelCheckPasses) {
    AstModule mod = build_catalog_concurrency_protocol_ast("CatalogConcurrency", false);
    auto emitted = emit_tla_bundle(mod);
    ASSERT_TRUE(emitted.ok());
    const EmittedTlaBundle& bundle = emitted.value();

    const std::filesystem::path specs_dir =
        std::filesystem::path(MORPHEKVG_SOURCE_DIR) / "specs" / "tla";
    EXPECT_EQ(read_text_file(specs_dir / "CatalogConcurrency.tla"), bundle.tla_source);
    EXPECT_EQ(read_text_file(specs_dir / "CatalogConcurrency.cfg"), bundle.cfg_source);
    EXPECT_EQ(read_text_file(specs_dir / "CatalogConcurrencyTrace.tla"), bundle.trace_tla_source);
    EXPECT_EQ(read_text_file(specs_dir / "CatalogConcurrencyTrace.cfg"), bundle.trace_cfg_source);

    std::string missing;
    if (!check_specular_prerequisites(missing)) {
        GTEST_SKIP() << "Skipping TLC check: " << missing;
    }

    TempDirGuard tmp;
    ASSERT_FALSE(tmp.path.empty());
    const auto report_path = tmp.path / "loop_b_report.json";

    const std::string cmd =
        "python3 " + shell_quote(MORPHEKVG_SPECULAR_RUNNER) +
        " --mode check"
        " --spec " + shell_quote((specs_dir / "CatalogConcurrency.tla").string()) +
        " --cfg " + shell_quote((specs_dir / "CatalogConcurrency.cfg").string()) +
        " --tla2tools " + shell_quote(MORPHEKVG_TLA2TOOLS_JAR) +
        " --workers 2"
        " --out-json " + shell_quote(report_path.string());

    CmdResult res = run_cmd(cmd);
    ASSERT_EQ(res.exit_code, 0) << res.output << "\nReport:\n" << read_text_file(report_path);

    const std::string report = read_text_file(report_path);
    std::string verdict;
    ASSERT_TRUE(extract_json_string(report, "verdict", verdict));
    EXPECT_EQ(verdict, "PASS");

    int64_t distinct_states = 0;
    int64_t states_generated = 0;
    ASSERT_TRUE(extract_json_int(report, "distinct_states", distinct_states));
    ASSERT_TRUE(extract_json_int(report, "states_generated", states_generated));
    EXPECT_GT(distinct_states, 100);
    std::printf("[morphekvg-specular] Loop B TLC PASS: states_generated=%lld distinct_states=%lld\n",
                static_cast<long long>(states_generated),
                static_cast<long long>(distinct_states));
}

// =============================================================================
// Pillar 2 — Buggy Ticket Race Counterexample -> Telos IR v7 AST `@test` Replay
// =============================================================================
TEST(CatalogSpecularTest, BuggyTicketRaceCounterexampleToTelosReplay) {
    std::string missing;
    if (!check_specular_prerequisites(missing)) {
        GTEST_SKIP() << "Skipping TLC counterexample replay: " << missing;
    }
    if (!check_telos_prerequisite(missing)) {
        GTEST_SKIP() << "Skipping Telos replay test: " << missing;
    }

    TempDirGuard tmp;
    ASSERT_FALSE(tmp.path.empty());

    // 1. Emit the buggy protocol variant and run real TLC -> MUST VIOLATE NoTicketUsesOverrun!
    AstModule buggy_mod = build_catalog_concurrency_protocol_ast("CatalogConcurrencyBuggy", true);
    auto emitted = emit_tla_bundle(buggy_mod);
    ASSERT_TRUE(emitted.ok());

    const auto spec_path = tmp.path / "CatalogConcurrencyBuggy.tla";
    const auto cfg_path = tmp.path / "CatalogConcurrencyBuggy.cfg";
    const auto report_path = tmp.path / "buggy_report.json";
    ASSERT_TRUE(write_text_file(spec_path, emitted.value().tla_source));
    ASSERT_TRUE(write_text_file(cfg_path, emitted.value().cfg_source));

    const std::string check_cmd =
        "python3 " + shell_quote(MORPHEKVG_SPECULAR_RUNNER) +
        " --mode check"
        " --spec " + shell_quote(spec_path.string()) +
        " --cfg " + shell_quote(cfg_path.string()) +
        " --tla2tools " + shell_quote(MORPHEKVG_TLA2TOOLS_JAR) +
        " --workers 2"
        " --out-json " + shell_quote(report_path.string());

    CmdResult check_res = run_cmd(check_cmd);
    ASSERT_EQ(check_res.exit_code, 2) << check_res.output;

    const std::string report = read_text_file(report_path);
    std::string verdict;
    std::string violated_inv;
    std::string tlc_stdout;
    ASSERT_TRUE(extract_json_string(report, "verdict", verdict));
    ASSERT_EQ(verdict, "VIOLATION");
    ASSERT_TRUE(extract_json_string(report, "violated_invariant", violated_inv));
    ASSERT_EQ(violated_inv, "NoTicketUsesOverrun");
    ASSERT_TRUE(extract_json_string(report, "tlc_stdout", tlc_stdout));

    // 2. Parse counterexample and lower into a real Telos IR v7 `.telos` `@test` module
    auto parsed_ce = parse_tlc_counterexample(tlc_stdout);
    ASSERT_TRUE(parsed_ce.ok());
    ASSERT_EQ(parsed_ce.value().violated_invariant, "NoTicketUsesOverrun");
    ASSERT_GE(parsed_ce.value().steps.size(), size_t{5});

    TelosReplayBinding binding;
    binding.module_name = "replay_ticket_overuse_race";
    binding.target_module_import = "(import \"irods_db_core\" (as \"db\"))";
    binding.state_init_telos =
        "(let cur_uses i64 (i64 {{uses}}))\n"
        "(let uses_limit i64 (i64 2))\n"
        "(let overrun i64 (i64 0))";
    binding.action_rules.push_back({
        "CreateTicket",
        "(set cur_uses (i64 0))",
    });
    binding.action_rules.push_back({
        "UseTicket",
        "(let next_u_{{step}} i64 (call \"db::fn:irods_db_ticket_check_uses\" (var cur_uses) (var uses_limit)))\n"
        "(if (gte (var next_u_{{step}}) (i64 0))\n"
        "  (then (set cur_uses (var next_u_{{step}}))))\n"
        "(if (gt (var cur_uses) (var uses_limit))\n"
        "  (then (set overrun (i64 1))))",
    });
    binding.action_rules.push_back({"RecordWriteFile", "(let _rwf_{{step}} i64 (var cur_uses))"});
    binding.action_rules.push_back({"RecordWriteBytes", "(let _rwb_{{step}} i64 (var cur_uses))"});
    binding.action_rules.push_back({"CommitBatch", "(let _cb_{{step}} i64 (var cur_uses))"});
    binding.action_rules.push_back({"AtomicIncrSeq", "(let _seq_{{step}} i64 (var cur_uses))"});
    binding.action_rules.push_back({"DeleteTicket", "(set cur_uses (i64 0))"});
    binding.invariant_check_telos =
        "(if (neq (var overrun) (i64 0))\n"
        "  (then (ret (i32 {{step}}))))";

    auto telos_replay = emit_telos_replay_module(parsed_ce.value(), binding);
    ASSERT_TRUE(telos_replay.ok());

    const auto ws_dir = tmp.path / "telos_replay_ws";
    ASSERT_TRUE(write_text_file(ws_dir / "telos.workspace.json", kReplayWorkspaceJson));
    ASSERT_TRUE(write_text_file(ws_dir / "modules" / "irods_db_core.telos", kBuggyTicketCoreTelos));
    ASSERT_TRUE(write_text_file(ws_dir / "modules" / "replay_ticket_overuse_race.telos",
                                telos_replay.value()));

    const std::string ws_test_cmd =
        shell_quote(MORPHEKVG_TELOS_BIN) + " ws test --no-cache --dir " + shell_quote(ws_dir.string());
    const std::string ws_verify_cmd =
        shell_quote(MORPHEKVG_TELOS_BIN) + " ws verify --no-cache --dir " + shell_quote(ws_dir.string());

    // 3. Against buggy logic -> generated `.telos` replay `@test` MUST FAIL!
    CmdResult buggy_res = run_cmd(ws_test_cmd);
    EXPECT_NE(buggy_res.exit_code, 0)
        << "Buggy Telos module unexpectedly passed:\n" << buggy_res.output;

    // 4. Swap ONLY `irods_db_core.telos` to committed Z3-verified module -> MUST PASS!
    const std::filesystem::path real_core_telos =
        std::filesystem::path(MORPHEKVG_SOURCE_DIR) / "telos" / "modules" / "irods_db_core.telos";
    ASSERT_TRUE(write_text_file(ws_dir / "modules" / "irods_db_core.telos",
                                read_text_file(real_core_telos)));

    CmdResult fixed_test_res = run_cmd(ws_test_cmd);
    EXPECT_EQ(fixed_test_res.exit_code, 0)
        << "Fixed Telos replay test failed:\n" << fixed_test_res.output
        << "\nReplay module:\n" << telos_replay.value();

    CmdResult fixed_verify_res = run_cmd(ws_verify_cmd);
    EXPECT_EQ(fixed_verify_res.exit_code, 0)
        << "Fixed Telos ws verify failed:\n" << fixed_verify_res.output;

    std::printf("[morphekvg-specular] Counterexample -> Telos Replay: ce_steps=%zu buggy_rc=%d fixed_test_rc=%d verify_rc=%d\n",
                parsed_ce.value().steps.size(),
                buggy_res.exit_code,
                fixed_test_res.exit_code,
                fixed_verify_res.exit_code);
}

// =============================================================================
// Pillar 3 — Loop A: Real CatalogStore + Real morphekvg_server Trace Validation
// =============================================================================
TEST(CatalogSpecularTest, LoopARealCatalogStoreTraceValidationPasses) {
    TempDirGuard tmp;
    ASSERT_FALSE(tmp.path.empty());

    irods::morphekvg_test::MorphekvgServerProcess server;
    server.start(1);

    CatalogConfig cfg;
    cfg.endpoints = {server.endpoint()};
    cfg.local_cluster_id = 1;
    cfg.local_zone_name = "tempZone";
    cfg.admin_user = "rods";
    cfg.default_resource = "demoResc";
    cfg.default_resource_vault = "/vault/demoResc";

    // Bootstrap catalog entities BEFORE enabling trace so trace starts cleanly at Init
    data_id_t data_id = 0;
    snowflake_id_t data_sid = 0;
    snowflake_id_t user_sid = 0;
    {
        CatalogStore setup(cfg);
        ASSERT_TRUE(setup.connect().ok());
        ASSERT_TRUE(setup.initialize_catalog().ok());

        collection c;
        c.name = "/tempZone/home/rods/spec_dir";
        c.parent_name = "/tempZone/home/rods";
        c.owner_name = "rods";
        c.owner_zone = "tempZone";
        coll_id_t cid = 0;
        ASSERT_TRUE(setup.register_collection(c, cid).ok());

        data_object dobj;
        dobj.coll_id = cid;
        dobj.coll_name = c.name;
        dobj.name = "sample.bin";
        dobj.full_path = c.name + "/sample.bin";
        dobj.owner_name = "rods";
        dobj.owner_zone = "tempZone";
        dobj.size = 64;
        ASSERT_TRUE(setup.register_data_object(dobj, data_id).ok());

        EntityType et = EntityType::Collection;
        ASSERT_TRUE(setup.resolve_path(dobj.full_path, data_sid, et).ok());
        ASSERT_EQ(et, EntityType::DataObject);
        user_sid = setup.resolve_user("rods", "tempZone");
        ASSERT_NE(user_sid, snowflake_id_t{0});
    }

    SpecularEnvGuard env_guard;
    const auto trace_path = tmp.path / "catalog_concurrency_trace.ndjson";
    env_guard.set(trace_path.string());
    ASSERT_TRUE(dendron::trace::enabled());

    {
        CatalogStore store(cfg);
        ASSERT_TRUE(store.connect().ok());

        // 1. AtomicIncrSeq (verify real server-returned monotonic sequence values)
        uint64_t seq_val1 = 0;
        uint64_t seq_val2 = 0;
        ASSERT_TRUE(store.get_next_sequence_value("specular_seq", seq_val1).ok());
        ASSERT_TRUE(store.get_next_sequence_value("specular_seq", seq_val2).ok());
        EXPECT_EQ(seq_val1, uint64_t{1});
        EXPECT_EQ(seq_val2, uint64_t{2});

        // 2. CommitBatch (explicit AVU metadata write)
        avu meta;
        meta.id = 88001;
        meta.attribute = "specular_tag";
        meta.value = "verified";
        ASSERT_TRUE(store.add_avu_metadata("-d", "/tempZone/home/rods/spec_dir/sample.bin", meta).ok());

        // 3. CreateTicket (explicit ticket_id so sequence stays clean)
        ASSERT_TRUE(store.create_ticket(9001, "spec_tkt_1", "write",
                                        data_sid, EntityType::DataObject,
                                        user_sid, "rods")
                        .ok());

        // Configure limits matching CatalogConcurrency.cfg (UsesLimit=2, WriteFileLimit=2, WriteByteLimit=2)
        ASSERT_TRUE(store.modify_ticket("spec_tkt_1", "uses", "2", "", "rods", true).ok());
        ASSERT_TRUE(store.modify_ticket("spec_tkt_1", "write-file", "2", "", "rods", true).ok());
        ASSERT_TRUE(store.modify_ticket("spec_tkt_1", "write-byte", "2", "", "rods", true).ok());

        // 4. UseTicket + RecordWriteFile (first write to data_id)
        ASSERT_TRUE(store.increment_ticket_uses("spec_tkt_1", data_id).ok());

        // 5. UseTicket (second use on same data_id already in session -> no extra write-file)
        ASSERT_TRUE(store.increment_ticket_uses("spec_tkt_1", data_id).ok());

        // Over-limit use MUST be rejected cleanly without emitting an invalid trace step
        EXPECT_EQ(store.increment_ticket_uses("spec_tkt_1", data_id).code(), CAT_TICKET_USES_EXCEEDED);

        // 6. RecordWriteBytes (1 + 1 == 2 == WriteByteLimit; 3rd byte MUST be rejected)
        ASSERT_TRUE(store.update_ticket_write_bytes("spec_tkt_1", data_sid, 1).ok());
        ASSERT_TRUE(store.update_ticket_write_bytes("spec_tkt_1", data_sid, 1).ok());
        EXPECT_EQ(store.update_ticket_write_bytes("spec_tkt_1", data_sid, 1).code(),
                  CAT_TICKET_WRITE_BYTES_EXCEEDED);

        // 7. DeleteTicket
        ASSERT_TRUE(store.delete_ticket("spec_tkt_1", "rods", true).ok());
    }

    dendron::trace::flush();
    dendron::trace::close();
    ASSERT_EQ(dendron::trace::write_errors(), uint64_t{0});
    env_guard.unset();

    std::string missing;
    if (!check_specular_prerequisites(missing)) {
        GTEST_SKIP() << "Skipping TLC trace validation: " << missing;
    }

    const std::filesystem::path specs_dir =
        std::filesystem::path(MORPHEKVG_SOURCE_DIR) / "specs" / "tla";
    const auto report_path = tmp.path / "loop_a_report.json";

    const std::string cmd =
        "python3 " + shell_quote(MORPHEKVG_SPECULAR_RUNNER) +
        " --mode validate-trace"
        " --spec " + shell_quote((specs_dir / "CatalogConcurrency.tla").string()) +
        " --trace-spec " + shell_quote((specs_dir / "CatalogConcurrencyTrace.tla").string()) +
        " --trace-cfg " + shell_quote((specs_dir / "CatalogConcurrencyTrace.cfg").string()) +
        " --trace " + shell_quote(trace_path.string()) +
        " --expected-actions CreateTicket,UseTicket,RecordWriteFile,RecordWriteBytes,CommitBatch,AtomicIncrSeq,DeleteTicket"
        " --tla2tools " + shell_quote(MORPHEKVG_TLA2TOOLS_JAR) +
        " --out-json " + shell_quote(report_path.string());

    CmdResult res = run_cmd(cmd);
    ASSERT_EQ(res.exit_code, 0)
        << "Loop A trace validation failed:\n" << res.output
        << "\nTrace:\n" << read_text_file(trace_path)
        << "\nReport:\n" << read_text_file(report_path);

    const std::string report = read_text_file(report_path);
    std::string verdict;
    ASSERT_TRUE(extract_json_string(report, "verdict", verdict));
    EXPECT_EQ(verdict, "PASS");
    std::printf("[morphekvg-specular] Loop A real CatalogStore trace validation PASS (7/7 actions covered)\n");
}

// =============================================================================
// Pillar 4 — Live Multi-Thread Ticket Linearizability Against Real morphekvg_server
// =============================================================================
TEST(CatalogSpecularTest, LiveMultiThreadTicketLinearizability) {
    irods::morphekvg_test::MorphekvgServerProcess server;
    server.start(1);

    CatalogConfig cfg;
    cfg.endpoints = {server.endpoint()};
    cfg.local_cluster_id = 1;
    cfg.local_zone_name = "tempZone";
    cfg.admin_user = "rods";
    cfg.default_resource = "demoResc";
    cfg.default_resource_vault = "/vault/demoResc";

    CatalogStore admin_store(cfg);
    ASSERT_TRUE(admin_store.connect().ok());
    ASSERT_TRUE(admin_store.initialize_catalog().ok());

    collection c;
    c.name = "/tempZone/home/rods/lin_dir";
    c.parent_name = "/tempZone/home/rods";
    c.owner_name = "rods";
    c.owner_zone = "tempZone";
    coll_id_t cid = 0;
    ASSERT_TRUE(admin_store.register_collection(c, cid).ok());

    data_object dobj;
    dobj.coll_id = cid;
    dobj.coll_name = c.name;
    dobj.name = "hot.dat";
    dobj.full_path = c.name + "/hot.dat";
    dobj.owner_name = "rods";
    dobj.owner_zone = "tempZone";
    dobj.size = 4096;
    data_id_t did = 0;
    ASSERT_TRUE(admin_store.register_data_object(dobj, did).ok());

    snowflake_id_t data_sid = 0;
    EntityType et = EntityType::Collection;
    ASSERT_TRUE(admin_store.resolve_path(dobj.full_path, data_sid, et).ok());
    const snowflake_id_t user_sid = admin_store.resolve_user("rods", "tempZone");
    ASSERT_NE(user_sid, snowflake_id_t{0});

    ASSERT_TRUE(admin_store.create_ticket(0, "lin_tkt_5", "write",
                                          data_sid, EntityType::DataObject,
                                          user_sid, "rods")
                    .ok());
    ASSERT_TRUE(admin_store.modify_ticket("lin_tkt_5", "uses", "5", "", "rods", true).ok());
    ASSERT_TRUE(admin_store.modify_ticket("lin_tkt_5", "write-file", "0", "", "rods", true).ok());
    ASSERT_TRUE(admin_store.modify_ticket("lin_tkt_5", "write-byte", "1000", "", "rods", true).ok());

    constexpr int kThreads = 4;
    constexpr int kUseAttemptsPerThread = 15;
    constexpr int kByteAttemptsPerThread = 10;

    // 4 independent CatalogStore clients (modeling 4 concurrent irodsAgent processes)
    // hammer increment_ticket_uses with uses_limit = 5 -> MUST admit EXACTLY 5!
    std::atomic<int> ready_uses{0};
    std::atomic<bool> go_uses{false};
    std::atomic<int> uses_ok{0};
    std::atomic<int> uses_exceeded{0};
    std::atomic<int> uses_other_err{0};

    std::vector<std::thread> workers;
    workers.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
        workers.emplace_back([&]() {
            CatalogStore worker(cfg);
            if (!worker.connect().ok()) {
                uses_other_err.fetch_add(1, std::memory_order_relaxed);
                ready_uses.fetch_add(1, std::memory_order_release);
                return;
            }
            ready_uses.fetch_add(1, std::memory_order_release);
            while (!go_uses.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            for (int i = 0; i < kUseAttemptsPerThread; ++i) {
                auto err = worker.increment_ticket_uses("lin_tkt_5", 0);
                if (err.ok()) {
                    uses_ok.fetch_add(1, std::memory_order_relaxed);
                } else if (err.code() == CAT_TICKET_USES_EXCEEDED) {
                    uses_exceeded.fetch_add(1, std::memory_order_relaxed);
                } else {
                    uses_other_err.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }
    while (ready_uses.load(std::memory_order_acquire) < kThreads) {
        std::this_thread::yield();
    }
    go_uses.store(true, std::memory_order_release);
    for (auto& th : workers) {
        th.join();
    }
    workers.clear();

    EXPECT_EQ(uses_other_err.load(), 0);
    EXPECT_EQ(uses_ok.load(), 5);
    EXPECT_EQ(uses_exceeded.load(), kThreads * kUseAttemptsPerThread - 5);
    EXPECT_EQ(admin_store.validate_ticket("lin_tkt_5", "rods", "127.0.0.1").code(),
              CAT_TICKET_USES_EXCEEDED);

    // 4 independent CatalogStore clients hammer update_ticket_write_bytes(200)
    // with write_byte_limit = 1000 -> MUST admit EXACTLY 5 updates (1000 bytes, 0 overrun)!
    std::atomic<int> ready_bytes{0};
    std::atomic<bool> go_bytes{false};
    std::atomic<int> bytes_ok{0};
    std::atomic<int> bytes_exceeded{0};
    std::atomic<int> bytes_other_err{0};

    for (int t = 0; t < kThreads; ++t) {
        workers.emplace_back([&]() {
            CatalogStore worker(cfg);
            if (!worker.connect().ok()) {
                bytes_other_err.fetch_add(1, std::memory_order_relaxed);
                ready_bytes.fetch_add(1, std::memory_order_release);
                return;
            }
            ready_bytes.fetch_add(1, std::memory_order_release);
            while (!go_bytes.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            for (int i = 0; i < kByteAttemptsPerThread; ++i) {
                auto err = worker.update_ticket_write_bytes("lin_tkt_5", data_sid, 200);
                if (err.ok()) {
                    bytes_ok.fetch_add(1, std::memory_order_relaxed);
                } else if (err.code() == CAT_TICKET_WRITE_BYTES_EXCEEDED) {
                    bytes_exceeded.fetch_add(1, std::memory_order_relaxed);
                } else {
                    bytes_other_err.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }
    while (ready_bytes.load(std::memory_order_acquire) < kThreads) {
        std::this_thread::yield();
    }
    go_bytes.store(true, std::memory_order_release);
    for (auto& th : workers) {
        th.join();
    }

    EXPECT_EQ(bytes_other_err.load(), 0);
    EXPECT_EQ(bytes_ok.load(), 5);
    EXPECT_EQ(bytes_exceeded.load(), kThreads * kByteAttemptsPerThread - 5);

    // Verify stored ticket node payload reflects exact final counters with 0 overrun
    const snowflake_id_t tkt_sid = admin_store.resolve_id_from_index(EntityType::Ticket, "str", "lin_tkt_5");
    ASSERT_NE(tkt_sid, snowflake_id_t{0});
    auto tkt_buf = admin_store.get_client()->get_node_payload(1, tkt_sid);
    ASSERT_TRUE(tkt_buf.has_value());
    EXPECT_EQ(tkt_buf->view().try_get_i64(0, "uc"_hk).value_or(-1), 5);
    EXPECT_EQ(tkt_buf->view().try_get_i64(0, "wbc"_hk).value_or(-1), 1000);

    // Deleting the ticket MUST clean up its atomic counter keys too
    ASSERT_TRUE(admin_store.delete_ticket("lin_tkt_5", "rods", true).ok());
    const std::string tkt_hex = format_hex64(tkt_sid);
    EXPECT_FALSE(admin_store.get_client()->get_raw_key(1, "tkt:uc:" + tkt_hex).has_value());
    EXPECT_FALSE(admin_store.get_client()->get_raw_key(1, "tkt:wfc:" + tkt_hex).has_value());
    EXPECT_FALSE(admin_store.get_client()->get_raw_key(1, "tkt:wbc:" + tkt_hex).has_value());

    std::printf("[morphekvg-specular] Live 4-thread ticket linearizability PASS: uses=%d/5 bytes=%d/1000\n",
                uses_ok.load(), bytes_ok.load() * 200);
}

// =============================================================================
// Pillar 5 — Migrated Ticket Counter Preservation, Concurrent Delete No-Resurrection,
//            and Same-Store Session Deduplication
// =============================================================================
TEST(CatalogSpecularTest, TicketMigrationPreservationAndConcurrentDeleteNoResurrection) {
    irods::morphekvg_test::MorphekvgServerProcess server;
    server.start(1);

    CatalogConfig cfg;
    cfg.endpoints = {server.endpoint()};
    cfg.local_cluster_id = 1;
    cfg.local_zone_name = "tempZone";
    cfg.admin_user = "rods";
    cfg.default_resource = "demoResc";
    cfg.default_resource_vault = "/vault/demoResc";

    CatalogStore store(cfg);
    ASSERT_TRUE(store.connect().ok());
    ASSERT_TRUE(store.initialize_catalog().ok());

    collection c;
    c.name = "/tempZone/home/rods/mig_dir";
    c.parent_name = "/tempZone/home/rods";
    c.owner_name = "rods";
    c.owner_zone = "tempZone";
    coll_id_t cid = 0;
    ASSERT_TRUE(store.register_collection(c, cid).ok());

    data_object dobj;
    dobj.coll_id = cid;
    dobj.coll_name = c.name;
    dobj.name = "mig.dat";
    dobj.full_path = c.name + "/mig.dat";
    dobj.owner_name = "rods";
    dobj.owner_zone = "tempZone";
    dobj.size = 1024;
    data_id_t did = 0;
    ASSERT_TRUE(store.register_data_object(dobj, did).ok());

    snowflake_id_t data_sid = 0;
    EntityType et = EntityType::Collection;
    ASSERT_TRUE(store.resolve_path(dobj.full_path, data_sid, et).ok());
    const snowflake_id_t user_sid = store.resolve_user("rods", "tempZone");
    ASSERT_NE(user_sid, snowflake_id_t{0});

    // 1. Migrated ticket with non-zero payload uc=3, wbc=600 and MISSING tkt:* raw keys
    ASSERT_TRUE(store.create_ticket(0, "mig_tkt", "write",
                                    data_sid, EntityType::DataObject,
                                    user_sid, "rods")
                    .ok());
    ASSERT_TRUE(store.modify_ticket("mig_tkt", "uses", "5", "", "rods", true).ok());
    ASSERT_TRUE(store.modify_ticket("mig_tkt", "write-file", "0", "", "rods", true).ok());
    ASSERT_TRUE(store.modify_ticket("mig_tkt", "write-byte", "1000", "", "rods", true).ok());

    const snowflake_id_t mig_sid = store.resolve_id_from_index(EntityType::Ticket, "str", "mig_tkt");
    ASSERT_NE(mig_sid, snowflake_id_t{0});
    const std::string mig_hex = format_hex64(mig_sid);

    // Simulate pre-upgrade state: non-zero payload counters, no tkt:* raw counter keys
    {
        auto buf = store.get_client()->get_node_payload(1, mig_sid);
        ASSERT_TRUE(buf.has_value());
        buf->set_i64(0, "uc"_hk, 3);
        buf->set_i64(0, "wbc"_hk, 600);

        morphekvg::MutationBatch patch;
        patch.put_node(mig_sid, *buf);
        patch.del_raw("tkt:uc:" + mig_hex);
        patch.del_raw("tkt:wfc:" + mig_hex);
        patch.del_raw("tkt:wbc:" + mig_hex);
        ASSERT_TRUE(store.get_client()->execute_batch(1, patch));
    }

    // First 2 uses advance 3 -> 4 -> 5; 3rd MUST be rejected (NOT reset to 0!)
    ASSERT_TRUE(store.increment_ticket_uses("mig_tkt", 0).ok());
    ASSERT_TRUE(store.increment_ticket_uses("mig_tkt", 0).ok());
    EXPECT_EQ(store.increment_ticket_uses("mig_tkt", 0).code(), CAT_TICKET_USES_EXCEEDED);

    // Write bytes: 600 + 300 = 900 ok; 900 + 200 rejected; 900 + 100 = 1000 ok; +1 rejected
    ASSERT_TRUE(store.update_ticket_write_bytes("mig_tkt", data_sid, 300).ok());
    EXPECT_EQ(store.update_ticket_write_bytes("mig_tkt", data_sid, 200).code(),
              CAT_TICKET_WRITE_BYTES_EXCEEDED);
    ASSERT_TRUE(store.update_ticket_write_bytes("mig_tkt", data_sid, 100).ok());
    EXPECT_EQ(store.update_ticket_write_bytes("mig_tkt", data_sid, 1).code(),
              CAT_TICKET_WRITE_BYTES_EXCEEDED);

    {
        auto buf = store.get_client()->get_node_payload(1, mig_sid);
        ASSERT_TRUE(buf.has_value());
        EXPECT_EQ(buf->view().try_get_i64(0, "uc"_hk).value_or(-1), 5);
        EXPECT_EQ(buf->view().try_get_i64(0, "wbc"_hk).value_or(-1), 1000);
    }

    // 2. Concurrent delete MUST NEVER resurrect a deleted ticket or leak tkt:* keys
    ASSERT_TRUE(store.create_ticket(0, "del_race_tkt", "write",
                                    data_sid, EntityType::DataObject,
                                    user_sid, "rods")
                    .ok());
    ASSERT_TRUE(store.modify_ticket("del_race_tkt", "uses", "100", "", "rods", true).ok());
    ASSERT_TRUE(store.modify_ticket("del_race_tkt", "write-byte", "100000", "", "rods", true).ok());
    const snowflake_id_t del_sid =
        store.resolve_id_from_index(EntityType::Ticket, "str", "del_race_tkt");
    ASSERT_NE(del_sid, snowflake_id_t{0});
    const std::string del_hex = format_hex64(del_sid);

    std::atomic<int> ready{0};
    std::atomic<bool> go{false};
    std::atomic<int> unexpected_err{0};
    std::vector<std::thread> threads;

    for (int t = 0; t < 3; ++t) {
        threads.emplace_back([&, t]() {
            CatalogStore w(cfg);
            if (!w.connect().ok()) {
                unexpected_err.fetch_add(1);
                ready.fetch_add(1);
                return;
            }
            ready.fetch_add(1);
            while (!go.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            for (int i = 0; i < 20; ++i) {
                auto e = (t % 2 == 0)
                             ? w.increment_ticket_uses("del_race_tkt", 0)
                             : w.update_ticket_write_bytes("del_race_tkt", data_sid, 10);
                if (!e.ok() && e.code() != CAT_TICKET_INVALID &&
                    e.code() != CAT_TICKET_USES_EXCEEDED &&
                    e.code() != CAT_TICKET_WRITE_BYTES_EXCEEDED) {
                    unexpected_err.fetch_add(1);
                }
            }
        });
    }
    threads.emplace_back([&]() {
        CatalogStore deleter(cfg);
        if (!deleter.connect().ok()) {
            unexpected_err.fetch_add(1);
            ready.fetch_add(1);
            return;
        }
        ready.fetch_add(1);
        while (!go.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        std::this_thread::yield();
        auto derr = deleter.delete_ticket("del_race_tkt", "rods", true);
        if (!derr.ok()) {
            unexpected_err.fetch_add(1);
        }
    });

    while (ready.load(std::memory_order_acquire) < 4) {
        std::this_thread::yield();
    }
    go.store(true, std::memory_order_release);
    for (auto& th : threads) {
        th.join();
    }

    EXPECT_EQ(unexpected_err.load(), 0);
    EXPECT_EQ(store.resolve_id_from_index(EntityType::Ticket, "str", "del_race_tkt"),
              snowflake_id_t{0});
    EXPECT_FALSE(store.get_client()->get_node_payload(1, del_sid).has_value());
    EXPECT_FALSE(store.get_client()->get_raw_key(1, "tkt:uc:" + del_hex).has_value());
    EXPECT_FALSE(store.get_client()->get_raw_key(1, "tkt:wfc:" + del_hex).has_value());
    EXPECT_FALSE(store.get_client()->get_raw_key(1, "tkt:wbc:" + del_hex).has_value());

    // 2b. Concurrent delete on a MIGRATED ticket (missing tkt:* raw keys) across multiple rounds
    //     MUST NEVER resurrect the ticket node OR leave orphaned tkt:* keys behind!
    for (int round = 0; round < 5; ++round) {
        const std::string tkt_name = "del_mig_race_tkt_" + std::to_string(round);
        ASSERT_TRUE(store.create_ticket(0, tkt_name, "write",
                                        data_sid, EntityType::DataObject,
                                        user_sid, "rods")
                        .ok());
        ASSERT_TRUE(store.modify_ticket(tkt_name, "uses", "100", "", "rods", true).ok());
        ASSERT_TRUE(store.modify_ticket(tkt_name, "write-file", "100", "", "rods", true).ok());
        ASSERT_TRUE(store.modify_ticket(tkt_name, "write-byte", "100000", "", "rods", true).ok());
        const snowflake_id_t dm_sid =
            store.resolve_id_from_index(EntityType::Ticket, "str", tkt_name);
        ASSERT_NE(dm_sid, snowflake_id_t{0});
        const std::string dm_hex = format_hex64(dm_sid);

        // Strip tkt:* raw keys to simulate a pre-upgrade migrated ticket
        {
            auto buf = store.get_client()->get_node_payload(1, dm_sid);
            ASSERT_TRUE(buf.has_value());
            buf->set_i64(0, "uc"_hk, 2);
            buf->set_i64(0, "wbc"_hk, 100);
            morphekvg::MutationBatch strip;
            strip.put_node(dm_sid, *buf);
            strip.del_raw("tkt:uc:" + dm_hex);
            strip.del_raw("tkt:wfc:" + dm_hex);
            strip.del_raw("tkt:wbc:" + dm_hex);
            ASSERT_TRUE(store.get_client()->execute_batch(1, strip));
        }

        std::atomic<int> dm_ready{0};
        std::atomic<bool> dm_go{false};
        std::atomic<int> dm_unexpected{0};
        std::vector<std::thread> dm_threads;
        for (int t = 0; t < 3; ++t) {
            dm_threads.emplace_back([&, t]() {
                CatalogStore w(cfg);
                if (!w.connect().ok()) {
                    dm_unexpected.fetch_add(1);
                    dm_ready.fetch_add(1);
                    return;
                }
                dm_ready.fetch_add(1);
                while (!dm_go.load(std::memory_order_acquire)) {
                    std::this_thread::yield();
                }
                for (int i = 0; i < 15; ++i) {
                    irods::error e = SUCCESS();
                    if (t == 0) {
                        e = w.increment_ticket_uses(tkt_name, did + static_cast<uint64_t>(i));
                    } else if (t == 1) {
                        e = w.update_ticket_write_bytes(tkt_name, data_sid, 10);
                    } else {
                        e = w.modify_ticket(tkt_name, "add", "host",
                                            "10.1." + std::to_string(round) + "." + std::to_string(i),
                                            "rods", true);
                    }
                    if (!e.ok() && e.code() != CAT_TICKET_INVALID &&
                        e.code() != CAT_TICKET_USES_EXCEEDED &&
                        e.code() != CAT_TICKET_WRITE_USES_EXCEEDED &&
                        e.code() != CAT_TICKET_WRITE_BYTES_EXCEEDED) {
                        dm_unexpected.fetch_add(1);
                    }
                }
            });
        }
        dm_threads.emplace_back([&]() {
            CatalogStore deleter(cfg);
            if (!deleter.connect().ok()) {
                dm_unexpected.fetch_add(1);
                dm_ready.fetch_add(1);
                return;
            }
            dm_ready.fetch_add(1);
            while (!dm_go.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            std::this_thread::yield();
            auto derr = deleter.delete_ticket(tkt_name, "rods", true);
            if (!derr.ok()) {
                dm_unexpected.fetch_add(1);
            }
        });

        while (dm_ready.load(std::memory_order_acquire) < 4) {
            std::this_thread::yield();
        }
        dm_go.store(true, std::memory_order_release);
        for (auto& th : dm_threads) {
            th.join();
        }

        EXPECT_EQ(dm_unexpected.load(), 0) << "round=" << round;
        EXPECT_EQ(store.resolve_id_from_index(EntityType::Ticket, "str", tkt_name),
                  snowflake_id_t{0}) << "round=" << round;
        EXPECT_FALSE(store.get_client()->get_node_payload(1, dm_sid).has_value())
            << "Migrated ticket node resurrected on round=" << round;
        EXPECT_FALSE(store.get_client()->get_raw_key(1, "tkt:uc:" + dm_hex).has_value())
            << "Orphaned tkt:uc key left behind on round=" << round;
        EXPECT_FALSE(store.get_client()->get_raw_key(1, "tkt:wfc:" + dm_hex).has_value())
            << "Orphaned tkt:wfc key left behind on round=" << round;
        EXPECT_FALSE(store.get_client()->get_raw_key(1, "tkt:wbc:" + dm_hex).has_value())
            << "Orphaned tkt:wbc key left behind on round=" << round;
    }

    // 3. Same-store concurrent writes to identical (sid, data_id) MUST NOT double-count wfc
    ASSERT_TRUE(store.create_ticket(0, "sess_dedup_tkt", "write",
                                    data_sid, EntityType::DataObject,
                                    user_sid, "rods")
                    .ok());
    ASSERT_TRUE(store.modify_ticket("sess_dedup_tkt", "uses", "20", "", "rods", true).ok());
    ASSERT_TRUE(store.modify_ticket("sess_dedup_tkt", "write-file", "1", "", "rods", true).ok());
    const snowflake_id_t sess_sid =
        store.resolve_id_from_index(EntityType::Ticket, "str", "sess_dedup_tkt");
    ASSERT_NE(sess_sid, snowflake_id_t{0});

    std::atomic<int> sess_ready{0};
    std::atomic<bool> sess_go{false};
    std::atomic<int> sess_ok{0};
    std::vector<std::thread> sess_threads;
    for (int t = 0; t < 4; ++t) {
        sess_threads.emplace_back([&]() {
            sess_ready.fetch_add(1);
            while (!sess_go.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            if (store.increment_ticket_uses("sess_dedup_tkt", did).ok()) {
                sess_ok.fetch_add(1);
            }
        });
    }
    while (sess_ready.load(std::memory_order_acquire) < 4) {
        std::this_thread::yield();
    }
    sess_go.store(true, std::memory_order_release);
    for (auto& th : sess_threads) {
        th.join();
    }
    EXPECT_EQ(sess_ok.load(), 4);
    {
        auto buf = store.get_client()->get_node_payload(1, sess_sid);
        ASSERT_TRUE(buf.has_value());
        EXPECT_EQ(buf->view().try_get_i64(0, "uc"_hk).value_or(-1), 4);
        EXPECT_EQ(buf->view().try_get_i64(0, "wfc"_hk).value_or(-1), 1);
    }

    // 3b. Exhausted write-file limit MUST fail before touching uc (no transient uc pressure)
    EXPECT_EQ(store.increment_ticket_uses("sess_dedup_tkt", did + 1).code(),
              CAT_TICKET_WRITE_USES_EXCEEDED);
    {
        auto buf = store.get_client()->get_node_payload(1, sess_sid);
        ASSERT_TRUE(buf.has_value());
        EXPECT_EQ(buf->view().try_get_i64(0, "uc"_hk).value_or(-1), 4);
        EXPECT_EQ(buf->view().try_get_i64(0, "wfc"_hk).value_or(-1), 1);
    }

    // 4. Multi-client concurrent increment_ticket_uses + update_ticket_write_bytes + modify_ticket
    //    across 4 separate CatalogStore instances: ZERO lost updates, monotonic payload counts,
    //    and fresh GenQuery2 visibility (verifying server-side node cache invalidation on CasRaw).
    ASSERT_TRUE(store.create_ticket(0, "mix_race_tkt", "write",
                                    data_sid, EntityType::DataObject,
                                    user_sid, "rods")
                    .ok());
    ASSERT_TRUE(store.modify_ticket("mix_race_tkt", "uses", "100", "", "rods", true).ok());
    ASSERT_TRUE(store.modify_ticket("mix_race_tkt", "write-file", "100", "", "rods", true).ok());
    ASSERT_TRUE(store.modify_ticket("mix_race_tkt", "write-byte", "100000", "", "rods", true).ok());
    const snowflake_id_t mix_sid =
        store.resolve_id_from_index(EntityType::Ticket, "str", "mix_race_tkt");
    ASSERT_NE(mix_sid, snowflake_id_t{0});

    // Prime server-side Engine node cache via GenQuery2 BEFORE concurrent CasRaw mutations
    namespace b = irods::experimental::genquery2::builder;
    const auto mix_sel_ast =
        b::select({"TICKET_USES_COUNT", "TICKET_WRITE_BYTE_COUNT"})
            .where(b::col("TICKET_STRING") == "mix_race_tkt")
            .build_dendron();
    {
        ResultSet rs;
        ASSERT_TRUE(store.execute_dendron_query_to_resultset(mix_sel_ast, rs).ok());
        ASSERT_EQ(rs.row_count(), size_t{1});
        EXPECT_EQ(rs.get_field(0, 0), "0");
        EXPECT_EQ(rs.get_field(0, 1), "0");
    }

    std::atomic<int> mix_ready{0};
    std::atomic<bool> mix_go{false};
    std::atomic<int> mix_errors{0};
    std::vector<std::thread> mix_threads;

    // Client 0: 25 uses increments
    mix_threads.emplace_back([&]() {
        CatalogStore w(cfg);
        if (!w.connect().ok()) {
            mix_errors.fetch_add(1);
            mix_ready.fetch_add(1);
            return;
        }
        mix_ready.fetch_add(1);
        while (!mix_go.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        for (int i = 0; i < 25; ++i) {
            if (!w.increment_ticket_uses("mix_race_tkt", 0).ok()) {
                mix_errors.fetch_add(1);
            }
        }
    });
    // Client 1: 25 write-byte updates of 10 bytes each (total 250)
    mix_threads.emplace_back([&]() {
        CatalogStore w(cfg);
        if (!w.connect().ok()) {
            mix_errors.fetch_add(1);
            mix_ready.fetch_add(1);
            return;
        }
        mix_ready.fetch_add(1);
        while (!mix_go.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        for (int i = 0; i < 25; ++i) {
            if (!w.update_ticket_write_bytes("mix_race_tkt", data_sid, 10).ok()) {
                mix_errors.fetch_add(1);
            }
        }
    });
    // Client 2: 10 distinct host restriction additions via modify_ticket
    mix_threads.emplace_back([&]() {
        CatalogStore w(cfg);
        if (!w.connect().ok()) {
            mix_errors.fetch_add(1);
            mix_ready.fetch_add(1);
            return;
        }
        mix_ready.fetch_add(1);
        while (!mix_go.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        for (int i = 1; i <= 10; ++i) {
            if (!w.modify_ticket("mix_race_tkt", "add", "host",
                                 "10.0.1." + std::to_string(i), "rods", true)
                     .ok()) {
                mix_errors.fetch_add(1);
            }
        }
    });
    // Client 3: 10 distinct user restriction additions via modify_ticket
    mix_threads.emplace_back([&]() {
        CatalogStore w(cfg);
        if (!w.connect().ok()) {
            mix_errors.fetch_add(1);
            mix_ready.fetch_add(1);
            return;
        }
        mix_ready.fetch_add(1);
        while (!mix_go.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        for (int i = 1; i <= 10; ++i) {
            if (!w.modify_ticket("mix_race_tkt", "add", "user",
                                 "user_" + std::to_string(i), "rods", true)
                     .ok()) {
                mix_errors.fetch_add(1);
            }
        }
    });

    while (mix_ready.load(std::memory_order_acquire) < 4) {
        std::this_thread::yield();
    }
    mix_go.store(true, std::memory_order_release);
    for (auto& th : mix_threads) {
        th.join();
    }

    EXPECT_EQ(mix_errors.load(), 0);
    {
        auto buf = store.get_client()->get_node_payload(1, mix_sid);
        ASSERT_TRUE(buf.has_value());
        EXPECT_EQ(buf->view().try_get_i64(0, "uc"_hk).value_or(-1), 25);
        EXPECT_EQ(buf->view().try_get_i64(0, "wbc"_hk).value_or(-1), 250);
    }
    {
        std::vector<std::pair<std::string, std::string>> hosts;
        ASSERT_TRUE(store.get_ticket_restrictions("mix_race_tkt", "host", hosts).ok());
        std::set<std::string> host_set;
        for (const auto& [_, h] : hosts) {
            host_set.insert(h);
        }
        EXPECT_EQ(host_set.size(), size_t{10});
        for (int i = 1; i <= 10; ++i) {
            EXPECT_EQ(host_set.count("10.0.1." + std::to_string(i)), size_t{1});
        }

        std::vector<std::pair<std::string, std::string>> users;
        ASSERT_TRUE(store.get_ticket_restrictions("mix_race_tkt", "user", users).ok());
        std::set<std::string> user_set;
        for (const auto& [_, u] : users) {
            user_set.insert(u);
        }
        EXPECT_EQ(user_set.size(), size_t{10});
        for (int i = 1; i <= 10; ++i) {
            EXPECT_EQ(user_set.count("user_" + std::to_string(i)), size_t{1});
        }
    }
    // Verify GenQuery2 observes the exact CAS-updated counters (zero stale server node cache!)
    {
        CatalogStore::reset_caches();
        ResultSet rs;
        ASSERT_TRUE(store.execute_dendron_query_to_resultset(mix_sel_ast, rs).ok());
        ASSERT_EQ(rs.row_count(), size_t{1});
        EXPECT_EQ(rs.get_field(0, 0), "25");
        EXPECT_EQ(rs.get_field(0, 1), "250");
    }
}

} // namespace
} // namespace irods::morphekvg_catalog
