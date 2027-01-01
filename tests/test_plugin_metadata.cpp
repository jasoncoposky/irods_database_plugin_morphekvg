#include "plugin_test_helpers.hpp"

#include <gtest/gtest.h>

#include <set>
#include <string>

namespace {

using namespace irods::morphekvg_catalog;
using namespace irods::morphekvg_test;
namespace gq2 = irods::experimental::genquery2;
namespace b = irods::experimental::genquery2::builder;

class PluginMetadataTest : public MorphekvgPluginTestBase {};

TEST_F(PluginMetadataTest, AddSetModCopyDelAndUnusedAvus) {
    ASSERT_TRUE(register_collection("/tempZone/home/rods/meta_dir").ok());
    ASSERT_TRUE(register_data_object("/tempZone/home/rods/meta_dir/src.dat", 100).ok());
    ASSERT_TRUE(register_data_object("/tempZone/home/rods/meta_dir/dst.dat", 200).ok());

    const KeyValPair* no_cond = nullptr;

    // Add AVUs
    ASSERT_TRUE(call_op(irods::DATABASE_OP_ADD_AVU_METADATA,
                        "-d",
                        "/tempZone/home/rods/meta_dir/src.dat",
                        "project",
                        "morphe",
                        "",
                        no_cond)
                    .ok());
    ASSERT_TRUE(call_op(irods::DATABASE_OP_ADD_AVU_METADATA,
                        "-d",
                        "/tempZone/home/rods/meta_dir/src.dat",
                        "mass",
                        "42.5",
                        "kg",
                        no_cond)
                    .ok());

    // Set AVU (replaces existing attribute value)
    ASSERT_TRUE(call_op(irods::DATABASE_OP_SET_AVU_METADATA,
                        "-d",
                        "/tempZone/home/rods/meta_dir/src.dat",
                        "project",
                        "morphe_v2",
                        "v",
                        no_cond)
                    .ok());

    // Malformed AVU modifier rejected with CAT_INVALID_ARGUMENT
    EXPECT_EQ(call_op(irods::DATABASE_OP_MOD_AVU_METADATA,
                      "-d",
                      "/tempZone/home/rods/meta_dir/src.dat",
                      "mass",
                      "42.5",
                      "kg",
                      "x:invalid_prefix",
                      "",
                      "",
                      no_cond)
                  .code(),
              CAT_INVALID_ARGUMENT);

    // Mod AVU (modify value & units)
    ASSERT_TRUE(call_op(irods::DATABASE_OP_MOD_AVU_METADATA,
                        "-d",
                        "/tempZone/home/rods/meta_dir/src.dat",
                        "mass",
                        "42.5",
                        "kg",
                        "v:55.0",
                        "u:g",
                        "",
                        no_cond)
                    .ok());

    // Copy AVUs from src.dat to dst.dat
    ASSERT_TRUE(call_op(irods::DATABASE_OP_COPY_AVU_METADATA,
                        "-d",
                        "-d",
                        "/tempZone/home/rods/meta_dir/src.dat",
                        "/tempZone/home/rods/meta_dir/dst.dat",
                        no_cond)
                    .ok());

    gq2::options admin_opts{};
    admin_opts.admin_mode = true;
    admin_opts.user_name = "rods";
    admin_opts.user_zone = "tempZone";

    nlohmann::json dst_rows;
    ASSERT_TRUE(exec_gq2_json(
                    "SELECT META_DATA_ATTR_NAME, META_DATA_ATTR_VALUE, META_DATA_ATTR_UNITS "
                    "WHERE DATA_NAME = 'dst.dat' ORDER BY META_DATA_ATTR_NAME ASC",
                    admin_opts,
                    dst_rows)
                    .ok());
    ASSERT_EQ(dst_rows.size(), 2u);
    EXPECT_EQ(dst_rows[0][0], "mass");
    EXPECT_EQ(dst_rows[0][1], "55.0");
    EXPECT_EQ(dst_rows[0][2], "g");
    EXPECT_EQ(dst_rows[1][0], "project");
    EXPECT_EQ(dst_rows[1][1], "morphe_v2");
    EXPECT_EQ(dst_rows[1][2], "v");

    // Delete AVU from src.dat & run del_unused_avus
    ASSERT_TRUE(call_op(irods::DATABASE_OP_DEL_AVU_METADATA,
                        0,
                        "-d",
                        "/tempZone/home/rods/meta_dir/src.dat",
                        "mass",
                        "55.0",
                        "g",
                        0,
                        no_cond)
                    .ok());
    ASSERT_TRUE(call_op(irods::DATABASE_OP_DEL_UNUSED_AVUS).ok());
}

TEST_F(PluginMetadataTest, PropertyIndexNumericRangeAndUnitQueriesViaDendronAst) {
    ASSERT_TRUE(register_collection("/tempZone/home/rods/sensors").ok());
    const KeyValPair* no_cond = nullptr;

    for (int i = 1; i <= 20; ++i) {
        const std::string path = "/tempZone/home/rods/sensors/sample_" + std::to_string(i) + ".dat";
        ASSERT_TRUE(register_data_object(path, 100 * i).ok());
        const std::string temp_val = std::to_string(i * 10); // 10, 20, ..., 200
        const std::string unit = (i % 2 == 0) ? "C" : "K";
        ASSERT_TRUE(call_op(irods::DATABASE_OP_ADD_AVU_METADATA,
                            "-d",
                            path.c_str(),
                            "temperature",
                            temp_val.c_str(),
                            unit.c_str(),
                            no_cond)
                        .ok());
    }

    gq2::options admin_opts{};
    admin_opts.admin_mode = true;
    admin_opts.user_name = "rods";
    admin_opts.user_zone = "tempZone";

    // Numeric range query via DATABASE_OP_EXECUTE_DENDRON_AST: temperature BETWEEN 50 AND 100 -> 6 samples (50,60,70,80,90,100)
    {
        const auto sel =
            b::select({"DATA_NAME", "META_DATA_ATTR_VALUE"})
                .where(b::col("META_DATA_ATTR_NAME") == "temperature" &&
                       b::col("META_DATA_ATTR_VALUE") >= "50" &&
                       b::col("META_DATA_ATTR_VALUE") <= "100")
                .build();
        ResultSet rs;
        ASSERT_TRUE(exec_dendron_select(sel, admin_opts, rs).ok());
        EXPECT_EQ(rs.row_count(), 6u);
    }

    // Unit query via DATABASE_OP_EXECUTE_DENDRON_AST: temperature with units = 'C' -> 10 even samples
    {
        const auto sel =
            b::select({"DATA_NAME"})
                .where(b::col("META_DATA_ATTR_NAME") == "temperature" &&
                       b::col("META_DATA_ATTR_UNITS") == "C")
                .build();
        ResultSet rs;
        ASSERT_TRUE(exec_dendron_select(sel, admin_opts, rs).ok());
        EXPECT_EQ(rs.row_count(), 10u);
    }
}

} // namespace
