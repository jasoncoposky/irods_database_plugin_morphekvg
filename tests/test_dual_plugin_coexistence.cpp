#include "morphekvg_test_fixture.hpp"

#include "irods/genquery2_builder.hpp"
#include "irods/genquery2_dendron_dialect.hpp"
#include "irods/irods_database_constants.hpp"
#include "irods/irods_database_plugin.hpp"
#include "irods/irods_re_plugin.hpp"
#include "irods/morphekvg/catalog_models.hpp"
#include "irods/objInfo.h"
#include "irods/private/genquery2_sql.hpp"
#include "irods/rodsErrorTable.h"

#include <dendron/ast.hpp>
#include <gtest/gtest.h>
#include <morphe/morphe.hpp>
#include <nlohmann/json.hpp>

#include <dlfcn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#ifndef MORPHEKVG_VERIFY_CLI_BIN
#define MORPHEKVG_VERIFY_CLI_BIN "./irods-morphekvg-verify"
#endif

#ifndef IRODS_REP_PLUGIN_SO_DEFAULT
#define IRODS_REP_PLUGIN_SO_DEFAULT ""
#endif

#ifndef IRODS_REP_VERIFY_CLI_DEFAULT
#define IRODS_REP_VERIFY_CLI_DEFAULT ""
#endif

#ifndef IRODS_REP_HIPAA_POLICY_DEFAULT
#define IRODS_REP_HIPAA_POLICY_DEFAULT ""
#endif

namespace {

using irods::morphekvg_catalog::ResultSet;
using irods::morphekvg_test::MorphekvgServerProcess;
namespace gq2 = irods::experimental::genquery2;
namespace b = irods::experimental::genquery2::builder;

using db_factory_t = irods::database* (*)(const std::string&, const std::string&);
using rep_plugin_t = irods::pluggable_rule_engine<irods::default_re_ctx>;
using rep_factory_t = rep_plugin_t* (*)(const std::string&, const std::string&);

std::string resolve_path(const char* env_var, const char* compile_default) {
    if (const char* env_val = std::getenv(env_var); env_val != nullptr && env_val[0] != '\0') {
        return env_val;
    }
    if (compile_default != nullptr && compile_default[0] != '\0') {
        return compile_default;
    }
    return {};
}

struct ScopedEndpointsEnv {
    bool had_prev = false;
    std::string prev_val;

    explicit ScopedEndpointsEnv(const std::string& endpoint) {
        if (const char* prev = std::getenv("IRODS_MORPHEKVG_ENDPOINTS"); prev != nullptr) {
            had_prev = true;
            prev_val = prev;
        }
        (void)::setenv("IRODS_MORPHEKVG_ENDPOINTS", endpoint.c_str(), 1);
    }

    ~ScopedEndpointsEnv() {
        if (had_prev) {
            (void)::setenv("IRODS_MORPHEKVG_ENDPOINTS", prev_val.c_str(), 1);
        } else {
            (void)::unsetenv("IRODS_MORPHEKVG_ENDPOINTS");
        }
    }

