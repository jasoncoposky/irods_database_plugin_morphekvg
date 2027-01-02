#include "morphekvg_test_fixture.hpp"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <sys/wait.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>

#ifndef MORPHEKVG_VERIFY_CLI_BIN
#define MORPHEKVG_VERIFY_CLI_BIN "./irods-morphekvg-verify"
#endif

namespace {

struct TempDirGuard {
    std::filesystem::path path;

    TempDirGuard() {
        std::string tmpl = "/tmp/morphekvg_cli_test_XXXXXX";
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
};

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

CmdResult run_cli(const std::string& args) {
    CmdResult res;
    const std::string cmd = shell_quote(MORPHEKVG_VERIFY_CLI_BIN) + " " + args + " 2>&1";
    std::FILE* pipe = ::popen(cmd.c_str(), "r");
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
    }
    return res;
}

TEST(CliVerifyTest, ValidateConfigValidAndInvalid) {
    TempDirGuard tmp;
    ASSERT_FALSE(tmp.path.empty());

    // 1. Valid server_config.json with morphekvg stanza & federated_zones
    const auto valid_path = tmp.path / "valid_server_config.json";
    {
        std::ofstream ofs(valid_path);
        ofs << R"JSON({
  "plugin_configuration": {
    "database": {
      "morphekvg": {
        "plugin_specific_configuration": {
          "endpoints": ["tcp://127.0.0.1:5555"],
          "cluster_id": 7,
          "timeout_ms": 5000,
          "federated_zones": [
            {"name": "remoteZone", "cluster_id": 8, "endpoint": "tcp://10.0.0.2:5555"}
          ]
        }
      }
    }
  }
})JSON";
    }
    CmdResult ok_res = run_cli("validate-config " + shell_quote(valid_path.string()));
    ASSERT_EQ(ok_res.exit_code, 0) << ok_res.output;
    auto ok_json = nlohmann::json::parse(ok_res.output);
    EXPECT_TRUE(ok_json.at("ok").get<bool>());
    EXPECT_EQ(ok_json.at("cluster_id").get<int>(), 7);
    EXPECT_EQ(ok_json.at("timeout_ms").get<int>(), 5000);
    EXPECT_EQ(ok_json.at("federated_zones").get<int>(), 1);
    ASSERT_EQ(ok_json.at("endpoints").size(), 1u);
    EXPECT_EQ(ok_json.at("endpoints")[0], "tcp://127.0.0.1:5555");

    // 2. Invalid config: cluster_id out of range + negative timeout + bad endpoint
    const auto bad_path = tmp.path / "bad_config.json";
    {
        std::ofstream ofs(bad_path);
        ofs << R"JSON({
  "plugin_configuration": {
    "database": {
      "morphekvg": {
        "endpoints": ["http://not-valid"],
        "cluster_id": 70000,
        "timeout_ms": 0
      }
    }
  }
})JSON";
    }
    CmdResult bad_res = run_cli("validate-config " + shell_quote(bad_path.string()));
    EXPECT_NE(bad_res.exit_code, 0);
    auto bad_json = nlohmann::json::parse(bad_res.output);
    EXPECT_FALSE(bad_json.at("ok").get<bool>());
    EXPECT_GE(bad_json.at("errors").size(), 3u);
}

TEST(CliVerifyTest, CompileQueryPrintsPlanJson) {
    const std::string sql =
        "SELECT DATA_NAME, RESC_NAME WHERE COLL_NAME = '/tempZone/home/rods' AND DATA_NAME = 'a.txt'";
    CmdResult res = run_cli("compile-query " + shell_quote(sql));
    ASSERT_EQ(res.exit_code, 0) << res.output;
    auto j = nlohmann::json::parse(res.output);
    EXPECT_TRUE(j.at("ok").get<bool>());
    EXPECT_EQ(j.at("root_entity").get<std::string>(), "DataObject");
    EXPECT_EQ(j.at("seed_kind").get<std::string>(), "ExactComposite");
    EXPECT_EQ(j.at("steps").get<int>(), 2); // DataObject -> Replica -> Resource
    EXPECT_FALSE(j.at("is_unsat").get<bool>());
    EXPECT_GT(j.at("predicate_bytes").get<size_t>(), 0u);
    EXPECT_GT(j.at("lens_bytes").get<size_t>(), 0u);
}

TEST(CliVerifyTest, CheckUnsatSatAndUnsat) {
    // 1. Satisfiable query
    {
        const std::string sat_sql = "SELECT DATA_NAME WHERE DATA_SIZE > '10' AND DATA_SIZE < '100'";
        CmdResult res = run_cli("check-unsat " + shell_quote(sat_sql));
        ASSERT_EQ(res.exit_code, 0) << res.output;
        auto j = nlohmann::json::parse(res.output);
        EXPECT_TRUE(j.at("ok").get<bool>());
        EXPECT_FALSE(j.at("is_unsat").get<bool>());
    }

    // 2. Contradictory (UNSAT) query
    {
        const std::string unsat_sql = "SELECT DATA_NAME WHERE DATA_SIZE > '100' AND DATA_SIZE < '10'";
        CmdResult res = run_cli("check-unsat " + shell_quote(unsat_sql));
        ASSERT_EQ(res.exit_code, 0) << res.output;
        auto j = nlohmann::json::parse(res.output);
        EXPECT_TRUE(j.at("ok").get<bool>());
#ifdef MORPHEKVG_PLUGIN_ENABLE_Z3
        EXPECT_TRUE(j.at("z3_enabled").get<bool>());
        EXPECT_TRUE(j.at("is_unsat").get<bool>());
#else
        EXPECT_FALSE(j.at("z3_enabled").get<bool>());
#endif
    }
}

TEST(CliVerifyTest, HealthProbeLiveAndUnreachable) {
    irods::morphekvg_test::MorphekvgServerProcess server;
    server.start(1);

    // 1. Live healthy server
    CmdResult ok_res = run_cli("health " + shell_quote(server.endpoint()) + " 1");
    ASSERT_EQ(ok_res.exit_code, 0) << ok_res.output;
    auto ok_json = nlohmann::json::parse(ok_res.output);
    EXPECT_TRUE(ok_json.at("ok").get<bool>());
    EXPECT_EQ(ok_json.at("endpoint").get<std::string>(), server.endpoint());
    EXPECT_EQ(ok_json.at("cluster_id").get<int>(), 1);

    // 2. Invalid endpoint fails cleanly
    CmdResult bad_res = run_cli("health invalid://endpoint 1");
    EXPECT_NE(bad_res.exit_code, 0);
    auto bad_json = nlohmann::json::parse(bad_res.output);
    EXPECT_FALSE(bad_json.at("ok").get<bool>());
}

} // namespace
