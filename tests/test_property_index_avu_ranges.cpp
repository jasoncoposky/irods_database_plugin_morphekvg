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

TEST_F(PropertyIndexAvuRangesTest, SiblingAvuSafetyResourceDeleteAndDmlMetadataSync) {
    using namespace morphe::literals;

    // 1. Sibling AVU deletion safety: shared (attr, val) and shared (attr, unit)
    const std::string sib_target = "/tempZone/home/rods/avu_bench/obj_158.dat";
    avu a1{0, "score", "42.5", "pts", "", ""};
    avu a2{0, "score", "42.5", "bonus", "", ""}; // shares (attr, val) + numeric 42.5
    avu a3{0, "score", "99.0", "pts", "", ""};   // shares (attr, unit) = "pts"
    ASSERT_TRUE(store_->add_avu_metadata("-d", sib_target, a1).ok());
    ASSERT_TRUE(store_->add_avu_metadata("-d", sib_target, a2).ok());
    ASSERT_TRUE(store_->add_avu_metadata("-d", sib_target, a3).ok());

    // Delete a1 -> a2 must keep str/num PropertyIndex alive, a3 must keep unit "pts" alive!
    ASSERT_TRUE(store_->delete_avu_metadata("-d", sib_target, a1).ok());
    {
        auto ast_val = b::select({"DATA_NAME"})
                           .where(b::col("META_DATA_ATTR_NAME") == "score" &&
                                  b::col("META_DATA_ATTR_VALUE") == "42.5")
                           .build_dendron();
        EXPECT_EQ(run_single_col_query(ast_val).size(), 1u);

        auto ast_num = b::select({"DATA_NAME"})
                           .where(b::col("META_DATA_ATTR_NAME") == "score" &&
                                  b::col("META_DATA_ATTR_VALUE").between("42.0", "43.0"))
                           .build_dendron();
        EXPECT_EQ(run_single_col_query(ast_num).size(), 1u);

        auto ast_unit = b::select({"DATA_NAME"})
                            .where(b::col("META_DATA_ATTR_NAME") == "score" &&
                                   b::col("META_DATA_ATTR_UNITS") == "pts")
                            .build_dendron();
        EXPECT_EQ(run_single_col_query(ast_unit).size(), 1u);
    }

    // Delete a2 -> 42.5 must now vanish while "pts" still matches via a3!
    ASSERT_TRUE(store_->delete_avu_metadata("-d", sib_target, a2).ok());
    {
        auto ast_num = b::select({"DATA_NAME"})
                           .where(b::col("META_DATA_ATTR_NAME") == "score" &&
                                  b::col("META_DATA_ATTR_VALUE").between("42.0", "43.0"))
                           .build_dendron();
        EXPECT_TRUE(run_single_col_query(ast_num).empty());

        auto ast_unit = b::select({"DATA_NAME"})
                            .where(b::col("META_DATA_ATTR_NAME") == "score" &&
                                   b::col("META_DATA_ATTR_UNITS") == "pts")
                            .build_dendron();
        EXPECT_EQ(run_single_col_query(ast_unit).size(), 1u);
    }

    // 2. delete_resource cleans up attached AVUs + avu:Resource PropertyIndex
    resource r;
    r.name = "tempAvuResc";
    r.type = "unixfilesystem";
    resc_id_t rid = 0;
    ASSERT_TRUE(store_->register_resource(r, rid).ok());
    snowflake_id_t rsid = 0;
    ASSERT_TRUE(store_->resolve_resource_name("tempAvuResc", rsid).ok());

    avu ravu{0, "tier", "nvme_hot", "ssd", "", ""};
    ASSERT_TRUE(store_->add_avu_metadata("-R", "tempAvuResc", ravu).ok());

    morphekvg::PropertyQuery rpq;
    rpq.attr = "tier";
    rpq.op = morphekvg::PropertyOp::Eq;
    rpq.val = "nvme_hot";
    EXPECT_EQ(client().scan_property_index(
                  cluster_id(), avu_property_scope(EntityType::Resource), rpq, 100)
                  .size(),
              1u);

    ASSERT_TRUE(store_->delete_resource(rsid).ok());
    EXPECT_TRUE(client().scan_property_index(
                    cluster_id(), avu_property_scope(EntityType::Resource), rpq, 100)
                    .empty());

    // 3. Dendron DML UPDATE on Metadata: numeric "100" -> non-numeric "text" clears `vn` & syncs PropertyIndex
    const std::string dml_target = "/tempZone/home/rods/avu_bench/obj_157.dat";
    avu mnum{0, "dml_metric", "100", "ms", "", ""};
    ASSERT_TRUE(store_->add_avu_metadata("-d", dml_target, mnum).ok());

    snowflake_id_t dml_obj_sid = 0;
    EntityType dml_et = EntityType::Collection;
    ASSERT_TRUE(store_->resolve_path(dml_target, dml_obj_sid, dml_et).ok());

    // Verify `vn` exists before update
    auto pre_metas = client().get_neighbors(cluster_id(), dml_obj_sid, "HAS_METADATA");
    snowflake_id_t metric_meta_sid = 0;
    for (uint64_t msid : pre_metas) {
        if (auto mb = client().get_node_payload(cluster_id(), msid)) {
            if (mb->view().try_get_str(0, "a"_hk).value_or("") == "dml_metric") {
                metric_meta_sid = msid;
                EXPECT_TRUE(mb->view().try_get_f64(0, "vn"_hk).has_value());
            }
        }
    }
    ASSERT_NE(metric_meta_sid, 0u);

    auto upd_meta_ast = b::update("R_META_MAIN")
                            .set("META_DATA_ATTR_VALUE", "text")
                            .where(b::col("META_DATA_ATTR_NAME") == "dml_metric" &&
                                   b::col("META_DATA_ATTR_VALUE") == "100")
                            .build_dendron();
    morphe::Buffer dml_out;
    ASSERT_TRUE(store_->execute_dendron_dml(upd_meta_ast, dml_out).ok());
    EXPECT_EQ(dml_out.view().try_get_i64(0, "affected_rows"_hk).value_or(0), 1);

    // Verify stale `vn` field is GONE and `v == "text"`
    {
        auto mb = client().get_node_payload(cluster_id(), metric_meta_sid);
        ASSERT_TRUE(mb.has_value());
        EXPECT_EQ(mb->view().try_get_str(0, "v"_hk).value_or(""), "text");
        EXPECT_FALSE(mb->view().try_get_f64(0, "vn"_hk).has_value())
            << "Stale numeric mirror `vn` must be dropped when value changes to non-numeric";
    }
    // Verify PropertyIndex updated atomically (old numeric 90..110 & "100" gone, new "text" hits)
    {
        morphekvg::PropertyQuery pq_num;
        pq_num.attr = "dml_metric";
        pq_num.op = morphekvg::PropertyOp::Between;
        pq_num.num_min = 90.0;
        pq_num.num_max = 110.0;
        EXPECT_TRUE(client().scan_property_index(
                        cluster_id(), avu_property_scope(EntityType::DataObject), pq_num, 100)
                        .empty());

        auto ast_new = b::select({"DATA_NAME"})
                           .where(b::col("META_DATA_ATTR_NAME") == "dml_metric" &&
                                  b::col("META_DATA_ATTR_VALUE") == "text")
                           .build_dendron();
        auto names = run_single_col_query(ast_new);
        ASSERT_EQ(names.size(), 1u);
        EXPECT_TRUE(names.count("obj_157.dat") == 1u);
    }

    // 4. Dendron DML REMOVE on Metadata is sibling-safe!
    avu ds1{0, "dml_sib", "shared_v", "u1", "", ""};
    avu ds2{0, "dml_sib", "shared_v", "u2", "", ""};
    ASSERT_TRUE(store_->add_avu_metadata("-d", dml_target, ds1).ok());
    ASSERT_TRUE(store_->add_avu_metadata("-d", dml_target, ds2).ok());

    auto del_meta_ast = b::remove_from("R_META_MAIN")
                            .where(b::col("META_DATA_ATTR_NAME") == "dml_sib" &&
                                   b::col("META_DATA_ATTR_UNITS") == "u1")
                            .build_dendron();
    ASSERT_TRUE(store_->execute_dendron_dml(del_meta_ast, dml_out).ok());
    EXPECT_EQ(dml_out.view().try_get_i64(0, "affected_rows"_hk).value_or(0), 1);

    // u1 unit must be gone, while shared_v and u2 MUST still match!
    {
        auto ast_u1 = b::select({"DATA_NAME"})
                          .where(b::col("META_DATA_ATTR_NAME") == "dml_sib" &&
                                 b::col("META_DATA_ATTR_UNITS") == "u1")
                          .build_dendron();
        EXPECT_TRUE(run_single_col_query(ast_u1).empty());

        auto ast_sv = b::select({"DATA_NAME"})
                          .where(b::col("META_DATA_ATTR_NAME") == "dml_sib" &&
                                 b::col("META_DATA_ATTR_VALUE") == "shared_v")
                          .build_dendron();
        EXPECT_EQ(run_single_col_query(ast_sv).size(), 1u);
    }
}

} // namespace
