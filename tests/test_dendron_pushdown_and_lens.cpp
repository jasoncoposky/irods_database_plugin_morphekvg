#include "irods/morphekvg/catalog_store.hpp"
#include "morphekvg_test_fixture.hpp"

#include "irods/genquery2_builder.hpp"
#include "irods/genquery2_dendron_dialect.hpp"

#include <gtest/gtest.h>

#include <set>
#include <string>
#include <vector>

namespace {

using namespace irods::morphekvg_catalog;
using namespace morphe::literals;
namespace gq2 = irods::experimental::genquery2;
namespace b = irods::experimental::genquery2::builder;

class DendronPushdownTest : public irods::morphekvg_test::MorphekvgCatalogFixture {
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

        // Create two resources
        resource r1;
        r1.name = "fastResc";
        r1.type = "unixfilesystem";
        ASSERT_TRUE(store_->register_resource(r1, resc1_id_).ok());

        resource r2;
        r2.name = "archiveResc";
        r2.type = "unixfilesystem";
        ASSERT_TRUE(store_->register_resource(r2, resc2_id_).ok());

        // Create two collections
        collection ca;
        ca.name = "/tempZone/home/rods/grpA";
        ca.owner_name = "rods";
        ASSERT_TRUE(store_->register_collection(ca, coll_a_id_).ok());

        collection cb;
        cb.name = "/tempZone/home/rods/grpB";
        cb.owner_name = "rods";
        ASSERT_TRUE(store_->register_collection(cb, coll_b_id_).ok());

        // Seed 6 objects with replicas across fastResc / archiveResc & AVUs
        struct Seed {
            std::string coll;
            std::string name;
            int64_t size;
            resc_id_t resc;
            std::string resc_name;
            std::string comment;
            std::string project;
        };
        const std::vector<Seed> seeds = {
            {"/tempZone/home/rods/grpA", "alpha.txt", 100, resc1_id_, "fastResc", "important", "P1"},
            {"/tempZone/home/rods/grpA", "beta.txt",  300, resc1_id_, "fastResc", "",          "P1"},
            {"/tempZone/home/rods/grpA", "gamma.log", 200, resc2_id_, "archiveResc", "logs",  "P2"},
            {"/tempZone/home/rods/grpB", "delta.txt", 500, resc1_id_, "fastResc", "important", "P1"},
            {"/tempZone/home/rods/grpB", "eps.bin",   400, resc2_id_, "archiveResc", "",      "P2"},
            {"/tempZone/home/rods/grpB", "zeta.txt",  600, resc2_id_, "archiveResc", "final", "P3"},
        };

        for (const auto& s : seeds) {
            data_object d;
            d.name = s.name;
            d.coll_name = s.coll;
            d.owner_name = "rods";
            d.size = static_cast<uint64_t>(s.size);
            d.comments = s.comment;

            replica r;
            r.replica_number = 0;
            r.resource_id = s.resc;
            r.physical_path = "/vault/" + s.name;
            r.resc_hier = s.resc_name;
            r.size = s.size;
            r.status = "1";

            data_id_t did = 0;
            ASSERT_TRUE(store_->register_data_object(d, did, &r).ok());

            avu m;
            m.attribute = "project";
            m.value = s.project;
            ASSERT_TRUE(store_->add_avu_metadata("-d", s.coll + "/" + s.name, m).ok());
        }
    }

    void TearDown() override {
        store_.reset();
        MorphekvgCatalogFixture::TearDown();
    }

    resc_id_t resc1_id_ = 0;
    resc_id_t resc2_id_ = 0;
    coll_id_t coll_a_id_ = 0;
    coll_id_t coll_b_id_ = 0;
    std::unique_ptr<CatalogStore> store_;
};

