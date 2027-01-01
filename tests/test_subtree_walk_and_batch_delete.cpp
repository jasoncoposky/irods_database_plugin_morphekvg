#include "irods/morphekvg/catalog_store.hpp"
#include "morphekvg_test_fixture.hpp"

#include "irods/genquery2_builder.hpp"
#include "irods/genquery2_dendron_dialect.hpp"

#include <gtest/gtest.h>

#include <iostream>
#include <set>
#include <string>
#include <vector>

namespace {

using namespace irods::morphekvg_catalog;
using namespace morphe::literals;
namespace gq2 = irods::experimental::genquery2;
namespace b = irods::experimental::genquery2::builder;

class SubtreeWalkAndBatchDeleteTest : public irods::morphekvg_test::MorphekvgCatalogFixture {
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

        snowflake_id_t resc_sid = 0;
        ASSERT_TRUE(store_->resolve_resource_name("demoResc", resc_sid).ok());
        auto rb = client().get_node_payload(cluster_id(), resc_sid);
        ASSERT_TRUE(rb.has_value());
        resc_id_ = static_cast<resc_id_t>(rb->view().try_get_i64(0, "id"_hk).value_or(0));

        // Seed sibling `/tempZone/home2` (must NEVER leak into `/tempZone/home` subtree queries or delete!)
        collection sib;
        sib.name = "/tempZone/home2";
        sib.owner_name = "rods";
        coll_id_t sib_id = 0;
        ASSERT_TRUE(store_->register_collection(sib, sib_id).ok());

        data_object sib_obj;
        sib_obj.name = "keep_me.dat";
        sib_obj.coll_name = "/tempZone/home2";
        sib_obj.owner_name = "rods";
        sib_obj.size = 777;
        replica sib_r;
        sib_r.replica_number = 0;
        sib_r.resource_id = resc_id_;
        sib_r.physical_path = "/vault/keep_me.dat";
        sib_r.resc_hier = "demoResc";
        sib_r.size = 777;
        data_id_t sib_did = 0;
        ASSERT_TRUE(store_->register_data_object(sib_obj, sib_did, &sib_r).ok());

        avu sib_avu;
        sib_avu.attribute = "subtree_tag";
        sib_avu.value = "999";
        ASSERT_TRUE(store_->add_avu_metadata("-d", "/tempZone/home2/keep_me.dat", sib_avu).ok());

        // Seed a 3-level nested directory tree under `/tempZone/home/tree`:
        //   level 0: /tempZone/home/tree (1 coll)
        //   level 1: /tempZone/home/tree/dir_{0..3} (4 colls)
        //   level 2: /tempZone/home/tree/dir_{0..3}/leaf_{0..4} (20 colls)
        //   Total collections in tree = 1 + 4 + 20 = 25
        //   200 data objects (10 per leaf collection), each with 1 replica + 1 numeric AVU
        const std::string root = "/tempZone/home/tree";
        collection root_c;
        root_c.name = root;
        root_c.owner_name = "rods";
        coll_id_t cid = 0;
        ASSERT_TRUE(store_->register_collection(root_c, cid).ok());

        avu root_avu;
        root_avu.attribute = "tree_marker";
        root_avu.value = "1";
        ASSERT_TRUE(store_->add_avu_metadata("-C", root, root_avu).ok());

        int obj_seq = 0;
        for (int d1 = 0; d1 < 4; ++d1) {
            const std::string p1 = root + "/dir_" + std::to_string(d1);
            collection c1;
            c1.name = p1;
            c1.owner_name = "rods";
            ASSERT_TRUE(store_->register_collection(c1, cid).ok());

            for (int d2 = 0; d2 < 5; ++d2) {
                const std::string p2 = p1 + "/leaf_" + std::to_string(d2);
                collection c2;
                c2.name = p2;
                c2.owner_name = "rods";
                ASSERT_TRUE(store_->register_collection(c2, cid).ok());

                for (int f = 0; f < 10; ++f) {
                    data_object dobj;
                    dobj.name = "f_" + std::to_string(obj_seq) + ".bin";
                    dobj.coll_name = p2;
                    dobj.owner_name = "rods";
                    dobj.size = static_cast<uint64_t>(512 + obj_seq);

                    replica r;
                    r.replica_number = 0;
                    r.resource_id = resc_id_;
                    r.physical_path = "/vault/f_" + std::to_string(obj_seq) + ".bin";
                    r.resc_hier = "demoResc";
                    r.size = static_cast<int64_t>(dobj.size);
                    r.status = "1";

                    data_id_t did = 0;
                    ASSERT_TRUE(store_->register_data_object(dobj, did, &r, true).ok());

                    avu a;
                    a.attribute = "subtree_tag";
                    a.value = std::to_string(obj_seq);
                    a.units = "bytes";
                    ASSERT_TRUE(store_->add_avu_metadata("-d", p2 + "/" + dobj.name, a).ok());
                    ++obj_seq;
                }
            }
        }
        ASSERT_EQ(obj_seq, 200);
    }

