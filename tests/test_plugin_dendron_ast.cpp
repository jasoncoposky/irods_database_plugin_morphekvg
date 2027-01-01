#include "plugin_test_helpers.hpp"

#include <gtest/gtest.h>

#include <set>
#include <string>
#include <vector>

namespace {

using namespace irods::morphekvg_catalog;
using namespace irods::morphekvg_test;
namespace gq2 = irods::experimental::genquery2;
namespace b = irods::experimental::genquery2::builder;
namespace dml = irods::experimental::dml;

class PluginDendronAstTest : public MorphekvgPluginTestBase {};

TEST_F(PluginDendronAstTest, SelectInsertUpdateRemoveAndBatch) {
    ASSERT_TRUE(register_collection("/tempZone/home/rods/dendron").ok());

    gq2::options admin_opts{};
    admin_opts.admin_mode = true;
    admin_opts.user_name = "rods";
    admin_opts.user_zone = "tempZone";

    // 1. Direct Dendron INSERT
    {
        const gq2::statement ins_stmt{
            b::insert_into("R_TOKN_MAIN")
                .set("token_namespace", "dendron_ns")
                .set("token_name", "tok_alpha")
                .set("token_value", "v1")
                .build()};
        const auto ast = gq2::to_dendron_ast(ins_stmt);
        ASSERT_TRUE(ast.ok());

        morphe::Buffer out_buf;
        const dendron::AstModule* ast_ptr = &ast.value();
        const gq2::options* opts_ptr = &admin_opts;
        auto err = call_op(irods::DATABASE_OP_EXECUTE_DENDRON_AST, ast_ptr, opts_ptr, &out_buf);
        ASSERT_TRUE(err.ok()) << err.result();
    }

    // 2. Direct Dendron SELECT verifying INSERT
    {
        ResultSet rs;
        const auto sel = b::select({"TOKEN_NAME", "TOKEN_VALUE"})
                             .where(b::col("TOKEN_NAMESPACE") == "dendron_ns")
                             .build();
        ASSERT_TRUE(exec_dendron_select(sel, admin_opts, rs).ok());
        ASSERT_EQ(rs.row_count(), 1u);
        EXPECT_EQ(rs.get_field(0, 0), "tok_alpha");
        EXPECT_EQ(rs.get_field(0, 1), "v1");
    }

    // 3. Direct Dendron UPDATE
    {
        const gq2::statement upd_stmt{
            b::update("R_TOKN_MAIN")
                .set("token_value", "v2_updated")
                .where(b::col("token_name") == "tok_alpha")
                .build()};
        const auto ast = gq2::to_dendron_ast(upd_stmt);
        ASSERT_TRUE(ast.ok());

        const dendron::AstModule* ast_ptr = &ast.value();
        const gq2::options* opts_ptr = &admin_opts;
        morphe::Buffer* null_out = nullptr; // verify null output works for DML
        auto err = call_op(irods::DATABASE_OP_EXECUTE_DENDRON_AST, ast_ptr, opts_ptr, null_out);
        ASSERT_TRUE(err.ok()) << err.result();

        ResultSet rs;
        const auto sel = b::select({"TOKEN_VALUE"})
                             .where(b::col("TOKEN_NAME") == "tok_alpha")
                             .build();
        ASSERT_TRUE(exec_dendron_select(sel, admin_opts, rs).ok());
        ASSERT_EQ(rs.row_count(), 1u);
        EXPECT_EQ(rs.get_field(0, 0), "v2_updated");
    }

    // 4. Direct Dendron DML_BATCH
    {
        const std::vector<dml::operation_type> ops = {
            dml::insert_op{"R_TOKN_MAIN",
                           {{"token_namespace", "dendron_ns"},
                            {"token_name", "tok_beta"},
                            {"token_value", "vb"}}},
            dml::insert_op{"R_TOKN_MAIN",
                           {{"token_namespace", "dendron_ns"},
                            {"token_name", "tok_gamma"},
                            {"token_value", "vg"}}},
        };
        const auto batch_ast = gq2::dml_batch_to_dendron_ast(ops);
        ASSERT_TRUE(batch_ast.ok());

        const dendron::AstModule* ast_ptr = &batch_ast.value();
        const gq2::options* opts_ptr = &admin_opts;
        morphe::Buffer out_buf;
        auto err = call_op(irods::DATABASE_OP_EXECUTE_DENDRON_AST, ast_ptr, opts_ptr, &out_buf);
        ASSERT_TRUE(err.ok()) << err.result();

        ResultSet rs;
        const auto sel = b::select({"TOKEN_NAME"})
                             .where(b::col("TOKEN_NAMESPACE") == "dendron_ns")
                             .build();
        ASSERT_TRUE(exec_dendron_select(sel, admin_opts, rs).ok());
        EXPECT_EQ(rs.row_count(), 3u);
    }

    // 5. Direct Dendron REMOVE
    {
        const gq2::statement rem_stmt{
            b::remove_from("R_TOKN_MAIN")
                .where(b::col("token_name") == "tok_alpha")
                .build()};
        const auto ast = gq2::to_dendron_ast(rem_stmt);
        ASSERT_TRUE(ast.ok());

        morphe::Buffer out_buf;
        const dendron::AstModule* ast_ptr = &ast.value();
        const gq2::options* opts_ptr = &admin_opts;
        ASSERT_TRUE(call_op(irods::DATABASE_OP_EXECUTE_DENDRON_AST, ast_ptr, opts_ptr, &out_buf).ok());

        ResultSet rs;
        const auto sel = b::select({"TOKEN_NAME"})
                             .where(b::col("TOKEN_NAMESPACE") == "dendron_ns")
                             .build();
        ASSERT_TRUE(exec_dendron_select(sel, admin_opts, rs).ok());
        EXPECT_EQ(rs.row_count(), 2u);
    }
}

TEST_F(PluginDendronAstTest, FailClosedNonAdminDmlSecurityGate) {
    gq2::options non_admin{};
    non_admin.admin_mode = false;
    non_admin.user_name = "alice";
    non_admin.user_zone = "tempZone";

    // INSERT rejected without admin_mode
    {
        const gq2::statement stmt{
            b::insert_into("R_TOKN_MAIN")
                .set("token_namespace", "sec")
                .set("token_name", "t1")
                .set("token_value", "v")
                .build()};
        const auto ast = gq2::to_dendron_ast(stmt);
        ASSERT_TRUE(ast.ok());
        morphe::Buffer buf;
        const dendron::AstModule* ast_ptr = &ast.value();
        const gq2::options* opts_ptr = &non_admin;
        auto err = call_op(irods::DATABASE_OP_EXECUTE_DENDRON_AST, ast_ptr, opts_ptr, &buf);
        EXPECT_FALSE(err.ok());
        EXPECT_EQ(err.code(), CAT_INSUFFICIENT_PRIVILEGE_LEVEL);

        // Also rejected when opts == nullptr
        const gq2::options* null_opts = nullptr;
        auto err2 = call_op(irods::DATABASE_OP_EXECUTE_DENDRON_AST, ast_ptr, null_opts, &buf);
        EXPECT_FALSE(err2.ok());
        EXPECT_EQ(err2.code(), CAT_INSUFFICIENT_PRIVILEGE_LEVEL);
    }

    // UPDATE rejected without admin_mode
    {
        const gq2::statement stmt{
            b::update("R_TOKN_MAIN")
                .set("token_value", "x")
                .where(b::col("token_name") == "t1")
                .build()};
        const auto ast = gq2::to_dendron_ast(stmt);
        ASSERT_TRUE(ast.ok());
        morphe::Buffer buf;
        const dendron::AstModule* ast_ptr = &ast.value();
        const gq2::options* opts_ptr = &non_admin;
        auto err = call_op(irods::DATABASE_OP_EXECUTE_DENDRON_AST, ast_ptr, opts_ptr, &buf);
        EXPECT_EQ(err.code(), CAT_INSUFFICIENT_PRIVILEGE_LEVEL);
    }

    // REMOVE rejected without admin_mode
    {
        const gq2::statement stmt{
            b::remove_from("R_TOKN_MAIN").where(b::col("token_name") == "t1").build()};
        const auto ast = gq2::to_dendron_ast(stmt);
        ASSERT_TRUE(ast.ok());
        morphe::Buffer buf;
        const dendron::AstModule* ast_ptr = &ast.value();
        const gq2::options* opts_ptr = &non_admin;
        auto err = call_op(irods::DATABASE_OP_EXECUTE_DENDRON_AST, ast_ptr, opts_ptr, &buf);
        EXPECT_EQ(err.code(), CAT_INSUFFICIENT_PRIVILEGE_LEVEL);
    }

    // DML_BATCH rejected without admin_mode
    {
        const std::vector<dml::operation_type> ops = {
            dml::insert_op{"R_TOKN_MAIN",
                           {{"token_namespace", "sec"}, {"token_name", "t2"}, {"token_value", "v"}}},
        };
        const auto ast = gq2::dml_batch_to_dendron_ast(ops);
        ASSERT_TRUE(ast.ok());
        morphe::Buffer buf;
        const dendron::AstModule* ast_ptr = &ast.value();
        const gq2::options* opts_ptr = &non_admin;
        auto err = call_op(irods::DATABASE_OP_EXECUTE_DENDRON_AST, ast_ptr, opts_ptr, &buf);
        EXPECT_EQ(err.code(), CAT_INSUFFICIENT_PRIVILEGE_LEVEL);
    }
}

TEST_F(PluginDendronAstTest, InvalidAstAndNullRejection) {
    gq2::options admin_opts{};
    admin_opts.admin_mode = true;
    morphe::Buffer buf;
    const gq2::options* opts_ptr = &admin_opts;

    // Null AST pointer
    const dendron::AstModule* null_ast = nullptr;
    auto err = call_op(irods::DATABASE_OP_EXECUTE_DENDRON_AST, null_ast, opts_ptr, &buf);
    EXPECT_EQ(err.code(), SYS_INTERNAL_NULL_INPUT_ERR);

    // Empty / invalid AstModule
    dendron::AstModule empty_ast;
    const dendron::AstModule* empty_ptr = &empty_ast;
    auto err2 = call_op(irods::DATABASE_OP_EXECUTE_DENDRON_AST, empty_ptr, opts_ptr, &buf);
    EXPECT_EQ(err2.code(), SYS_INVALID_INPUT_PARAM);
}

TEST_F(PluginDendronAstTest, Z3UnsatContradictionReturnsEmptyZeroCopyBuffer) {
    ASSERT_TRUE(register_data_object("/tempZone/home/rods/f1.dat", 500).ok());

    gq2::options admin_opts{};
    admin_opts.admin_mode = true;
    admin_opts.user_name = "rods";
    admin_opts.user_zone = "tempZone";

    // Contradictory range: DATA_SIZE > 1000 AND DATA_SIZE < 500
    const auto sel = b::select({"DATA_NAME", "DATA_SIZE"})
                         .where(b::col("DATA_SIZE") > "1000" && b::col("DATA_SIZE") < "500")
                         .build();
    ResultSet rs;
    ASSERT_TRUE(exec_dendron_select(sel, admin_opts, rs).ok());
    EXPECT_EQ(rs.row_count(), 0u);
}

TEST_F(PluginDendronAstTest, GenQuery2AndAtomicApplyParityWithDendronAst) {
    // Use DATABASE_OP_ATOMIC_APPLY to insert two tokens atomically
    const std::vector<dml::operation_type> ops = {
        dml::insert_op{"R_TOKN_MAIN",
                       {{"token_namespace", "parity"}, {"token_name", "k1"}, {"token_value", "v1"}}},
        dml::insert_op{"R_TOKN_MAIN",
                       {{"token_namespace", "parity"}, {"token_name", "k2"}, {"token_value", "v2"}}},
    };
    ASSERT_TRUE(call_op(irods::DATABASE_OP_ATOMIC_APPLY, &ops).ok());

    gq2::options admin_opts{};
    admin_opts.admin_mode = true;
    admin_opts.user_name = "rods";
    admin_opts.user_zone = "tempZone";

    const std::string q =
        "SELECT TOKEN_NAME, TOKEN_VALUE WHERE TOKEN_NAMESPACE = 'parity' ORDER BY TOKEN_NAME ASC";

    // 1. DATABASE_OP_EXECUTE_GENQUERY2 (JSON string)
    nlohmann::json json_rows;
    ASSERT_TRUE(exec_gq2_json(q, admin_opts, json_rows).ok());
    ASSERT_TRUE(json_rows.is_array());
    ASSERT_EQ(json_rows.size(), 2u);
    EXPECT_EQ(json_rows[0][0], "k1");
    EXPECT_EQ(json_rows[0][1], "v1");
    EXPECT_EQ(json_rows[1][0], "k2");
    EXPECT_EQ(json_rows[1][1], "v2");

    // 2. DATABASE_OP_EXECUTE_GENQUERY2_BUFFER (zero-copy morphe::Buffer)
    ResultSet buf_rs;
    ASSERT_TRUE(exec_gq2_buffer(q, admin_opts, buf_rs).ok());
    ASSERT_EQ(buf_rs.row_count(), 2u);
    EXPECT_EQ(buf_rs.get_field(0, 0), "k1");
    EXPECT_EQ(buf_rs.get_field(1, 0), "k2");

    // 3. DATABASE_OP_EXECUTE_DENDRON_AST directly
    gq2::driver drv;
    ASSERT_EQ(drv.parse(q), 0);
    ResultSet ast_rs;
    ASSERT_TRUE(exec_dendron_select(drv.select, admin_opts, ast_rs).ok());
    ASSERT_EQ(ast_rs.row_count(), 2u);
    EXPECT_EQ(ast_rs.get_field(0, 0), "k1");
    EXPECT_EQ(ast_rs.get_field(1, 1), "v2");
}

} // namespace
