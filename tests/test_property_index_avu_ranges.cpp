#include "irods/morphekvg/catalog_store.hpp"
#include "morphekvg_test_fixture.hpp"

#include "irods/genquery2_builder.hpp"
#include "irods/genquery2_dendron_dialect.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <set>
#include <string>
#include <vector>

namespace {

using namespace irods::morphekvg_catalog;
namespace gq2 = irods::experimental::genquery2;
namespace b = irods::experimental::genquery2::builder;

class PropertyIndexAvuRangesTest : public irods::morphekvg_test::MorphekvgCatalogFixture {
protected:
    void SetUp() override {
        MorphekvgCatalogFixture::SetUp();
        CatalogConfig cfg;
        cfg.endpoints = {server().endpoint()};
        cfg.local_cluster_id = static_cast<uint16_t>(cluster_id());
        cfg.local_zone_name = "tempZone";

        store_ = std::make_unique<CatalogStore>(std::move(cfg));
        ASSERT_TRUE(store_->connect().ok());
        ASSERT_TRUE(store_->initialize_catalog().ok());

        collection col;
        col.name = "/tempZone/home/rods/avu_bench";
        col.owner_name = "rods";
        ASSERT_TRUE(store_->register_collection(col, bench_coll_id_).ok());

        // Seed 160 data objects with string, numeric (negative, float, int), unit, and colon-valued AVUs
        for (int i = 0; i < 160; ++i) {
            data_object d;
            d.name = "obj_" + std::to_string(i) + ".dat";
            d.coll_name = "/tempZone/home/rods/avu_bench";
            d.owner_name = "rods";
            d.size = static_cast<uint64_t>(100 + i);
            data_id_t did = 0;
            ASSERT_TRUE(store_->register_data_object(d, did, nullptr, true).ok());
            const std::string dpath = "/tempZone/home/rods/avu_bench/" + d.name;

            // 1. Numeric AVU: temperature = (i - 50) + 0.5 -> -50.5 .. +109.5
            //    Note: for negative ints, e.g. i=0 -> -50 + 0.5 = -49.5; use explicit format
            avu temp_avu;
            temp_avu.attribute = "temperature";
            const double temp_val = static_cast<double>(i - 50) + 0.5;
            char tbuf[32];
            std::snprintf(tbuf, sizeof(tbuf), "%.1f", temp_val);
            temp_avu.value = tbuf;
            temp_avu.units = (i % 3 == 0) ? "C" : "K";
            ASSERT_TRUE(store_->add_avu_metadata("-d", dpath, temp_avu).ok());

            // 2. String prefix AVU: tag = "alpha_<i>" (i < 50), "beta_<i>" (50..99), "gamma_<i>" (100..159)
            avu tag_avu;
            tag_avu.attribute = "tag";
            if (i < 50) {
                tag_avu.value = "alpha_" + std::to_string(i);
            } else if (i < 100) {
                tag_avu.value = "beta_" + std::to_string(i);
            } else {
                tag_avu.value = "gamma_" + std::to_string(i);
            }
            tag_avu.units = (i % 10 == 0) ? "kg" : "g";
            ASSERT_TRUE(store_->add_avu_metadata("-d", dpath, tag_avu).ok());

            // 3. Colon-containing URL AVU on first 10 objects (tests safe fallback when LIKE has ':')
            if (i < 10) {
                avu url_avu;
                url_avu.attribute = "uri";
                url_avu.value = "http://example.org/item/" + std::to_string(i);
                ASSERT_TRUE(store_->add_avu_metadata("-d", dpath, url_avu).ok());
            }
        }

        // Also seed 5 collections with AVUs to verify avu:Collection scope isolation
        for (int c = 0; c < 5; ++c) {
            collection sc;
            sc.name = "/tempZone/home/rods/avu_bench/sub_" + std::to_string(c);
            sc.owner_name = "rods";
            coll_id_t scid = 0;
            ASSERT_TRUE(store_->register_collection(sc, scid).ok());

            avu cavu;
            cavu.attribute = "temperature";
            cavu.value = std::to_string(c * 10);
            cavu.units = "C";
            ASSERT_TRUE(store_->add_avu_metadata("-C", sc.name, cavu).ok());
        }
    }

    void TearDown() override {
        store_.reset();
        MorphekvgCatalogFixture::TearDown();
    }

    std::set<std::string> run_single_col_query(const dendron::AstModule& ast,
                                               uint64_t* out_rpcs = nullptr) {
        CatalogStore::reset_caches();
        store_->reset_rpc_count();

        ResultSet rs;
        auto err = store_->execute_dendron_query_to_resultset(ast, rs);
        EXPECT_TRUE(err.ok()) << err.result();
        if (out_rpcs) {
            *out_rpcs = store_->rpc_count();
        }
        std::set<std::string> out;
        for (size_t i = 0; i < rs.row_count(); ++i) {
            out.emplace(rs.get_field(i, 0));
        }
        return out;
    }

