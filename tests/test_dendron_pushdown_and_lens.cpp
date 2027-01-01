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

TEST_F(DendronPushdownTest, NonAdminAclFilteringAggregatesDistinctAndRemoteAdmin) {
    user viewer;
    viewer.name = "viewer";
    viewer.zone = "tempZone";
    viewer.type = "rodsuser";
    user_id_t viewer_id = 0;
    ASSERT_TRUE(store_->register_user(viewer, viewer_id).ok());

    // Register a remote rodsadmin — must NEVER bypass local ACLs!
    zone rz;
    rz.name = "remoteZone";
    rz.type = "remote";
    ASSERT_TRUE(store_->register_zone(rz).ok());

    user remote_admin;
    remote_admin.name = "radm";
    remote_admin.zone = "remoteZone";
    remote_admin.type = "rodsadmin";
    user_id_t remote_admin_id = 0;
    ASSERT_TRUE(store_->register_user(remote_admin, remote_admin_id).ok());

    // Add duplicate-named objects across 3 collections to verify DISTINCT + ACL + pagination
    collection cc;
    cc.name = "/tempZone/home/rods/grpC";
    cc.owner_name = "rods";
    coll_id_t coll_c_id = 0;
    ASSERT_TRUE(store_->register_collection(cc, coll_c_id).ok());

    auto add_dup = [&](const std::string& coll, int64_t sz) {
        data_object d;
        d.name = "dup.txt";
        d.coll_name = coll;
        d.owner_name = "rods";
        d.size = static_cast<uint64_t>(sz);
        replica r;
        r.replica_number = 0;
        r.resource_id = resc1_id_;
        r.physical_path = "/vault/" + coll + "/dup.txt";
        r.resc_hier = "fastResc";
        r.size = sz;
        r.status = "1";
        data_id_t did = 0;
        ASSERT_TRUE(store_->register_data_object(d, did, &r).ok());
    };
    add_dup("/tempZone/home/rods/grpA", 50);  // allowed
    add_dup("/tempZone/home/rods/grpB", 999); // denied
    add_dup("/tempZone/home/rods/grpC", 150); // allowed

    // Grant viewer read_object ONLY on grpA/alpha.txt (100), grpA/dup.txt (50), grpC/dup.txt (150),
    // and grpB/delta.txt (500)
    ASSERT_TRUE(store_->set_access("viewer", "tempZone", "/tempZone/home/rods/grpA/alpha.txt", "read_object", false).ok());
    ASSERT_TRUE(store_->set_access("viewer", "tempZone", "/tempZone/home/rods/grpA/dup.txt", "read_object", false).ok());
    ASSERT_TRUE(store_->set_access("viewer", "tempZone", "/tempZone/home/rods/grpC/dup.txt", "read_object", false).ok());
    ASSERT_TRUE(store_->set_access("viewer", "tempZone", "/tempZone/home/rods/grpB/delta.txt", "read_object", false).ok());

    // 1. Empty user_name with admin_mode=false MUST fail closed
    {
        gq2::options empty_opts{};
        empty_opts.admin_mode = false;
        empty_opts.user_name = "";
        empty_opts.user_zone = "tempZone";

        auto ast = b::select({"DATA_NAME"}).build_dendron();
        ResultSet rs;
        auto err = store_->execute_dendron_query_to_resultset(ast, rs, &empty_opts);
        EXPECT_FALSE(err.ok());
        EXPECT_EQ(err.code(), CAT_INSUFFICIENT_PRIVILEGE_LEVEL);
    }

    gq2::options user_opts{};
    user_opts.admin_mode = false;
    user_opts.user_name = "viewer";
    user_opts.user_zone = "tempZone";

    // 2. Non-admin SELECT DISTINCT DATA_NAME with ORDER BY + OFFSET/LIMIT:
    //    Permitted names: alpha.txt, delta.txt, dup.txt (x2) -> distinct: [alpha.txt, delta.txt, dup.txt]
    {
        auto dist_ast = b::select({"DATA_NAME"})
                            .distinct(true)
                            .order_by("DATA_NAME", true)
                            .build_dendron();
        ResultSet rs;
        ASSERT_TRUE(store_->execute_dendron_query_to_resultset(dist_ast, rs, &user_opts).ok());
        ASSERT_EQ(rs.row_count(), 3u);
        EXPECT_EQ(rs.get_field(0, 0), "alpha.txt");
        EXPECT_EQ(rs.get_field(1, 0), "delta.txt");
        EXPECT_EQ(rs.get_field(2, 0), "dup.txt");

        // Pagination over DISTINCT permitted rows: LIMIT 2 OFFSET 1 -> [delta.txt, dup.txt]
        auto page_ast = b::select({"DATA_NAME"})
                            .distinct(true)
                            .order_by("DATA_NAME", true)
                            .limit(2u, 1u)
                            .build_dendron();
        ASSERT_TRUE(store_->execute_dendron_query_to_resultset(page_ast, rs, &user_opts).ok());
        ASSERT_EQ(rs.row_count(), 2u);
        EXPECT_EQ(rs.get_field(0, 0), "delta.txt");
        EXPECT_EQ(rs.get_field(1, 0), "dup.txt");
    }

    // 3. Non-admin ungrouped COUNT & SUM: must count/sum ONLY the 4 permitted rows (100+50+150+500 = 800)!
    {
        auto agg_ast = b::select(b::count("DATA_NAME"))
                           .project(b::sum("DATA_SIZE"))
                           .build_dendron();
        ResultSet rs;
        ASSERT_TRUE(store_->execute_dendron_query_to_resultset(agg_ast, rs, &user_opts).ok());
        ASSERT_EQ(rs.row_count(), 1u);
        EXPECT_EQ(rs.get_field(0, 0), "4");
        EXPECT_EQ(rs.get_field(0, 1), "800");
    }

    // 4. Non-admin GROUP BY COLL_NAME with COUNT, SUM, MIN, MAX:
    //    grpA: 2 objs (100, 50) -> count=2, sum=150, min=50, max=100
    //    grpB: 1 obj  (500)     -> count=1, sum=500, min=500, max=500
    //    grpC: 1 obj  (150)     -> count=1, sum=150, min=150, max=150
    {
        auto grp_ast = b::select({"COLL_NAME"})
                           .project(b::count("DATA_NAME"))
                           .project(b::sum("DATA_SIZE"))
                           .project(b::min("DATA_SIZE"))
                           .project(b::max("DATA_SIZE"))
                           .group_by({"COLL_NAME"})
                           .order_by("COLL_NAME", true)
                           .build_dendron();
        ResultSet rs;
        ASSERT_TRUE(store_->execute_dendron_query_to_resultset(grp_ast, rs, &user_opts).ok());
        ASSERT_EQ(rs.row_count(), 3u);

        EXPECT_EQ(rs.get_field(0, 0), "/tempZone/home/rods/grpA");
        EXPECT_EQ(rs.get_field(0, 1), "2");
        EXPECT_EQ(rs.get_field(0, 2), "150");
        EXPECT_EQ(rs.get_field(0, 3), "50");
        EXPECT_EQ(rs.get_field(0, 4), "100");

        EXPECT_EQ(rs.get_field(1, 0), "/tempZone/home/rods/grpB");
        EXPECT_EQ(rs.get_field(1, 1), "1");
        EXPECT_EQ(rs.get_field(1, 2), "500");
        EXPECT_EQ(rs.get_field(1, 3), "500");
        EXPECT_EQ(rs.get_field(1, 4), "500");

        EXPECT_EQ(rs.get_field(2, 0), "/tempZone/home/rods/grpC");
        EXPECT_EQ(rs.get_field(2, 1), "1");
        EXPECT_EQ(rs.get_field(2, 2), "150");
    }

    // 5. Remote rodsadmin MUST NOT bypass local ACL checks or Dendron queries!
    {
        const snowflake_id_t radm_sid = store_->resolve_user("radm", "remoteZone");
        ASSERT_NE(radm_sid, 0u);
        snowflake_id_t alpha_sid = 0;
        EntityType alpha_et = EntityType::Collection;
        ASSERT_TRUE(store_->resolve_path("/tempZone/home/rods/grpA/alpha.txt", alpha_sid, alpha_et).ok());

        bool allowed = true;
        ASSERT_TRUE(store_->check_permission(radm_sid, alpha_sid, "read_object", allowed).ok());
        EXPECT_FALSE(allowed) << "Remote rodsadmin must not bypass local ACLs";

        gq2::options radm_opts{};
        radm_opts.admin_mode = false;
        radm_opts.user_name = "radm";
        radm_opts.user_zone = "remoteZone";

        auto ast = b::select({"DATA_NAME"}).order_by("DATA_NAME", true).build_dendron();
        ResultSet rs;
        ASSERT_TRUE(store_->execute_dendron_query_to_resultset(ast, rs, &radm_opts).ok());
        EXPECT_EQ(rs.row_count(), 0u);

        // Explicitly granting access to remote admin allows ONLY that object
        ASSERT_TRUE(store_->set_access("radm", "remoteZone", "/tempZone/home/rods/grpA/alpha.txt", "read_object", false).ok());
        ASSERT_TRUE(store_->check_permission(radm_sid, alpha_sid, "read_object", allowed).ok());
        EXPECT_TRUE(allowed);

        ASSERT_TRUE(store_->execute_dendron_query_to_resultset(ast, rs, &radm_opts).ok());
        ASSERT_EQ(rs.row_count(), 1u);
        EXPECT_EQ(rs.get_field(0, 0), "alpha.txt");
    }
}