    void TearDown() override {
        store_.reset();
        MorphekvgCatalogFixture::TearDown();
    }

    resc_id_t resc_id_ = 0;
    std::unique_ptr<CatalogStore> store_;
};

TEST_F(SubtreeWalkAndBatchDeleteTest, RecursiveIlsRIsSingleRpcAndExcludesSibling) {
    const std::string root = "/tempZone/home/tree";

    // 1. Recursive Collection query: COLL_NAME = P OR COLL_NAME LIKE 'P/%' -> 25 collections in 1 RPC!
    {
        auto ast = b::select({"COLL_NAME"})
                       .where(b::col("COLL_NAME") == root ||
                              b::col("COLL_NAME").like(root + "/%"))
                       .build_dendron();

        CatalogStore::reset_caches();
        store_->reset_rpc_count();

        ResultSet rs;
        ASSERT_TRUE(store_->execute_dendron_query_to_resultset(ast, rs).ok());
        const uint64_t rpcs = store_->rpc_count();
        EXPECT_EQ(rpcs, 1u) << "ils -r collection subtree walk must complete in 1 RPC";
        EXPECT_EQ(rs.row_count(), 25u);

        for (size_t i = 0; i < rs.row_count(); ++i) {
            const std::string_view cn = rs.get_field(i, 0);
            EXPECT_NE(cn, "/tempZone/home2");
            EXPECT_TRUE(cn == root || cn.starts_with(root + "/")) << "Unexpected coll: " << cn;
        }
    }

    // 2. Recursive DataObject query: COLL_NAME = P OR COLL_NAME LIKE 'P/%' -> 200 objects in 1 RPC!
    {
        auto ast = b::select({"COLL_NAME", "DATA_NAME"})
                       .where(b::col("COLL_NAME") == root ||
                              b::col("COLL_NAME").like(root + "/%"))
                       .build_dendron();

        CatalogStore::reset_caches();
        store_->reset_rpc_count();

        ResultSet rs;
        ASSERT_TRUE(store_->execute_dendron_query_to_resultset(ast, rs).ok());
        const uint64_t rpcs = store_->rpc_count();
        EXPECT_EQ(rpcs, 1u) << "ils -r data object subtree walk must complete in 1 RPC";
        EXPECT_EQ(rs.row_count(), 200u);

        for (size_t i = 0; i < rs.row_count(); ++i) {
            EXPECT_NE(rs.get_field(i, 0), "/tempZone/home2");
            EXPECT_NE(rs.get_field(i, 1), "keep_me.dat");
        }
    }

    // 3. Also test `/tempZone/home` subtree specifically excludes `/tempZone/home2`!
    {
        const std::string home = "/tempZone/home";
        auto ast = b::select({"COLL_NAME"})
                       .where(b::col("COLL_NAME") == home ||
                              b::col("COLL_NAME").like(home + "/%"))
                       .build_dendron();

        CatalogStore::reset_caches();
        store_->reset_rpc_count();

        ResultSet rs;
        ASSERT_TRUE(store_->execute_dendron_query_to_resultset(ast, rs).ok());
        EXPECT_EQ(store_->rpc_count(), 1u);
        // home + rods + public + 25 tree colls = 28 (NOT home2!)
        EXPECT_EQ(rs.row_count(), 28u);
        for (size_t i = 0; i < rs.row_count(); ++i) {
            EXPECT_NE(rs.get_field(i, 0), "/tempZone/home2");
        }
    }
}