    coll_id_t bench_coll_id_ = 0;
    std::unique_ptr<CatalogStore> store_;
};

TEST_F(PropertyIndexAvuRangesTest, ExactStringPrefixUnitAndNumericRangeSingleRpc) {
    // 1. Exact string match -> 1 RPC
    {
        auto ast = b::select({"DATA_NAME"})
                       .where(b::col("META_DATA_ATTR_NAME") == "tag" &&
                              b::col("META_DATA_ATTR_VALUE") == "beta_77")
                       .build_dendron();
        uint64_t rpcs = 0;
        auto names = run_single_col_query(ast, &rpcs);
        EXPECT_EQ(rpcs, 1u);
        ASSERT_EQ(names.size(), 1u);
        EXPECT_TRUE(names.count("obj_77.dat") == 1u);
    }

    // 2. Prefix LIKE 'alpha_%' -> 50 objects in 1 RPC
    {
        auto ast = b::select({"DATA_NAME"})
                       .where(b::col("META_DATA_ATTR_NAME") == "tag" &&
                              b::col("META_DATA_ATTR_VALUE").like("alpha_%"))
                       .build_dendron();
        uint64_t rpcs = 0;
        auto names = run_single_col_query(ast, &rpcs);
        EXPECT_EQ(rpcs, 1u);
        EXPECT_EQ(names.size(), 50u);
        EXPECT_TRUE(names.count("obj_0.dat") == 1u);
        EXPECT_TRUE(names.count("obj_49.dat") == 1u);
        EXPECT_TRUE(names.count("obj_50.dat") == 0u);
    }

    // 3. Numeric > 99.0 -> temp_val = (i - 50) + 0.5 -> i = 149 (99.5) .. 159 (109.5) = 11 objects, 1 RPC!
    {
        auto ast = b::select({"DATA_NAME"})
                       .where(b::col("META_DATA_ATTR_NAME") == "temperature" &&
                              b::col("META_DATA_ATTR_VALUE") > "99.0")
                       .build_dendron();
        uint64_t rpcs = 0;
        auto names = run_single_col_query(ast, &rpcs);
        EXPECT_EQ(rpcs, 1u);
        EXPECT_EQ(names.size(), 11u);
        EXPECT_TRUE(names.count("obj_149.dat") == 1u);
        EXPECT_TRUE(names.count("obj_159.dat") == 1u);
        EXPECT_TRUE(names.count("obj_148.dat") == 0u);
    }

    // 4. Negative numeric <= -40.5 -> i = 0 (-49.5) .. 9 (-40.5) = 10 objects, 1 RPC!
    {
        auto ast = b::select({"DATA_NAME"})
                       .where(b::col("META_DATA_ATTR_NAME") == "temperature" &&
                              b::col("META_DATA_ATTR_VALUE") <= "-40.5")
                       .build_dendron();
        uint64_t rpcs = 0;
        auto names = run_single_col_query(ast, &rpcs);
        EXPECT_EQ(rpcs, 1u);
        EXPECT_EQ(names.size(), 10u);
        EXPECT_TRUE(names.count("obj_0.dat") == 1u);
        EXPECT_TRUE(names.count("obj_9.dat") == 1u);
        EXPECT_TRUE(names.count("obj_10.dat") == 0u);
    }

    // 5. Numeric BETWEEN -2.5 AND 2.5 -> i = 47 (-2.5), 48 (-1.5), 49 (-0.5), 50 (0.5), 51 (1.5), 52 (2.5) = 6 objects, 1 RPC!
    {
        auto ast = b::select({"DATA_NAME"})
                       .where(b::col("META_DATA_ATTR_NAME") == "temperature" &&
                              b::col("META_DATA_ATTR_VALUE").between("-2.5", "2.5"))
                       .build_dendron();
        uint64_t rpcs = 0;
        auto names = run_single_col_query(ast, &rpcs);
        EXPECT_EQ(rpcs, 1u);
        EXPECT_EQ(names.size(), 6u);
        EXPECT_TRUE(names.count("obj_47.dat") == 1u);
        EXPECT_TRUE(names.count("obj_52.dat") == 1u);
    }

    // 6. Unit equality: META_DATA_ATTR_NAME = 'tag' AND META_DATA_ATTR_UNITS = 'kg' -> 16 objects (i=0,10,...,150), 1 RPC!
    {
        auto ast = b::select({"DATA_NAME"})
                       .where(b::col("META_DATA_ATTR_NAME") == "tag" &&
                              b::col("META_DATA_ATTR_UNITS") == "kg")
                       .build_dendron();
        uint64_t rpcs = 0;
        auto names = run_single_col_query(ast, &rpcs);
        EXPECT_EQ(rpcs, 1u);
        EXPECT_EQ(names.size(), 16u);
        EXPECT_TRUE(names.count("obj_0.dat") == 1u);
        EXPECT_TRUE(names.count("obj_150.dat") == 1u);
    }

    // 7. Collection AVU scope isolation (temperature >= 20 -> sub_2, sub_3, sub_4), 1 RPC!
    {
        auto ast = b::select({"COLL_NAME"})
                       .where(b::col("META_COLL_ATTR_NAME") == "temperature" &&
                              b::col("META_COLL_ATTR_VALUE") >= "20")
                       .build_dendron();
        uint64_t rpcs = 0;
        auto names = run_single_col_query(ast, &rpcs);
        EXPECT_EQ(rpcs, 1u);
        EXPECT_EQ(names.size(), 3u);
        EXPECT_TRUE(names.count("/tempZone/home/rods/avu_bench/sub_2") == 1u);
        EXPECT_TRUE(names.count("/tempZone/home/rods/avu_bench/sub_4") == 1u);
    }

    // 8. Colon in LIKE prefix (`http:%`) safely falls back and returns all 10 URL-tagged objects!
    {
        auto ast = b::select({"DATA_NAME"})
                       .where(b::col("META_DATA_ATTR_NAME") == "uri" &&
                              b::col("META_DATA_ATTR_VALUE").like("http:%"))
                       .build_dendron();
        auto names = run_single_col_query(ast);
        EXPECT_EQ(names.size(), 10u);
    }

    // 9. Multi-AVU combination (temperature > 95.0 AND units = 'C') -> i in {147 (97.5), 150 (100.5), 153 (103.5), 156 (106.5), 159 (109.5)} = 5 objects, 1 RPC!
    {
        auto ast = b::select({"DATA_NAME"})
                       .where(b::col("META_DATA_ATTR_NAME") == "temperature" &&
                              b::col("META_DATA_ATTR_VALUE") > "95.0" &&
                              b::col("META_DATA_ATTR_UNITS") == "C")
                       .build_dendron();
        uint64_t rpcs = 0;
        auto names = run_single_col_query(ast, &rpcs);
        EXPECT_EQ(rpcs, 1u);
        EXPECT_EQ(names.size(), 5u);
        EXPECT_TRUE(names.count("obj_147.dat") == 1u);
        EXPECT_TRUE(names.count("obj_159.dat") == 1u);
    }
}

TEST_F(PropertyIndexAvuRangesTest, ModifyAndDeleteKeepPropertyIndexCleanZeroStaleHits) {
    const std::string target = "/tempZone/home/rods/avu_bench/obj_155.dat";

    // obj_155 has temperature = (155 - 50) + 0.5 = 105.5, units = K
    avu old_a;
    old_a.attribute = "temperature";
    old_a.value = "105.5";
    old_a.units = "K";

    avu new_a;
    new_a.attribute = "temperature";
    new_a.value = "500.25";
    new_a.units = "F";

    ASSERT_TRUE(store_->modify_avu_metadata("-d", target, old_a, new_a).ok());

    // Old value must have ZERO hits
    {
        auto ast = b::select({"DATA_NAME"})
                       .where(b::col("META_DATA_ATTR_NAME") == "temperature" &&
                              b::col("META_DATA_ATTR_VALUE") == "105.5")
                       .build_dendron();
        EXPECT_TRUE(run_single_col_query(ast).empty());
    }

    // New numeric value must match immediately
    {
        auto ast = b::select({"DATA_NAME"})
                       .where(b::col("META_DATA_ATTR_NAME") == "temperature" &&
                              b::col("META_DATA_ATTR_VALUE") > "400.0")
                       .build_dendron();
        auto names = run_single_col_query(ast);
        ASSERT_EQ(names.size(), 1u);
        EXPECT_TRUE(names.count("obj_155.dat") == 1u);
    }

    // Delete the modified AVU -> PropertyIndex must have ZERO hits for > 400.0 AND unit 'F'
    ASSERT_TRUE(store_->delete_avu_metadata("-d", target, new_a).ok());
    {
        auto ast = b::select({"DATA_NAME"})
                       .where(b::col("META_DATA_ATTR_NAME") == "temperature" &&
                              b::col("META_DATA_ATTR_VALUE") > "400.0")
                       .build_dendron();
        EXPECT_TRUE(run_single_col_query(ast).empty());
    }
    {
        auto ast = b::select({"DATA_NAME"})
                       .where(b::col("META_DATA_ATTR_NAME") == "temperature" &&
                              b::col("META_DATA_ATTR_UNITS") == "F")
                       .build_dendron();
        EXPECT_TRUE(run_single_col_query(ast).empty());
    }

    // Copy AVUs from obj_1 to obj_155 + set_avu_metadata overwrite check
    ASSERT_TRUE(store_->copy_avu_metadata("-d", "/tempZone/home/rods/avu_bench/obj_1.dat",
                                          "-d", target).ok());
    avu set_a;
    set_a.attribute = "tag";
    set_a.value = "unique_replaced_tag";
    set_a.units = "tons";
    ASSERT_TRUE(store_->set_avu_metadata("-d", target, set_a).ok());

    {
        auto ast = b::select({"DATA_NAME"})
                       .where(b::col("META_DATA_ATTR_NAME") == "tag" &&
                              b::col("META_DATA_ATTR_VALUE") == "unique_replaced_tag")
                       .build_dendron();
        auto names = run_single_col_query(ast);
        ASSERT_EQ(names.size(), 1u);
        EXPECT_TRUE(names.count("obj_155.dat") == 1u);
    }
}

} // namespace
