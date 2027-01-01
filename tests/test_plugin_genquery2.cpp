#include "plugin_test_helpers.hpp"

#include <gtest/gtest.h>

#include <map>
#include <string>

namespace {

using namespace irods::morphekvg_catalog;
using namespace irods::morphekvg_test;
namespace gq2 = irods::experimental::genquery2;

class PluginGenQuery2Test : public MorphekvgPluginTestBase {
protected:
    void SetUp() override {
        MorphekvgPluginTestBase::SetUp();

        std::map<std::string, std::string> fast{
            {"resource_property_name", "fastResc"},
            {"resource_property_type", "unixfilesystem"},
            {"resource_property_location", "localhost"},
            {"resource_property_path", "/vault/fast"},
        };
        ASSERT_TRUE(call_op(irods::DATABASE_OP_REG_RESC, &fast).ok());

        ASSERT_TRUE(register_collection("/tempZone/home/rods/g1").ok());
        ASSERT_TRUE(register_collection("/tempZone/home/rods/g2").ok());

        ASSERT_TRUE(register_data_object("/tempZone/home/rods/g1/a.txt", 100, "demoResc").ok());
        ASSERT_TRUE(register_data_object("/tempZone/home/rods/g1/b.txt", 300, "fastResc").ok());
        ASSERT_TRUE(register_data_object("/tempZone/home/rods/g2/c.log", 200, "demoResc").ok());
        ASSERT_TRUE(register_data_object("/tempZone/home/rods/g2/d.txt", 500, "fastResc").ok());

        const KeyValPair* no_cond = nullptr;
        ASSERT_TRUE(call_op(irods::DATABASE_OP_ADD_AVU_METADATA,
                            "-d", "/tempZone/home/rods/g1/a.txt", "tag", "alpha", "u1", no_cond)
                        .ok());
        ASSERT_TRUE(call_op(irods::DATABASE_OP_ADD_AVU_METADATA,
                            "-d", "/tempZone/home/rods/g1/b.txt", "tag", "alpha", "u1", no_cond)
                        .ok());
        ASSERT_TRUE(call_op(irods::DATABASE_OP_ADD_AVU_METADATA,
                            "-d", "/tempZone/home/rods/g2/d.txt", "tag", "beta", "u2", no_cond)
                        .ok());
    }
};

TEST_F(PluginGenQuery2Test, FiltersJoinsAggregatesGroupOrderDistinctLimitOffsetConcat) {
    gq2::options opts{};
    opts.admin_mode = true;
    opts.user_name = "rods";
    opts.user_zone = "tempZone";

    // 1. Multi-hop join DataObject -> Replica -> Resource + JSON & Buffer parity
    {
        const std::string q =
            "SELECT DATA_NAME, RESC_NAME, DATA_SIZE WHERE RESC_NAME = 'fastResc' "
            "ORDER BY DATA_SIZE ASC";
        nlohmann::json jrows;
        ASSERT_TRUE(exec_gq2_json(q, opts, jrows).ok());
        ASSERT_EQ(jrows.size(), 2u);
        EXPECT_EQ(jrows[0][0], "b.txt");
        EXPECT_EQ(jrows[0][1], "fastResc");
        EXPECT_EQ(jrows[0][2], "300");
        EXPECT_EQ(jrows[1][0], "d.txt");
        EXPECT_EQ(jrows[1][2], "500");

        ResultSet rs;
        ASSERT_TRUE(exec_gq2_buffer(q, opts, rs).ok());
        ASSERT_EQ(rs.row_count(), 2u);
        EXPECT_EQ(rs.get_field(0, 0), "b.txt");
        EXPECT_EQ(rs.get_field(1, 0), "d.txt");
    }

    // 2. Multi-hop join DataObject -> Metadata + DISTINCT
    {
        nlohmann::json jrows;
        ASSERT_TRUE(exec_gq2_json(
                        "SELECT DISTINCT META_DATA_ATTR_VALUE WHERE META_DATA_ATTR_NAME = 'tag' "
                        "ORDER BY META_DATA_ATTR_VALUE ASC",
                        opts,
                        jrows)
                        .ok());
        ASSERT_EQ(jrows.size(), 2u);
        EXPECT_EQ(jrows[0][0], "alpha");
        EXPECT_EQ(jrows[1][0], "beta");
    }

    // 3. Aggregates & GROUP BY
    {
        nlohmann::json jrows;
        ASSERT_TRUE(exec_gq2_json(
                        "SELECT COLL_NAME, COUNT(DATA_ID), SUM(DATA_SIZE), MIN(DATA_SIZE), MAX(DATA_SIZE) "
                        "WHERE COLL_NAME LIKE '/tempZone/home/rods/g%' "
                        "GROUP BY COLL_NAME ORDER BY COLL_NAME ASC",
                        opts,
                        jrows)
                        .ok());
        ASSERT_EQ(jrows.size(), 2u);
        EXPECT_EQ(jrows[0][0], "/tempZone/home/rods/g1");
        EXPECT_EQ(jrows[0][1], "2");
        EXPECT_EQ(jrows[0][2], "400");
        EXPECT_EQ(jrows[0][3], "100");
        EXPECT_EQ(jrows[0][4], "300");
        EXPECT_EQ(jrows[1][0], "/tempZone/home/rods/g2");
        EXPECT_EQ(jrows[1][1], "2");
        EXPECT_EQ(jrows[1][2], "700");
    }

    // 4. LIMIT + OFFSET + ORDER BY
    {
        nlohmann::json jrows;
        ASSERT_TRUE(exec_gq2_json(
                        "SELECT DATA_NAME ORDER BY DATA_NAME ASC LIMIT 2 OFFSET 1",
                        opts,
                        jrows)
                        .ok());
        ASSERT_EQ(jrows.size(), 2u);
        EXPECT_EQ(jrows[0][0], "b.txt");
        EXPECT_EQ(jrows[1][0], "c.log");
    }

    // 5. CONCAT projection
    {
        nlohmann::json jrows;
        ASSERT_TRUE(exec_gq2_json(
                        "SELECT CONCAT(COLL_NAME, '/', DATA_NAME) WHERE DATA_NAME = 'a.txt'",
                        opts,
                        jrows)
                        .ok());
        ASSERT_EQ(jrows.size(), 1u);
        EXPECT_EQ(jrows[0][0], "/tempZone/home/rods/g1/a.txt");
    }

    // 6. Special character JSON escaping in GenQuery2 JSON output
    {
        ASSERT_TRUE(register_data_object("/tempZone/home/rods/g1/quote_test.txt", 10).ok());
        const KeyValPair* no_cond = nullptr;
        ASSERT_TRUE(call_op(irods::DATABASE_OP_ADD_AVU_METADATA,
                            "-d",
                            "/tempZone/home/rods/g1/quote_test.txt",
                            "note",
                            "line1\n\"quoted\"\\slash",
                            "",
                            no_cond)
                        .ok());
        nlohmann::json jrows;
        ASSERT_TRUE(exec_gq2_json(
                        "SELECT META_DATA_ATTR_VALUE WHERE META_DATA_ATTR_NAME = 'note'",
                        opts,
                        jrows)
                        .ok());
        ASSERT_EQ(jrows.size(), 1u);
        EXPECT_EQ(jrows[0][0], "line1\n\"quoted\"\\slash");
    }
}

} // namespace