TEST_F(SubtreeWalkAndBatchDeleteTest, BatchedSubtreeDeleteIrmRfHasLowRpcsAndZeroLeaks) {
    const std::string root = "/tempZone/home/tree";

    CatalogStore::reset_caches();
    store_->reset_rpc_count();

    size_t del_objs = 0;
    size_t del_colls = 0;
    ASSERT_TRUE(store_->delete_collection_subtree_batched(root, &del_objs, &del_colls).ok());
    const uint64_t delete_rpcs = store_->rpc_count();

    EXPECT_EQ(del_objs, 200u);
    EXPECT_EQ(del_colls, 25u);
    // Must be batched (<< 200 RPCs; typically ~12-25 RPCs total for 200 objects + 200 replicas + 201 AVUs + 25 colls)
    EXPECT_LT(delete_rpcs, 40u) << "Batched irm -rf used too many RPCs: " << delete_rpcs;
    std::cout << "[BENCH-CHECK] irm -rf 200 objects + 200 replicas + 201 AVUs + 25 colls completed in "
              << delete_rpcs << " RPCs\n";

    // Verify 0 leaked tree collections, data objects, replicas, AVUs, or PropertyIndex entries!
    EXPECT_TRUE(client().get_prefix_entries(cluster_id(), "idx:Collection:path:" + root).empty());
    EXPECT_TRUE(client().get_prefix_entries(cluster_id(), "idx:DataObject:pn:" + root + "/").empty());
    EXPECT_TRUE(client().get_prefix_entries(cluster_id(), "idx:DataObject:path:" + root + "/").empty());

    // Only sibling `/tempZone/home2/keep_me.dat` should remain in DataObject, Replica, and Metadata indexes!
    EXPECT_EQ(client().get_prefix_entries(cluster_id(), index_key_type_prefix(EntityType::DataObject)).size(), 1u);
    EXPECT_EQ(client().get_prefix_entries(cluster_id(), index_key_type_prefix(EntityType::Replica)).size(), 1u);
    EXPECT_EQ(client().get_prefix_entries(cluster_id(), index_key_type_prefix(EntityType::Metadata)).size(), 1u);

    // PropertyIndex must have ZERO leaked entries from the deleted subtree (only keep_me.dat with value 999)
    morphekvg::PropertyQuery pq;
    pq.attr = "subtree_tag";
    pq.op = morphekvg::PropertyOp::Between;
    pq.num_min = 0.0;
    pq.num_max = 1000.0;
    auto pidx_hits = client().scan_property_index(
        cluster_id(), avu_property_scope(EntityType::DataObject), pq, 1000);
    EXPECT_EQ(pidx_hits.size(), 1u);

    // Collection PropertyIndex for `tree_marker` must be 100% empty
    morphekvg::PropertyQuery cpq;
    cpq.attr = "tree_marker";
    cpq.op = morphekvg::PropertyOp::Eq;
    cpq.val = "1";
    EXPECT_TRUE(client().scan_property_index(
                    cluster_id(), avu_property_scope(EntityType::Collection), cpq, 100)
                    .empty());

    // Sibling `/tempZone/home2/keep_me.dat` is completely intact
    snowflake_id_t sib_sid = 0;
    EntityType sib_type = EntityType::Collection;
    ASSERT_TRUE(store_->resolve_path("/tempZone/home2/keep_me.dat", sib_sid, sib_type).ok());
    EXPECT_EQ(sib_type, EntityType::DataObject);
}

TEST_F(SubtreeWalkAndBatchDeleteTest, BatchedDeleteOfHomePreservesHome2AndCleansLogicalQuota) {
    // Attach logical quotas to both `/tempZone/home` and `/tempZone/home2`
    ASSERT_TRUE(store_->set_logical_quota("/tempZone/home", 500000).ok());
    ASSERT_TRUE(store_->set_logical_quota("/tempZone/home2", 100000).ok());

    size_t del_objs = 0;
    size_t del_colls = 0;
    ASSERT_TRUE(store_->delete_collection_subtree_batched("/tempZone/home", &del_objs, &del_colls).ok());
    EXPECT_EQ(del_objs, 200u);
    // home + rods + public + 25 tree colls = 28 collections deleted
    EXPECT_EQ(del_colls, 28u);

    // `/tempZone/home` and its logical quota MUST be gone
    snowflake_id_t sid = 0;
    EntityType et = EntityType::DataObject;
    EXPECT_FALSE(store_->resolve_path("/tempZone/home", sid, et).ok());
    int64_t usage = 0, limit = 0;
    EXPECT_EQ(store_->check_logical_quota("/tempZone/home", usage, limit).code(), CAT_NO_ROWS_FOUND);

    // Sibling `/tempZone/home2`, its file, its AVU PropertyIndex, and its logical quota MUST be intact!
    ASSERT_TRUE(store_->resolve_path("/tempZone/home2", sid, et).ok());
    EXPECT_EQ(et, EntityType::Collection);
    ASSERT_TRUE(store_->resolve_path("/tempZone/home2/keep_me.dat", sid, et).ok());
    EXPECT_EQ(et, EntityType::DataObject);

    ASSERT_TRUE(store_->check_logical_quota("/tempZone/home2", usage, limit).ok());
    EXPECT_EQ(limit, 100000);
    EXPECT_EQ(usage, 777);

    morphekvg::PropertyQuery pq;
    pq.attr = "subtree_tag";
    pq.op = morphekvg::PropertyOp::Eq;
    pq.val = "999";
    EXPECT_EQ(client().scan_property_index(
                  cluster_id(), avu_property_scope(EntityType::DataObject), pq, 100)
                  .size(),
              1u);
}

} // namespace