TEST_F(DendronPushdownTest, MultiHopJoinReplicaResourceAndMetadata) {
    // DataObject -> Replica -> Resource
    auto ast = b::select({"DATA_NAME", "RESC_NAME", "DATA_SIZE"})
                   .where(b::col("RESC_NAME") == "fastResc" &&
                          b::col("DATA_SIZE") >= "200")
                   .order_by("DATA_SIZE", true)
                   .build_dendron();

    ResultSet rs;
    ASSERT_TRUE(store_->execute_dendron_query_to_resultset(ast, rs).ok());
    ASSERT_EQ(rs.row_count(), 2u);
    EXPECT_EQ(rs.get_field(0, "DATA_NAME"), "beta.txt");
    EXPECT_EQ(rs.get_field(0, "RESC_NAME"), "fastResc");
    EXPECT_EQ(rs.get_field(0, "DATA_SIZE"), "300");
    EXPECT_EQ(rs.get_field(1, "DATA_NAME"), "delta.txt");
    EXPECT_EQ(rs.get_field(1, "DATA_SIZE"), "500");

    // Multi-hop DataObject -> Metadata projection
    auto mast = b::select({"DATA_NAME", "META_DATA_ATTR_VALUE"})
                    .where(b::col("META_DATA_ATTR_NAME") == "project" &&
                           b::col("META_DATA_ATTR_VALUE") == "P2")
                    .order_by("DATA_NAME", true)
                    .build_dendron();
    ASSERT_TRUE(store_->execute_dendron_query_to_resultset(mast, rs).ok());
    ASSERT_EQ(rs.row_count(), 2u);
    EXPECT_EQ(rs.get_field(0, 0), "eps.bin");
    EXPECT_EQ(rs.get_field(0, 1), "P2");
    EXPECT_EQ(rs.get_field(1, 0), "gamma.log");
}

TEST_F(DendronPushdownTest, ComplexPredicatesInBetweenLikeNotIsNull) {
    // (DATA_NAME LIKE '%.txt' AND DATA_SIZE BETWEEN 200 AND 550) OR DATA_NAME IN ('gamma.log')
    auto ast = b::select({"DATA_NAME"})
                   .where((b::col("DATA_NAME").like("%.txt") &&
                           b::col("DATA_SIZE").between("200", "550")).group() ||
                          b::col("DATA_NAME").in({"gamma.log"}))
                   .order_by("DATA_NAME", true)
                   .build_dendron();

    ResultSet rs;
    ASSERT_TRUE(store_->execute_dendron_query_to_resultset(ast, rs).ok());
    ASSERT_EQ(rs.row_count(), 3u);
    EXPECT_EQ(rs.get_field(0, 0), "beta.txt");
    EXPECT_EQ(rs.get_field(1, 0), "delta.txt");
    EXPECT_EQ(rs.get_field(2, 0), "gamma.log");

    // NOT LIKE + empty DATA_COMMENTS
    auto ast2 = b::select({"DATA_NAME"})
                    .where((!b::col("DATA_NAME").like("%.log")) &&
                           b::col("DATA_COMMENTS") == "")
                    .order_by("DATA_NAME", true)
                    .build_dendron();
    ASSERT_TRUE(store_->execute_dendron_query_to_resultset(ast2, rs).ok());
    ASSERT_EQ(rs.row_count(), 2u);
    EXPECT_EQ(rs.get_field(0, 0), "beta.txt");
    EXPECT_EQ(rs.get_field(1, 0), "eps.bin");

    // IS NOT NULL on DATA_NAME (all 6 objects)
    auto ast3 = b::select({"DATA_NAME"})
                    .where(b::col("DATA_NAME").is_not_null())
                    .build_dendron();
    ASSERT_TRUE(store_->execute_dendron_query_to_resultset(ast3, rs).ok());
    EXPECT_EQ(rs.row_count(), 6u);
}

