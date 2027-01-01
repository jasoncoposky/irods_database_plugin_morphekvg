#include "plugin_test_helpers.hpp"

#include <gtest/gtest.h>

#include <string>

namespace {

using namespace irods::morphekvg_catalog;
using namespace irods::morphekvg_test;
namespace gq2 = irods::experimental::genquery2;

class PluginFederationTest : public MorphekvgPluginTestBase {};

TEST_F(PluginFederationTest, ZoneCrudLocalZoneAndRemoteAdminIsolation) {
    // 1. Get local zone
    std::string local_zone;
    ASSERT_TRUE(call_op(irods::DATABASE_OP_GET_LOCAL_ZONE, &local_zone).ok());
    EXPECT_EQ(local_zone, "tempZone");

    // 2. Register remote zone (non-admin rejected, admin succeeds)
    ASSERT_TRUE(register_user("alice", "rodsuser", "tempZone").ok());
    rsComm_t alice_comm = make_user_comm("alice", "tempZone");
    EXPECT_EQ(call_op_comm(&alice_comm,
                           irods::DATABASE_OP_REG_ZONE,
                           "remoteZone",
                           "remote",
                           "remote.example.org:1247",
                           "partner")
                  .code(),
              CAT_INSUFFICIENT_PRIVILEGE_LEVEL);

    rsComm_t admin_comm = make_admin_comm("rods", "tempZone");
    ASSERT_TRUE(call_op_comm(&admin_comm,
                             irods::DATABASE_OP_REG_ZONE,
                             "remoteZone",
                             "remote",
                             "remote.example.org:1247",
                             "partner")
                    .ok());

    // 3. Modify remote zone
    ASSERT_TRUE(call_op_comm(&admin_comm,
                             irods::DATABASE_OP_MOD_ZONE,
                             "remoteZone",
                             "comment",
                             "updated-partner")
                    .ok());

    // 4. Register remote rodsadmin user (`rods#remoteZone`) — MUST NOT bypass local privilege checks!
    ASSERT_TRUE(register_user("rods#remoteZone", "rodsadmin", "remoteZone").ok());
    rsComm_t remote_admin_comm = make_remote_admin_comm("rods", "remoteZone");

    // Remote rodsadmin cannot register/delete local zones
    EXPECT_EQ(call_op_comm(&remote_admin_comm,
                           irods::DATABASE_OP_REG_ZONE,
                           "otherZone",
                           "remote",
                           "other:1247",
                           "")
                  .code(),
              CAT_INSUFFICIENT_PRIVILEGE_LEVEL);

    // Remote rodsadmin does NOT get implicit admin access to private local objects
    ASSERT_TRUE(register_collection("/tempZone/home/rods/local_secret").ok());
    dataObjInfo_t secret{};
    ASSERT_TRUE(register_data_object("/tempZone/home/rods/local_secret/file.dat", 64, "demoResc", "rods", &secret).ok());
    EXPECT_EQ(call_op_comm(&remote_admin_comm,
                           irods::DATABASE_OP_CHECK_DATA_OBJECT_ACCESS,
                           secret.dataId,
                           "read_object")
                  .code(),
              CAT_NO_ACCESS_PERMISSION);

    // Query zones via GenQuery2
    gq2::options admin_opts{};
    admin_opts.admin_mode = true;
    admin_opts.user_name = "rods";
    admin_opts.user_zone = "tempZone";
    nlohmann::json zrows;
    ASSERT_TRUE(exec_gq2_json("SELECT ZONE_NAME, ZONE_TYPE, ZONE_COMMENT ORDER BY ZONE_NAME ASC",
                              admin_opts,
                              zrows)
                    .ok());
    ASSERT_EQ(zrows.size(), 2u);
    EXPECT_EQ(zrows[0][0], "remoteZone");
    EXPECT_EQ(zrows[0][1], "remote");
    EXPECT_EQ(zrows[0][2], "updated-partner");
    EXPECT_EQ(zrows[1][0], "tempZone");
    EXPECT_EQ(zrows[1][1], "local");

    // 5. Delete remote zone
    ASSERT_TRUE(call_op_comm(&admin_comm, irods::DATABASE_OP_DEL_ZONE, "remoteZone").ok());
}

} // namespace