TEST_F(DendronPushdownTest, CrossStoreVisibilityAndImmediateAclRevocation) {
    user viewer;
    viewer.name = "xviewer";
    viewer.zone = "tempZone";
    viewer.type = "rodsuser";
    user_id_t vid = 0;
    ASSERT_TRUE(store_->register_user(viewer, vid).ok());
    ASSERT_TRUE(store_->set_access("xviewer", "tempZone", "/tempZone/home/rods/grpA/alpha.txt", "read_object", false).ok());
    ASSERT_TRUE(store_->set_access("xviewer", "tempZone", "/tempZone/home/rods/grpB/delta.txt", "read_object", false).ok());

    // Open a completely independent second CatalogStore connected to the same server
    CatalogConfig cfg_b;
    cfg_b.endpoints = {server().endpoint()};
    cfg_b.local_cluster_id = static_cast<uint16_t>(cluster_id());
    cfg_b.local_zone_name = "tempZone";
    CatalogStore store_b(std::move(cfg_b));
    ASSERT_TRUE(store_b.connect().ok());

    gq2::options viewer_opts{};
    viewer_opts.admin_mode = false;
    viewer_opts.user_name = "xviewer";
    viewer_opts.user_zone = "tempZone";

    auto data_ast = b::select({"DATA_NAME", "DATA_COMMENTS"})
                        .order_by("DATA_NAME", true)
                        .build_dendron();

    // Store A sees alpha.txt ("important") and delta.txt ("important")
    ResultSet rs_a;
    ASSERT_TRUE(store_->execute_dendron_query_to_resultset(data_ast, rs_a, &viewer_opts).ok());
    ASSERT_EQ(rs_a.row_count(), 2u);
    EXPECT_EQ(rs_a.get_field(0, 0), "alpha.txt");
    EXPECT_EQ(rs_a.get_field(0, 1), "important");

    // Store B mutates delta.txt comments AND revokes xviewer's ACL on alpha.txt
    auto upd_ast = b::update("R_DATA_MAIN")
                       .set("DATA_COMMENTS", "mutated_by_store_b")
                       .where(b::col("COLL_NAME") == "/tempZone/home/rods/grpB" &&
                              b::col("DATA_NAME") == "delta.txt")
                       .build_dendron();
    morphe::Buffer dml_out;
    ASSERT_TRUE(store_b.execute_dendron_dml(upd_ast, dml_out).ok());
    ASSERT_TRUE(store_b.set_access("xviewer", "tempZone", "/tempZone/home/rods/grpA/alpha.txt", "null", false).ok());

    // Store A MUST immediately observe both the data update and the ACL revocation (no stale cache!)
    ASSERT_TRUE(store_->execute_dendron_query_to_resultset(data_ast, rs_a, &viewer_opts).ok());
    ASSERT_EQ(rs_a.row_count(), 1u);
    EXPECT_EQ(rs_a.get_field(0, 0), "delta.txt");
    EXPECT_EQ(rs_a.get_field(0, 1), "mutated_by_store_b");
}

