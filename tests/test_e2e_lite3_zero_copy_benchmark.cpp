#include "plugin_test_helpers.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <string>

namespace {

using namespace irods::morphekvg_catalog;
using namespace irods::morphekvg_test;
namespace gq2 = irods::experimental::genquery2;

class E2eZeroCopyBenchmarkTest : public MorphekvgPluginTestBase {};

TEST_F(E2eZeroCopyBenchmarkTest, DendronAstBufferVsGenQuery2JsonParityAndThroughput) {
    ASSERT_TRUE(register_collection("/tempZone/home/rods/bench").ok());

    constexpr int kNumObjects = 300;
    for (int i = 0; i < kNumObjects; ++i) {
        const std::string path =
            "/tempZone/home/rods/bench/file_" + std::to_string(1000 + i) + ".dat";
        ASSERT_TRUE(register_data_object(path, 1024 * (i + 1)).ok());
    }

    const std::string q = "SELECT DATA_NAME, DATA_SIZE, COLL_NAME ORDER BY DATA_NAME ASC";
    gq2::driver drv;
    ASSERT_EQ(drv.parse(q), 0);
    const gq2::statement stmt{drv.select};
    const auto ast_res = gq2::to_dendron_ast(stmt);
    ASSERT_TRUE(ast_res.ok());

    gq2::options opts{};
    opts.admin_mode = true;
    opts.user_name = "rods";
    opts.user_zone = "tempZone";

    // Warmup & exact output parity check between zero-copy morphe::Buffer and JSON string path
    morphe::Buffer warmup_buf;
    const dendron::AstModule* ast_ptr = &ast_res.value();
    const gq2::statement* stmt_ptr = &stmt;
    const gq2::options* opts_ptr = &opts;
    ASSERT_TRUE(call_op(irods::DATABASE_OP_EXECUTE_DENDRON_AST, ast_ptr, opts_ptr, &warmup_buf).ok());

    ResultSet ast_rs;
    ast_rs.bind_buffer(std::move(warmup_buf));
    ASSERT_EQ(ast_rs.row_count(), static_cast<size_t>(kNumObjects));

    nlohmann::json json_rows;
    ASSERT_TRUE(exec_gq2_json(q, opts, json_rows).ok());
    ASSERT_EQ(json_rows.size(), static_cast<size_t>(kNumObjects));
    for (int i = 0; i < kNumObjects; ++i) {
        EXPECT_EQ(ast_rs.get_field(static_cast<size_t>(i), 0), json_rows[i][0].get<std::string>());
        EXPECT_EQ(ast_rs.get_field(static_cast<size_t>(i), 1), json_rows[i][1].get<std::string>());
        EXPECT_EQ(ast_rs.get_field(static_cast<size_t>(i), 2), json_rows[i][2].get<std::string>());
    }

    // Interleaved rounds eliminate CPU scheduling skew under parallel ctest
    constexpr int kRounds = 20;
    constexpr int kBatchIters = 10;
    double ast_ms = 0.0;
    double json_ms = 0.0;
    size_t zero_copy_cells = 0;
    size_t json_cells = 0;

    for (int round = 0; round < kRounds; ++round) {
        const auto t0 = std::chrono::steady_clock::now();
        for (int it = 0; it < kBatchIters; ++it) {
            morphe::Buffer out_buf;
            ASSERT_TRUE(
                call_op(irods::DATABASE_OP_EXECUTE_DENDRON_AST, ast_ptr, opts_ptr, &out_buf).ok());
            ResultSet rs;
            rs.bind_buffer(std::move(out_buf));
            for (size_t r = 0; r < rs.row_count(); ++r) {
                zero_copy_cells += (rs.get_field(r, 0).size() > 0 ? 1u : 0u);
                zero_copy_cells += (rs.get_field(r, 1).size() > 0 ? 1u : 0u);
                zero_copy_cells += (rs.get_field(r, 2).size() > 0 ? 1u : 0u);
            }
        }
        const auto t1 = std::chrono::steady_clock::now();
        ast_ms += std::chrono::duration<double, std::milli>(t1 - t0).count();

        const auto t2 = std::chrono::steady_clock::now();
        for (int it = 0; it < kBatchIters; ++it) {
            char* raw = nullptr;
            ASSERT_TRUE(
                call_op(irods::DATABASE_OP_EXECUTE_GENQUERY2, stmt_ptr, opts_ptr, &raw).ok());
            ASSERT_NE(raw, nullptr);
            const auto parsed = nlohmann::json::parse(raw);
            std::free(raw);
            for (const auto& row : parsed) {
                json_cells += (row[0].get_ref<const std::string&>().size() > 0 ? 1u : 0u);
                json_cells += (row[1].get_ref<const std::string&>().size() > 0 ? 1u : 0u);
                json_cells += (row[2].get_ref<const std::string&>().size() > 0 ? 1u : 0u);
            }
        }
        const auto t3 = std::chrono::steady_clock::now();
        json_ms += std::chrono::duration<double, std::milli>(t3 - t2).count();
    }

    const size_t expected_cells =
        static_cast<size_t>(kRounds) * static_cast<size_t>(kBatchIters) * static_cast<size_t>(kNumObjects) * 3u;
    EXPECT_EQ(zero_copy_cells, expected_cells);
    EXPECT_EQ(json_cells, expected_cells);

    const double speedup = json_ms / std::max(ast_ms, 0.001);
    std::cout << "[BENCH] 200x300-row query: Dendron AST zero-copy=" << ast_ms
              << "ms vs GenQuery2 JSON=" << json_ms
              << "ms (speedup=" << speedup << "x)\n";

    EXPECT_LT(ast_ms, json_ms)
        << "Zero-copy Dendron AST path must be faster than JSON serialize+parse path (ast_ms="
        << ast_ms << ", json_ms=" << json_ms << ")";
}

} // namespace
