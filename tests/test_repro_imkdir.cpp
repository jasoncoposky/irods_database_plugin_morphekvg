#include "plugin_test_helpers.hpp"

#include <gtest/gtest.h>

#include <cstring>
#include <string>

namespace {

using namespace irods::morphekvg_catalog;
using namespace irods::morphekvg_test;
namespace gq2 = irods::experimental::genquery2;

class ReproImkdirTest : public MorphekvgPluginTestBase {};

TEST_F(ReproImkdirTest, NestedCollectionCreationInheritanceAndGenQuery2Lookup) {
    ASSERT_TRUE(register_user("alice", "rodsuser").ok());

    // Create parent collection with inheritance enabled
    coll_id_t parent_id = 0;
    ASSERT_TRUE(register_collection("/tempZone/home/rods/project", "rods", &parent_id).ok());

    collInfo_t mod_ci{};
    mod_ci.collId = static_cast<rodsLong_t>(parent_id);
    std::strncpy(mod_ci.collName, "/tempZone/home/rods/project", MAX_NAME_LEN - 1);
    std::strncpy(mod_ci.collInheritance, "1", sizeof(mod_ci.collInheritance) - 1);
    ASSERT_TRUE(call_op(irods::DATABASE_OP_MOD_COLL, &mod_ci).ok());

    // Grant write on parent to alice
    ASSERT_TRUE(call_op(irods::DATABASE_OP_MOD_ACCESS_CONTROL,
                        0,
                        "write",
                        "alice",
                        "tempZone",
                        "/tempZone/home/rods/project")
                    .ok());

    // Simulate `imkdir -p /tempZone/home/rods/project/2026/run01/output`
    const std::vector<std::string> dirs = {
        "/tempZone/home/rods/project/2026",
        "/tempZone/home/rods/project/2026/run01",
        "/tempZone/home/rods/project/2026/run01/output",
    };

    gq2::options admin_opts{};
    admin_opts.admin_mode = true;
    admin_opts.user_name = "rods";
    admin_opts.user_zone = "tempZone";

    for (const auto& dir : dirs) {
        // Check non-existence via GenQuery2 (as rsCollCreate does)
        nlohmann::json pre;
        ASSERT_TRUE(exec_gq2_json("SELECT COLL_ID WHERE COLL_NAME = '" + dir + "'", admin_opts, pre).ok());
        EXPECT_TRUE(pre.empty());

        coll_id_t cid = 0;
        ASSERT_TRUE(register_collection(dir, "rods", &cid).ok());
        EXPECT_GT(cid, 0);

        // Verify immediately discoverable via GenQuery2
        nlohmann::json post;
        ASSERT_TRUE(exec_gq2_json(
                        "SELECT COLL_ID, COLL_NAME, COLL_PARENT_NAME WHERE COLL_NAME = '" + dir + "'",
                        admin_opts,
                        post)
                        .ok());
        ASSERT_EQ(post.size(), 1u);
        EXPECT_EQ(post[0][1], dir);
    }

    // Verify alice can register a data object inside inherited child collection
    rsComm_t alice_comm = make_user_comm("alice");
    ASSERT_TRUE(register_data_object("/tempZone/home/rods/project/2026/run01/output/result.dat",
                                     256,
                                     "demoResc",
                                     "alice",
                                     nullptr,
                                     &alice_comm)
                    .ok());

    // Verify recursive subtree query finds all 4 collections
    nlohmann::json subtree;
    ASSERT_TRUE(exec_gq2_json(
                    "SELECT COLL_NAME WHERE COLL_NAME = '/tempZone/home/rods/project' OR "
                    "COLL_NAME LIKE '/tempZone/home/rods/project/%' ORDER BY COLL_NAME ASC",
                    admin_opts,
                    subtree)
                    .ok());
    ASSERT_EQ(subtree.size(), 4u);
    EXPECT_EQ(subtree[0][0], "/tempZone/home/rods/project");
    EXPECT_EQ(subtree[3][0], "/tempZone/home/rods/project/2026/run01/output");
}

} // namespace
