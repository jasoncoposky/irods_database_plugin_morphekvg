#include "plugin_test_helpers.hpp"

#include <gtest/gtest.h>

#include <string>

namespace {

using namespace irods::morphekvg_catalog;
using namespace irods::morphekvg_test;
namespace gq2 = irods::experimental::genquery2;

class PluginAclsTest : public MorphekvgPluginTestBase {};

TEST_F(PluginAclsTest, AccessControlCheckOpsAndNonAdminQueryFiltering) {
    ASSERT_TRUE(register_user("alice", "rodsuser").ok());
    ASSERT_TRUE(register_user("bob", "rodsuser").ok());

    ASSERT_TRUE(register_collection("/tempZone/home/rods/shared").ok());
    ASSERT_TRUE(register_collection("/tempZone/home/rods/shared/sub").ok());
    ASSERT_TRUE(register_collection("/tempZone/home/rods/private").ok());

    dataObjInfo_t pub_obj{};
    dataObjInfo_t sub_obj{};
    dataObjInfo_t priv_obj{};
    ASSERT_TRUE(register_data_object("/tempZone/home/rods/shared/doc.txt", 100, "demoResc", "rods", &pub_obj).ok());
    ASSERT_TRUE(register_data_object("/tempZone/home/rods/shared/sub/nested.txt", 200, "demoResc", "rods", &sub_obj).ok());
    ASSERT_TRUE(register_data_object("/tempZone/home/rods/private/secret.txt", 300, "demoResc", "rods", &priv_obj).ok());

    rsComm_t alice_comm = make_user_comm("alice");
    rsComm_t bob_comm = make_user_comm("bob");

    // Initially alice has no access to doc.txt
    EXPECT_EQ(call_op_comm(&alice_comm, irods::DATABASE_OP_CHECK_DATA_OBJECT_ACCESS, pub_obj.dataId, "read_object").code(),
              CAT_NO_ACCESS_PERMISSION);
    EXPECT_EQ(call_op_comm(&alice_comm, irods::DATABASE_OP_CHECK_PERMISSION_TO_MODIFY_DATA_OBJECT, pub_obj.dataId).code(),
              CAT_NO_ACCESS_PERMISSION);
    EXPECT_EQ(call_op_comm(&alice_comm, irods::DATABASE_OP_CHECK_AND_GET_OBJ_ID, "-d", "/tempZone/home/rods/shared/doc.txt", "read_object").code(),
              CAT_NO_ACCESS_PERMISSION);

    // Grant recursive read access on /tempZone/home/rods/shared to alice
    ASSERT_TRUE(call_op(irods::DATABASE_OP_MOD_ACCESS_CONTROL,
                        1, // recursive
                        "read",
                        "alice",
                        "tempZone",
                        "/tempZone/home/rods/shared")
                    .ok());

    // Alice can read both doc.txt and sub/nested.txt, but cannot modify doc.txt
    EXPECT_TRUE(call_op_comm(&alice_comm, irods::DATABASE_OP_CHECK_DATA_OBJECT_ACCESS, pub_obj.dataId, "read_object").ok());
    EXPECT_TRUE(call_op_comm(&alice_comm, irods::DATABASE_OP_CHECK_DATA_OBJECT_ACCESS, sub_obj.dataId, "read_object").ok());
    EXPECT_TRUE(call_op_comm(&alice_comm, irods::DATABASE_OP_CHECK_AND_GET_OBJ_ID, "-d", "/tempZone/home/rods/shared/doc.txt", "read_object").ok());
    EXPECT_EQ(call_op_comm(&alice_comm, irods::DATABASE_OP_CHECK_PERMISSION_TO_MODIFY_DATA_OBJECT, pub_obj.dataId).code(),
              CAT_NO_ACCESS_PERMISSION);

    // Bob still denied
    EXPECT_EQ(call_op_comm(&bob_comm, irods::DATABASE_OP_CHECK_DATA_OBJECT_ACCESS, pub_obj.dataId, "read_object").code(),
              CAT_NO_ACCESS_PERMISSION);

    // Upgrade alice to write on doc.txt
    ASSERT_TRUE(call_op(irods::DATABASE_OP_MOD_ACCESS_CONTROL,
                        0,
                        "write",
                        "alice",
                        "tempZone",
                        "/tempZone/home/rods/shared/doc.txt")
                    .ok());
    EXPECT_TRUE(call_op_comm(&alice_comm, irods::DATABASE_OP_CHECK_PERMISSION_TO_MODIFY_DATA_OBJECT, pub_obj.dataId).ok());

    // Non-admin query filtering: alice sees doc.txt & nested.txt, NOT secret.txt
    gq2::options alice_opts{};
    alice_opts.admin_mode = false;
    alice_opts.user_name = "alice";
    alice_opts.user_zone = "tempZone";

    nlohmann::json alice_rows;
    ASSERT_TRUE(exec_gq2_json("SELECT DATA_NAME ORDER BY DATA_NAME ASC", alice_opts, alice_rows, &alice_comm).ok());
    ASSERT_EQ(alice_rows.size(), 2u);
    EXPECT_EQ(alice_rows[0][0], "doc.txt");
    EXPECT_EQ(alice_rows[1][0], "nested.txt");

    // Admin sees all 3 objects
    gq2::options admin_opts{};
    admin_opts.admin_mode = true;
    admin_opts.user_name = "rods";
    admin_opts.user_zone = "tempZone";
    nlohmann::json admin_rows;
    ASSERT_TRUE(exec_gq2_json("SELECT DATA_NAME ORDER BY DATA_NAME ASC", admin_opts, admin_rows).ok());
    EXPECT_EQ(admin_rows.size(), 3u);

    // Revoke alice access
    ASSERT_TRUE(call_op(irods::DATABASE_OP_MOD_ACCESS_CONTROL,
                        1,
                        "null",
                        "alice",
                        "tempZone",
                        "/tempZone/home/rods/shared")
                    .ok());
    EXPECT_EQ(call_op_comm(&alice_comm, irods::DATABASE_OP_CHECK_DATA_OBJECT_ACCESS, pub_obj.dataId, "read_object").code(),
              CAT_NO_ACCESS_PERMISSION);
}

} // namespace