TEST_F(DendronPushdownTest, AggregatesGroupByOrderByDistinctLimitOffsetAndConcat) {
    // GROUP BY COLL_NAME with COUNT, SUM, MIN, MAX
    auto agg_ast = b::select({"COLL_NAME"})
                       .project(b::count("DATA_NAME"))
                       .project(b::sum("DATA_SIZE"))
                       .project(b::min("DATA_SIZE"))
                       .project(b::max("DATA_SIZE"))
                       .group_by({"COLL_NAME"})
                       .order_by("COLL_NAME", true)
                       .build_dendron();

    ResultSet rs;
    ASSERT_TRUE(store_->execute_dendron_query_to_resultset(agg_ast, rs).ok());
    ASSERT_EQ(rs.row_count(), 2u);

    EXPECT_EQ(rs.get_field(0, 0), "/tempZone/home/rods/grpA");
    EXPECT_EQ(rs.get_field(0, 1), "3");
    EXPECT_EQ(rs.get_field(0, 2), "600");
    EXPECT_EQ(rs.get_field(0, 3), "100");
    EXPECT_EQ(rs.get_field(0, 4), "300");

    EXPECT_EQ(rs.get_field(1, 0), "/tempZone/home/rods/grpB");
    EXPECT_EQ(rs.get_field(1, 1), "3");
    EXPECT_EQ(rs.get_field(1, 2), "1500");
    EXPECT_EQ(rs.get_field(1, 3), "400");
    EXPECT_EQ(rs.get_field(1, 4), "600");

    // DISTINCT + ORDER BY DESC (fastResc, demoResc from bootstrap, archiveResc)
    auto dist_ast = b::select({"RESC_NAME"})
                        .distinct(true)
                        .order_by("RESC_NAME", false)
                        .build_dendron();
    ASSERT_TRUE(store_->execute_dendron_query_to_resultset(dist_ast, rs).ok());
    ASSERT_EQ(rs.row_count(), 3u);
    EXPECT_EQ(rs.get_field(0, 0), "fastResc");
    EXPECT_EQ(rs.get_field(1, 0), "demoResc");
    EXPECT_EQ(rs.get_field(2, 0), "archiveResc");

    // DISTINCT over joined DataObject -> Replica -> Resource (only resources with replicas: fastResc, archiveResc)
    auto dist_data_resc = b::select({"DATA_RESC_NAME"})
                              .distinct(true)
                              .where(b::col("DATA_SIZE") > "0")
                              .order_by("DATA_RESC_NAME", false)
                              .build_dendron();
    ASSERT_TRUE(store_->execute_dendron_query_to_resultset(dist_data_resc, rs).ok());
    ASSERT_EQ(rs.row_count(), 2u);
    EXPECT_EQ(rs.get_field(0, 0), "fastResc");
    EXPECT_EQ(rs.get_field(1, 0), "archiveResc");

    // LIMIT 2 OFFSET 2 on sorted DATA_NAME -> alpha, beta, delta, eps, gamma, zeta -> delta.txt, eps.bin
    auto page_ast = b::select({"DATA_NAME"})
                        .order_by("DATA_NAME", true)
                        .limit(2u, 2u)
                        .build_dendron();
    ASSERT_TRUE(store_->execute_dendron_query_to_resultset(page_ast, rs).ok());
    ASSERT_EQ(rs.row_count(), 2u);
    EXPECT_EQ(rs.get_field(0, 0), "delta.txt");
    EXPECT_EQ(rs.get_field(1, 0), "eps.bin");

    // Fast-path CONCAT(COLL_NAME, '/', DATA_NAME) -> DataObject.fp (zero-copy!)
    gq2::function concat_fast_fn{
        "CONCAT",
        {gq2::column{"COLL_NAME"}, std::string{"/"}, gq2::column{"DATA_NAME"}},
    };
    auto cf_ast = b::select(concat_fast_fn)
                      .where(b::col("DATA_NAME") == "alpha.txt")
                      .build_dendron();
    ASSERT_TRUE(store_->execute_dendron_query_to_resultset(cf_ast, rs).ok());
    ASSERT_EQ(rs.row_count(), 1u);
    EXPECT_EQ(rs.get_field(0, 0), "/tempZone/home/rods/grpA/alpha.txt");

    // General post-CONCAT: CONCAT('file=', DATA_NAME, '@', RESC_NAME)
    gq2::function concat_gen_fn{
        "CONCAT",
        {std::string{"file="}, gq2::column{"DATA_NAME"}, std::string{"@"}, gq2::column{"RESC_NAME"}},
    };
    auto cg_ast = b::select(concat_gen_fn)
                      .where(b::col("DATA_NAME") == "zeta.txt")
                      .build_dendron();
    ASSERT_TRUE(store_->execute_dendron_query_to_resultset(cg_ast, rs).ok());
    ASSERT_EQ(rs.row_count(), 1u);
    EXPECT_EQ(rs.get_field(0, 0), "file=zeta.txt@archiveResc");
}