    ScopedEndpointsEnv(const ScopedEndpointsEnv&) = delete;
    ScopedEndpointsEnv& operator=(const ScopedEndpointsEnv&) = delete;
};

struct CmdResult {
    int exit_code = -1;
    std::string output;
};

CmdResult run_exec_argv(const std::string& bin_path, const std::vector<std::string>& args) {
    CmdResult res;
    int pipefd[2]{-1, -1};
    if (::pipe(pipefd) != 0) {
        return res;
    }
    const pid_t pid = ::fork();
    if (pid < 0) {
        ::close(pipefd[0]);
        ::close(pipefd[1]);
        return res;
    }
    if (pid == 0) {
        ::close(pipefd[0]);
        ::dup2(pipefd[1], STDOUT_FILENO);
        ::dup2(pipefd[1], STDERR_FILENO);
        ::close(pipefd[1]);

        std::string bin_copy = bin_path;
        std::vector<std::string> arg_copies = args;
        std::vector<char*> argv;
        argv.reserve(arg_copies.size() + 2);
        argv.push_back(bin_copy.data());
        for (auto& a : arg_copies) {
            argv.push_back(a.data());
        }
        argv.push_back(nullptr);
        ::execv(bin_copy.c_str(), argv.data());
        ::_exit(127);
    }
    ::close(pipefd[1]);
    char buf[4096];
    while (true) {
        const ssize_t n = ::read(pipefd[0], buf, sizeof(buf));
        if (n > 0) {
            res.output.append(buf, static_cast<size_t>(n));
        } else {
            break;
        }
    }
    ::close(pipefd[0]);
    int status = 0;
    if (::waitpid(pid, &status, 0) == pid && WIFEXITED(status)) {
        res.exit_code = WEXITSTATUS(status);
    }
    return res;
}

void exercise_both_plugins_simultaneously(bool db_first, const std::string& rep_so_path) {
    MorphekvgServerProcess server;
    server.start(1);
    ScopedEndpointsEnv env_guard(server.endpoint());

    void* db_handle = nullptr;
    void* rep_handle = nullptr;
    irods::database* db_plug = nullptr;
    rep_plugin_t* rep_plug = nullptr;

    auto cleanup = [&]() {
        irods::default_re_ctx re_ctx{};
        if (rep_plug != nullptr) {
            (void)rep_plug->stop_operation(re_ctx);
            (void)rep_plug->teardown_operation(re_ctx);
            delete rep_plug;
            rep_plug = nullptr;
        }
        if (db_plug != nullptr) {
            (void)db_plug->stop_operation();
            delete db_plug;
            db_plug = nullptr;
        }
        if (db_first) {
            if (rep_handle != nullptr) {
                ::dlclose(rep_handle);
                rep_handle = nullptr;
            }
            if (db_handle != nullptr) {
                ::dlclose(db_handle);
                db_handle = nullptr;
            }
        } else {
            if (db_handle != nullptr) {
                ::dlclose(db_handle);
                db_handle = nullptr;
            }
            if (rep_handle != nullptr) {
                ::dlclose(rep_handle);
                rep_handle = nullptr;
            }
        }
    };

    struct CleanupGuard {
        decltype(cleanup)& fn;
        ~CleanupGuard() { fn(); }
    } guard{cleanup};

    // 1. dlopen BOTH plugins simultaneously with RTLD_NOW | RTLD_GLOBAL in requested order.
    if (db_first) {
        (void)::dlerror();
        db_handle = ::dlopen(MORPHEKVG_PLUGIN_SO, RTLD_NOW | RTLD_GLOBAL);
        const char* db_dlerr = ::dlerror();
        ASSERT_NE(db_handle, nullptr)
            << "dlopen(DB plugin) failed: " << (db_dlerr != nullptr ? db_dlerr : "unknown");

        (void)::dlerror();
        rep_handle = ::dlopen(rep_so_path.c_str(), RTLD_NOW | RTLD_GLOBAL);
        const char* rep_dlerr = ::dlerror();
        ASSERT_NE(rep_handle, nullptr)
            << "dlopen(REP plugin) failed: " << (rep_dlerr != nullptr ? rep_dlerr : "unknown");
    } else {
        (void)::dlerror();
        rep_handle = ::dlopen(rep_so_path.c_str(), RTLD_NOW | RTLD_GLOBAL);
        const char* rep_dlerr = ::dlerror();
        ASSERT_NE(rep_handle, nullptr)
            << "dlopen(REP plugin) failed: " << (rep_dlerr != nullptr ? rep_dlerr : "unknown");

        (void)::dlerror();
        db_handle = ::dlopen(MORPHEKVG_PLUGIN_SO, RTLD_NOW | RTLD_GLOBAL);
        const char* db_dlerr = ::dlerror();
        ASSERT_NE(db_handle, nullptr)
            << "dlopen(DB plugin) failed: " << (db_dlerr != nullptr ? db_dlerr : "unknown");
    }

    // 2. Verify clean symbol isolation: each handle resolves its own plugin_factory.
    (void)::dlerror();
    void* db_sym = ::dlsym(db_handle, "plugin_factory");
    const char* db_err = ::dlerror();
    ASSERT_TRUE(db_sym != nullptr && db_err == nullptr)
        << "dlsym(db_handle, plugin_factory) failed: " << (db_err ? db_err : "null");

    (void)::dlerror();
    void* rep_sym = ::dlsym(rep_handle, "plugin_factory");
    const char* rep_err = ::dlerror();
    ASSERT_TRUE(rep_sym != nullptr && rep_err == nullptr)
        << "dlsym(rep_handle, plugin_factory) failed: " << (rep_err ? rep_err : "null");

    ASSERT_NE(db_sym, rep_sym)
        << "Symbol collision: both plugin handles resolved to the same plugin_factory address";

    auto db_factory = reinterpret_cast<db_factory_t>(db_sym);
    auto rep_factory = reinterpret_cast<rep_factory_t>(rep_sym);

    db_plug = db_factory("morphekvg_coexist_inst", "morphekvg_coexist_ctx");
    ASSERT_NE(db_plug, nullptr);

    rep_plug = rep_factory("dendron_rep_coexist_inst", "");
    ASSERT_NE(rep_plug, nullptr);

    // 3. Exercise DB plugin live over real morphekvg_server while REP plugin is co-resident.
    ASSERT_TRUE(db_plug->start_operation().ok());

    irods::first_class_object_ptr fco;
    rsComm_t* null_comm = nullptr;
    ASSERT_TRUE(db_plug->call(null_comm, irods::DATABASE_OP_INITIALIZE_CATALOG, fco).ok());

    {
        collInfo_t ci{};
        std::strncpy(ci.collName, "/tempZone/home/rods/coexist", MAX_NAME_LEN - 1);
        std::strncpy(ci.collOwnerName, "rods", NAME_LEN - 1);
        std::strncpy(ci.collOwnerZone, "tempZone", NAME_LEN - 1);
        auto err = db_plug->call(null_comm, irods::DATABASE_OP_REG_COLL, fco, &ci);
        ASSERT_TRUE(err.ok()) << err.result();
    }

    {
        dataObjInfo_t info{};
        std::strncpy(info.objPath, "/tempZone/home/rods/coexist/patient_001.dcm", MAX_NAME_LEN - 1);
        std::strncpy(info.dataType, "generic", NAME_LEN - 1);
        std::strncpy(info.rescName, "demoResc", NAME_LEN - 1);
        std::strncpy(info.rescHier, "demoResc", MAX_NAME_LEN - 1);
        std::strncpy(info.filePath, "/vault/tempZone/home/rods/coexist/patient_001.dcm", MAX_NAME_LEN - 1);
        std::strncpy(info.dataOwnerName, "rods", NAME_LEN - 1);
        std::strncpy(info.dataOwnerZone, "tempZone", NAME_LEN - 1);
        info.dataSize = 4096;
        info.replNum = 0;
        info.replStatus = 1;
        auto err = db_plug->call(null_comm, irods::DATABASE_OP_REG_DATA_OBJ, fco, &info);
        ASSERT_TRUE(err.ok()) << err.result();
    }

    gq2::options admin_opts{};
    admin_opts.admin_mode = true;
    admin_opts.user_name = "rods";
    admin_opts.user_zone = "tempZone";

    // 3a. DATABASE_OP_EXECUTE_DENDRON_AST SELECT returning zero-copy morphe::Buffer
    {
        const auto sel = b::select({"DATA_NAME", "DATA_SIZE"})
                             .where(b::col("COLL_NAME") == "/tempZone/home/rods/coexist")
                             .build();
        const gq2::statement stmt{sel};
        const auto ast = gq2::to_dendron_ast(stmt);
        ASSERT_TRUE(ast.ok());

        morphe::Buffer out_buf;
        const dendron::AstModule* ast_ptr = &ast.value();
        const gq2::options* opts_ptr = &admin_opts;
        morphe::Buffer* buf_ptr = &out_buf;
        auto err = db_plug->call(null_comm,
                                 irods::DATABASE_OP_EXECUTE_DENDRON_AST,
                                 fco,
                                 ast_ptr,
                                 opts_ptr,
                                 buf_ptr);
        ASSERT_TRUE(err.ok()) << err.result();

        ResultSet rs;
        rs.bind_buffer(std::move(out_buf));
        ASSERT_EQ(rs.row_count(), 1u);
        EXPECT_EQ(rs.get_field(0, 0), "patient_001.dcm");
        EXPECT_EQ(rs.get_field(0, 1), "4096");
    }

    // 3b. DATABASE_OP_EXECUTE_DENDRON_AST Z3 UNSAT 0-RPC short-circuit returning empty zero-copy buffer
    {
        const auto unsat_sel =
            b::select({"DATA_NAME", "DATA_SIZE"})
                .where(b::col("DATA_SIZE") > "10000" && b::col("DATA_SIZE") < "100")
                .build();
        const gq2::statement stmt{unsat_sel};
        const auto ast = gq2::to_dendron_ast(stmt);
        ASSERT_TRUE(ast.ok());

        morphe::Buffer out_buf;
        const dendron::AstModule* ast_ptr = &ast.value();
        const gq2::options* opts_ptr = &admin_opts;
        morphe::Buffer* buf_ptr = &out_buf;
        auto err = db_plug->call(null_comm,
                                 irods::DATABASE_OP_EXECUTE_DENDRON_AST,
                                 fco,
                                 ast_ptr,
                                 opts_ptr,
                                 buf_ptr);
        ASSERT_TRUE(err.ok()) << err.result();

        ResultSet rs;
        rs.bind_buffer(std::move(out_buf));
        EXPECT_EQ(rs.row_count(), 0u);
    }

    // 4. Exercise REP plugin live while DB plugin is co-resident in the same process.
    {
        irods::default_re_ctx re_ctx{};
        ASSERT_TRUE(rep_plug->start_operation(re_ctx).ok());

        // Fail-closed behavior before setup(): governed PEPs MUST report exists=true
        // so exec_rule() denies unauthorized access rather than silently bypassing.
        bool governed_exists = false;
        auto re_err = rep_plug->rule_exists("pep_api_data_obj_open_pre", re_ctx, governed_exists);
        ASSERT_TRUE(re_err.ok()) << re_err.result();
        EXPECT_TRUE(governed_exists);

        bool governed_meta_exists = false;
        re_err = rep_plug->rule_exists("pep_api_mod_avu_metadata_pre", re_ctx, governed_meta_exists);
        ASSERT_TRUE(re_err.ok()) << re_err.result();
        EXPECT_TRUE(governed_meta_exists);

        // Non-governed PEPs MUST report exists=false.
        bool ungoverned_exists = true;
        re_err = rep_plug->rule_exists("pep_api_non_governed_noop_pre", re_ctx, ungoverned_exists);
        ASSERT_TRUE(re_err.ok()) << re_err.result();
        EXPECT_FALSE(ungoverned_exists);

        // list_rules() returns cleanly with zero crashes/exceptions/symbol corruption.
        std::vector<std::string> rules;
        re_err = rep_plug->list_rules(re_ctx, rules);
        ASSERT_TRUE(re_err.ok()) << re_err.result();
        EXPECT_TRUE(rules.empty());

        // exec_rule() before setup() fails closed with CAT_NO_ACCESS_PERMISSION.
        irods::rule_engine_plugin_manager<irods::default_re_ctx> dummy_plug_mgr{"rule_engines"};
        std::vector<irods::re_pack_inp<irods::default_re_ctx>> dummy_packs;
        irods::default_microservice_manager<irods::default_ms_ctx> dummy_ms_mgr{};
        irods::rule_engine_manager<irods::default_re_ctx, irods::default_ms_ctx> dummy_re_mgr{
            dummy_plug_mgr, dummy_packs, dummy_ms_mgr};
        irods::rule_engine_context_manager<irods::default_re_ctx,
                                           irods::default_ms_ctx,
                                           irods::DONT_AUDIT_RULE>
            dummy_ctx_mgr{dummy_re_mgr, nullptr};
        irods::callback cb{dummy_ctx_mgr};

        auto exec_err = rep_plug->exec_rule("pep_api_data_obj_open_pre", re_ctx, cb);
        EXPECT_FALSE(exec_err.ok());
        EXPECT_EQ(exec_err.code(), CAT_NO_ACCESS_PERMISSION);

        // exec_rule_text / exec_rule_expression cleanly report SYS_NOT_SUPPORTED.
        auto text_err = rep_plug->exec_rule_text(re_ctx, "", nullptr, "", cb);
        EXPECT_EQ(text_err.code(), SYS_NOT_SUPPORTED);

        auto expr_err = rep_plug->exec_rule_expression(re_ctx, "", nullptr, cb);
        EXPECT_EQ(expr_err.code(), SYS_NOT_SUPPORTED);
    }

    // 5. Re-query DB plugin after REP calls to verify zero shared-state / Z3 / Morphe corruption.
    {
        const auto sel = b::select({"DATA_NAME"})
                             .where(b::col("COLL_NAME") == "/tempZone/home/rods/coexist")
                             .build();
        const gq2::statement stmt{sel};
        const auto ast = gq2::to_dendron_ast(stmt);
        ASSERT_TRUE(ast.ok());

        morphe::Buffer out_buf;
        const dendron::AstModule* ast_ptr = &ast.value();
        const gq2::options* opts_ptr = &admin_opts;
        morphe::Buffer* buf_ptr = &out_buf;
        auto err = db_plug->call(null_comm,
                                 irods::DATABASE_OP_EXECUTE_DENDRON_AST,
                                 fco,
                                 ast_ptr,
                                 opts_ptr,
                                 buf_ptr);
        ASSERT_TRUE(err.ok()) << err.result();

        ResultSet rs;
        rs.bind_buffer(std::move(out_buf));
        ASSERT_EQ(rs.row_count(), 1u);
        EXPECT_EQ(rs.get_field(0, 0), "patient_001.dcm");
    }

    // 6. Explicit clean teardown (stop_operation, delete, dlclose) of BOTH plugins.
    cleanup();
    EXPECT_EQ(db_plug, nullptr);
    EXPECT_EQ(rep_plug, nullptr);
    EXPECT_EQ(db_handle, nullptr);
    EXPECT_EQ(rep_handle, nullptr);
}

TEST(DualPluginCoexistenceTest, SimultaneousLoadDbFirstAndRepFirstZeroConflicts) {
    const std::string rep_so_path =
        resolve_path("IRODS_REP_PLUGIN_SO", IRODS_REP_PLUGIN_SO_DEFAULT);
    if (rep_so_path.empty() || !std::filesystem::exists(rep_so_path)) {
        GTEST_SKIP() << "REP plugin .so not found (set IRODS_REP_PLUGIN_SO); checked '"
                     << rep_so_path << "'";
    }

    // Load Order A: DB plugin first, then REP plugin (both RTLD_NOW | RTLD_GLOBAL)
    ASSERT_NO_FATAL_FAILURE(exercise_both_plugins_simultaneously(/*db_first=*/true, rep_so_path));

    // Load Order B: REP plugin first, then DB plugin (both RTLD_NOW | RTLD_GLOBAL)
    ASSERT_NO_FATAL_FAILURE(exercise_both_plugins_simultaneously(/*db_first=*/false, rep_so_path));
}

TEST(DualPluginCoexistenceTest, StandaloneVerifyClisSideBySide) {
    const std::string rep_cli =
        resolve_path("IRODS_REP_VERIFY_CLI_BIN", IRODS_REP_VERIFY_CLI_DEFAULT);
    const std::string hipaa_policy =
        resolve_path("IRODS_REP_HIPAA_POLICY", IRODS_REP_HIPAA_POLICY_DEFAULT);
    if (rep_cli.empty() || !std::filesystem::exists(rep_cli) ||
        hipaa_policy.empty() || !std::filesystem::exists(hipaa_policy)) {
        GTEST_SKIP() << "REP verify CLI or HIPAA policy not found (rep_cli='" << rep_cli
                     << "', hipaa_policy='" << hipaa_policy << "')";
    }

    MorphekvgServerProcess server;
    server.start(1);

    // 1. irods-dendron-verify prove --profile hipaa
    {
        CmdResult res = run_exec_argv(rep_cli, {"prove", hipaa_policy, "--profile", "hipaa"});
        ASSERT_EQ(res.exit_code, 0) << res.output;
        const auto j = nlohmann::json::parse(res.output);
        EXPECT_TRUE(j.at("all_proven").get<bool>());
        EXPECT_EQ(j.at("status").get<std::string>(), "proven");
    }

    // 2. irods-morphekvg-verify check-unsat
    {
        CmdResult res = run_exec_argv(
            MORPHEKVG_VERIFY_CLI_BIN,
            {"check-unsat", "SELECT DATA_NAME WHERE DATA_SIZE > '1000' AND DATA_SIZE < '500'"});
        ASSERT_EQ(res.exit_code, 0) << res.output;
        const auto j = nlohmann::json::parse(res.output);
        EXPECT_TRUE(j.at("ok").get<bool>());
#ifdef MORPHEKVG_PLUGIN_ENABLE_Z3
        EXPECT_TRUE(j.at("z3_enabled").get<bool>());
        EXPECT_TRUE(j.at("is_unsat").get<bool>());
#endif
    }

    // 3. irods-morphekvg-verify health against live morphekvg_server
    {
        CmdResult res = run_exec_argv(
            MORPHEKVG_VERIFY_CLI_BIN, {"health", server.endpoint(), "1"});
        ASSERT_EQ(res.exit_code, 0) << res.output;
        const auto j = nlohmann::json::parse(res.output);
        EXPECT_TRUE(j.at("ok").get<bool>());
        EXPECT_EQ(j.at("endpoint").get<std::string>(), server.endpoint());
        EXPECT_EQ(j.at("cluster_id").get<int>(), 1);
    }
}

} // namespace
