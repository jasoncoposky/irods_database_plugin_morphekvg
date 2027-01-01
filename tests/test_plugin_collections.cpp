#include "plugin_test_helpers.hpp"

#include <gtest/gtest.h>

#include <cstring>
#include <set>
#include <string>

namespace {

using namespace irods::morphekvg_catalog;
using namespace irods::morphekvg_test;
namespace gq2 = irods::experimental::genquery2;

class PluginCollectionsTest : public MorphekvgPluginTestBase {};

TEST_F(PluginCollectionsTest, RegModRenameDelAndNonEmptyRejection) {
    coll_id_t parent_id = 0;
    ASSERT_TRUE(register_collection("/tempZone/home/rods/colA", "rods", &parent_id).ok());
    EXPECT_GT(parent_id, 0);

    // Duplicate registration fails
    EXPECT_EQ(register_collection("/tempZone/home/rods/colA").code(),
              CATALOG_ALREADY_HAS_ITEM_BY_THAT_NAME);

    // Register nested child collection and data object
    ASSERT_TRUE(register_collection("/tempZone/home/rods/colA/sub1").ok());
    ASSERT_TRUE(register_data_object("/tempZone/home/rods/colA/sub1/item.txt", 128).ok());

    // Modify collection comments & inheritance
    collInfo_t mod_ci{};
    mod_ci.collId = static_cast<rodsLong_t>(parent_id);
    std::strncpy(mod_ci.collName, "/tempZone/home/rods/colA", MAX_NAME_LEN - 1);
    std::strncpy(mod_ci.collComments, "archive-root", sizeof(mod_ci.collComments) - 1);
    std::strncpy(mod_ci.collInheritance, "1", sizeof(mod_ci.collInheritance) - 1);
    ASSERT_TRUE(call_op(irods::DATABASE_OP_MOD_COLL, &mod_ci).ok());

    // Recursive ils -r listing via plugin GenQuery2
    gq2::options admin_opts{};
    admin_opts.admin_mode = true;
    admin_opts.user_name = "rods";
    admin_opts.user_zone = "tempZone";

    nlohmann::json tree_rows;
    ASSERT_TRUE(exec_gq2_json(
                    "SELECT COLL_NAME WHERE COLL_NAME = '/tempZone/home/rods/colA' OR "
                    "COLL_NAME LIKE '/tempZone/home/rods/colA/%' ORDER BY COLL_NAME ASC",
                    admin_opts,
                    tree_rows)
                    .ok());
    ASSERT_EQ(tree_rows.size(), 2u);
    EXPECT_EQ(tree_rows[0][0], "/tempZone/home/rods/colA");
    EXPECT_EQ(tree_rows[1][0], "/tempZone/home/rods/colA/sub1");

    // Rename collection
    ASSERT_TRUE(call_op(irods::DATABASE_OP_RENAME_COLL,
                        "/tempZone/home/rods/colA",
                        "/tempZone/home/rods/colRenamed")
                    .ok());

    // Deleting non-empty collection returns CAT_COLLECTION_NOT_EMPTY
    collInfo_t del_parent{};
    std::strncpy(del_parent.collName, "/tempZone/home/rods/colRenamed", MAX_NAME_LEN - 1);
    EXPECT_EQ(call_op(irods::DATABASE_OP_DEL_COLL, &del_parent).code(),
              CAT_COLLECTION_NOT_EMPTY);

    // Deleting sub1 with data object inside also returns CAT_COLLECTION_NOT_EMPTY
    collInfo_t del_sub{};
    std::strncpy(del_sub.collName, "/tempZone/home/rods/colRenamed/sub1", MAX_NAME_LEN - 1);
    EXPECT_EQ(call_op(irods::DATABASE_OP_DEL_COLL, &del_sub).code(),
              CAT_COLLECTION_NOT_EMPTY);

    // Create an empty leaf collection and delete it cleanly
    ASSERT_TRUE(register_collection("/tempZone/home/rods/emptyLeaf").ok());
    collInfo_t del_empty{};
    std::strncpy(del_empty.collName, "/tempZone/home/rods/emptyLeaf", MAX_NAME_LEN - 1);
    ASSERT_TRUE(call_op(irods::DATABASE_OP_DEL_COLL, &del_empty).ok());

    // Deleting unknown collection returns CAT_UNKNOWN_COLLECTION
    EXPECT_EQ(call_op(irods::DATABASE_OP_DEL_COLL, &del_empty).code(), CAT_UNKNOWN_COLLECTION);
}

TEST_F(PluginCollectionsTest, ModCollCondInputInheritanceRequiresOwnPermission) {
    ASSERT_TRUE(register_user("alice", "rodsuser").ok());
    ASSERT_TRUE(register_collection("/tempZone/home/rods/inhTest").ok());

    // Grant alice write (modify_object), NOT own
    ASSERT_TRUE(call_op(irods::DATABASE_OP_MOD_ACCESS_CONTROL,
                        0,
                        "write",
                        "alice",
                        "tempZone",
                        "/tempZone/home/rods/inhTest")
                    .ok());

    rsComm_t alice_comm = make_user_comm("alice");

    // Non-inheritance condInput update succeeds with write permission
    {
        collInfo_t ci{};
        std::strncpy(ci.collName, "/tempZone/home/rods/inhTest", MAX_NAME_LEN - 1);
        addKeyVal(&ci.condInput, "collComments", "updated-by-writer");
        auto err = call_op_comm(&alice_comm, irods::DATABASE_OP_MOD_COLL, &ci);
        clearKeyVal(&ci.condInput);
        EXPECT_TRUE(err.ok()) << err.result();
    }

    // All three inheritance condInput keys must require "own" permission
    for (const char* key : {"collectionInheritance", "collInheritance", "inheritance"}) {
        collInfo_t ci{};
        std::strncpy(ci.collName, "/tempZone/home/rods/inhTest", MAX_NAME_LEN - 1);
        addKeyVal(&ci.condInput, key, "1");
        auto err = call_op_comm(&alice_comm, irods::DATABASE_OP_MOD_COLL, &ci);
        clearKeyVal(&ci.condInput);
        EXPECT_EQ(err.code(), CAT_NO_ACCESS_PERMISSION)
            << "Key '" << key << "' must require own permission";
    }

    // Grant alice own -> inheritance condInput update now succeeds
    ASSERT_TRUE(call_op(irods::DATABASE_OP_MOD_ACCESS_CONTROL,
                        0,
                        "own",
                        "alice",
                        "tempZone",
                        "/tempZone/home/rods/inhTest")
                    .ok());
    {
        collInfo_t ci{};
        std::strncpy(ci.collName, "/tempZone/home/rods/inhTest", MAX_NAME_LEN - 1);
        addKeyVal(&ci.condInput, "collectionInheritance", "1");
        auto err = call_op_comm(&alice_comm, irods::DATABASE_OP_MOD_COLL, &ci);
        clearKeyVal(&ci.condInput);
        EXPECT_TRUE(err.ok()) << err.result();
    }
}

} // namespace