#ifdef MORPHEKVG_PLUGIN_ENABLE_Z3
TEST_F(DendronPushdownTest, Z3UnsatShortCircuitsWithZeroRpcs) {
    auto ast = b::select({"DATA_NAME"})
                   .where(b::col("DATA_SIZE") > "1000" &&
                          b::col("DATA_SIZE") < "500")
                   .build_dendron();

    CatalogStore::reset_caches();
    store_->reset_rpc_count();

    morphe::Buffer out_buf;
    ASSERT_TRUE(store_->execute_dendron_query(ast, nullptr, out_buf).ok());
    EXPECT_EQ(store_->rpc_count(), 0u);

    ResultSet rs;
    rs.bind_buffer(std::move(out_buf));
    EXPECT_EQ(rs.row_count(), 0u);
}
#endif

TEST_F(DendronPushdownTest, NonAdminAclFilteringAndQueryCacheInvalidation) {
    user viewer;
    viewer.name = "viewer";
    viewer.zone = "tempZone";
    viewer.type = "rodsuser";
    user_id_t viewer_id = 0;
    ASSERT_TRUE(store_->register_user(viewer, viewer_id).ok());

    // Grant viewer read_object ONLY on alpha.txt and delta.txt
    ASSERT_TRUE(store_->set_access("viewer", "tempZone", "/tempZone/home/rods/grpA/alpha.txt", "read_object", false).ok());
    ASSERT_TRUE(store_->set_access("viewer", "tempZone", "/tempZone/home/rods/grpB/delta.txt", "read_object", false).ok());

    gq2::options user_opts{};
    user_opts.admin_mode = false;
    user_opts.user_name = "viewer";
    user_opts.user_zone = "tempZone";

    auto ast = b::select({"DATA_NAME"})
                   .order_by("DATA_NAME", true)
                   .build_dendron();

    ResultSet rs;
    ASSERT_TRUE(store_->execute_dendron_query_to_resultset(ast, rs, &user_opts).ok());
    ASSERT_EQ(rs.row_count(), 2u);
    EXPECT_EQ(rs.get_field(0, 0), "alpha.txt");
    EXPECT_EQ(rs.get_field(1, 0), "delta.txt");

    // Repeated identical query hits thread-local cache (0 RPCs)
    store_->reset_rpc_count();
    ASSERT_TRUE(store_->execute_dendron_query_to_resultset(ast, rs, &user_opts).ok());
    EXPECT_EQ(store_->rpc_count(), 0u);
    ASSERT_EQ(rs.row_count(), 2u);

    // Granting another file bumps write_generation and invalidates query cache automatically
    ASSERT_TRUE(store_->set_access("viewer", "tempZone", "/tempZone/home/rods/grpB/zeta.txt", "read_object", false).ok());
    ASSERT_TRUE(store_->execute_dendron_query_to_resultset(ast, rs, &user_opts).ok());
    ASSERT_EQ(rs.row_count(), 3u);
    EXPECT_EQ(rs.get_field(2, 0), "zeta.txt");
}

} // namespace