TEST_F(DendronPushdownTest, DistinctGeneralConcatQueriesDoNotCollideInCache) {
    // Test with opt-in local cache enabled to verify build_query_cache_key distinguishes CONCAT specs
    CatalogConfig cfg_cached;
    cfg_cached.endpoints = {server().endpoint()};
    cfg_cached.local_cluster_id = static_cast<uint16_t>(cluster_id());
    cfg_cached.local_zone_name = "tempZone";
    cfg_cached.enable_local_cache = true;
    CatalogStore cached_store(std::move(cfg_cached));
    ASSERT_TRUE(cached_store.connect().ok());

    gq2::function concat_a{"CONCAT", {std::string{"A:"}, gq2::column{"DATA_NAME"}}};
    gq2::function concat_b{"CONCAT", {std::string{"B:"}, gq2::column{"DATA_NAME"}}};

    auto ast_a = b::select(concat_a).where(b::col("DATA_NAME") == "alpha.txt").build_dendron();
    auto ast_b = b::select(concat_b).where(b::col("DATA_NAME") == "alpha.txt").build_dendron();

    ResultSet rs_a, rs_b;
    ASSERT_TRUE(cached_store.execute_dendron_query_to_resultset(ast_a, rs_a).ok());
    ASSERT_TRUE(cached_store.execute_dendron_query_to_resultset(ast_b, rs_b).ok());

    ASSERT_EQ(rs_a.row_count(), 1u);
    ASSERT_EQ(rs_b.row_count(), 1u);
    EXPECT_EQ(rs_a.get_field(0, 0), "A:alpha.txt");
    EXPECT_EQ(rs_b.get_field(0, 0), "B:alpha.txt");
}

} // namespace
