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

TEST_F(PluginAclsTest, SessionTicketIsolationDoesNotEscalateToGlobalRead) {
    namespace b = irods::experimental::genquery2::builder;

    ASSERT_TRUE(register_user("alice", "rodsuser").ok());
    ASSERT_TRUE(register_user("bob", "rodsuser").ok());

    ASSERT_TRUE(register_collection("/tempZone/home/alice", "alice").ok());
    ASSERT_TRUE(register_collection("/tempZone/home/bob", "bob").ok());
    ASSERT_TRUE(register_collection("/tempZone/home/rods/vault_secret", "rods").ok());

    dataObjInfo_t alice_file{};
    dataObjInfo_t bob_file{};
    dataObjInfo_t rods_file{};
    ASSERT_TRUE(register_data_object(
                    "/tempZone/home/alice/shared_via_ticket.txt", 128, "demoResc", "alice", &alice_file)
                    .ok());
    ASSERT_TRUE(register_data_object(
                    "/tempZone/home/bob/bob_private.txt", 256, "demoResc", "bob", &bob_file)
                    .ok());
    ASSERT_TRUE(register_data_object(
                    "/tempZone/home/rods/vault_secret/admin_only.txt", 512, "demoResc", "rods", &rods_file)
                    .ok());

    // Grant alice own on her file and bob own on his file
    ASSERT_TRUE(call_op(irods::DATABASE_OP_MOD_ACCESS_CONTROL,
                        0,
                        "own",
                        "alice",
                        "tempZone",
                        "/tempZone/home/alice/shared_via_ticket.txt")
                    .ok());
    ASSERT_TRUE(call_op(irods::DATABASE_OP_MOD_ACCESS_CONTROL,
                        0,
                        "own",
                        "bob",
                        "tempZone",
                        "/tempZone/home/bob/bob_private.txt")
                    .ok());

    rsComm_t alice_comm = make_user_comm("alice");
    rsComm_t bob_comm = make_user_comm("bob");
    const KeyValPair* no_cond = nullptr;

    // Non-admin alice CANNOT create a ticket on bob's private file
    EXPECT_EQ(call_op_comm(&alice_comm,
                           irods::DATABASE_OP_MOD_TICKET,
                           "create",
                           "bad_ticket_bob",
                           "read",
                           "/tempZone/home/bob/bob_private.txt",
                           "",
                           no_cond)
                  .code(),
              CAT_NO_ACCESS_PERMISSION);

    // Non-admin alice CAN create a read ticket on her own file
    ASSERT_TRUE(call_op_comm(&alice_comm,
                             irods::DATABASE_OP_MOD_TICKET,
                             "create",
                             "alice_read_tok_1",
                             "read",
                             "/tempZone/home/alice/shared_via_ticket.txt",
                             "",
                             no_cond)
                    .ok());

    // Activate ticket as session ticket for alice
    ASSERT_TRUE(call_op_comm(&alice_comm,
                             irods::DATABASE_OP_MOD_TICKET,
                             "session",
                             "alice_read_tok_1",
                             "127.0.0.1",
                             "",
                             "",
                             no_cond)
                    .ok());

    // Execute DATABASE_OP_EXECUTE_DENDRON_AST SELECT as non-admin alice:
    // MUST see her ticketed file, MUST NOT see bob's or rods's private files!
    gq2::options alice_opts{};
    alice_opts.admin_mode = false;
    alice_opts.user_name = "alice";
    alice_opts.user_zone = "tempZone";

    const auto sel = b::select({"DATA_NAME"}).order_by("DATA_NAME", "ASC").build();
    ResultSet rs;
    ASSERT_TRUE(exec_dendron_select(sel, alice_opts, rs, &alice_comm).ok());
    ASSERT_EQ(rs.row_count(), 1u);
    EXPECT_EQ(rs.get_field(0, 0), "shared_via_ticket.txt");

    // Also test bob (who has NO direct ACL on alice's file) using alice's read ticket:
    // bob MUST see alice's ticketed file + bob's own file, and MUST NOT see rods's private file!
    ASSERT_TRUE(call_op_comm(&bob_comm,
                             irods::DATABASE_OP_MOD_TICKET,
                             "session",
                             "alice_read_tok_1",
                             "127.0.0.1",
                             "",
                             "",
                             no_cond)
                    .ok());

    gq2::options bob_opts{};
    bob_opts.admin_mode = false;
    bob_opts.user_name = "bob";
    bob_opts.user_zone = "tempZone";

    ResultSet bob_rs;
    ASSERT_TRUE(exec_dendron_select(sel, bob_opts, bob_rs, &bob_comm).ok());
    ASSERT_EQ(bob_rs.row_count(), 2u);
    EXPECT_EQ(bob_rs.get_field(0, 0), "bob_private.txt");
    EXPECT_EQ(bob_rs.get_field(1, 0), "shared_via_ticket.txt");

    // Clear session ticket
    ASSERT_TRUE(call_op_comm(&bob_comm, irods::DATABASE_OP_MOD_TICKET, "session", "", "", "", "", no_cond).ok());
}

TEST_F(PluginAclsTest, NonAdminSecurityEnforcementAcrossSensitiveOps) {
    namespace b = irods::experimental::genquery2::builder;
    namespace dml = irods::experimental::dml;

    ASSERT_TRUE(register_user("alice", "rodsuser").ok());
    ASSERT_TRUE(register_user("bob", "rodsuser").ok());
    ASSERT_TRUE(register_collection("/tempZone/home/rods/locked", "rods").ok());
    dataObjInfo_t locked_obj{};
    ASSERT_TRUE(register_data_object(
                    "/tempZone/home/rods/locked/secret.dat", 64, "demoResc", "rods", &locked_obj)
                    .ok());

    rsComm_t alice_comm = make_user_comm("alice");
    rsComm_t admin_comm = make_admin_comm("rods");

    // 1. Non-admin spoofing opts->user_name = "rods" on non-admin SELECT MUST be pinned to alice
    {
        gq2::options spoof_opts{};
        spoof_opts.admin_mode = false;
        spoof_opts.user_name = "rods";
        spoof_opts.user_zone = "tempZone";
        const auto sel = b::select({"DATA_NAME"}).build();
        ResultSet rs;
        ASSERT_TRUE(exec_dendron_select(sel, spoof_opts, rs, &alice_comm).ok());
        EXPECT_EQ(rs.row_count(), 0u);
    }

    // 2. Non-admin MOD_ACCESS_CONTROL without own or with "admin:own" rejected
    EXPECT_EQ(call_op_comm(&alice_comm,
                           irods::DATABASE_OP_MOD_ACCESS_CONTROL,
                           0,
                           "own",
                           "alice",
                           "tempZone",
                           "/tempZone/home/rods/locked/secret.dat")
                  .code(),
              CAT_NO_ACCESS_PERMISSION);
    EXPECT_EQ(call_op_comm(&alice_comm,
                           irods::DATABASE_OP_MOD_ACCESS_CONTROL,
                           0,
                           "admin:own",
                           "alice",
                           "tempZone",
                           "/tempZone/home/rods/locked/secret.dat")
                  .code(),
              CAT_INSUFFICIENT_PRIVILEGE_LEVEL);

    // 3. Non-admin MOD_ACCESS_CONTROL_RESC rejected; admin succeeds on real resource
    EXPECT_EQ(call_op_comm(&alice_comm,
                           irods::DATABASE_OP_MOD_ACCESS_CONTROL_RESC,
                           0,
                           "own",
                           "alice",
                           "tempZone",
                           "demoResc")
                  .code(),
              CAT_INSUFFICIENT_PRIVILEGE_LEVEL);
    EXPECT_TRUE(call_op_comm(&admin_comm,
                             irods::DATABASE_OP_MOD_ACCESS_CONTROL_RESC,
                             0,
                             "read",
                             "alice",
                             "tempZone",
                             "demoResc")
                    .ok());
    EXPECT_EQ(call_op_comm(&admin_comm,
                           irods::DATABASE_OP_MOD_ACCESS_CONTROL_RESC,
                           0,
                           "read",
                           "alice",
                           "tempZone",
                           "nonexistentResc")
                  .code(),
              CAT_INVALID_RESOURCE);

    // 4. Non-admin REG_COLL / MOD_COLL in another user's collection rejected
    EXPECT_EQ(register_collection("/tempZone/home/rods/locked/unauth_sub", "alice", nullptr, &alice_comm).code(),
              CAT_NO_ACCESS_PERMISSION);
    collInfo_t mod_ci{};
    std::strncpy(mod_ci.collName, "/tempZone/home/rods/locked", MAX_NAME_LEN - 1);
    std::strncpy(mod_ci.collComments, "hacked", sizeof(mod_ci.collComments) - 1);
    EXPECT_EQ(call_op_comm(&alice_comm, irods::DATABASE_OP_MOD_COLL, &mod_ci).code(),
              CAT_NO_ACCESS_PERMISSION);

    // 5. Non-admin REG_USER_RE, MOD_GROUP, REG_RESC, SET_GRID_CONFIGURATION_VALUE, ATOMIC_APPLY rejected
    EXPECT_EQ(register_user("evil_user", "rodsadmin", "tempZone", nullptr, &alice_comm).code(),
              CAT_INSUFFICIENT_PRIVILEGE_LEVEL);
    EXPECT_EQ(call_op_comm(&alice_comm,
                           irods::DATABASE_OP_MOD_GROUP,
                           "public",
                           "add",
                           "alice",
                           "tempZone")
                  .code(),
              CAT_INSUFFICIENT_PRIVILEGE_LEVEL);

    std::map<std::string, std::string> resc_map{
        {"resource_property_name", "unauthResc"},
        {"resource_property_type", "unixfilesystem"},
        {"resource_property_location", "localhost"},
        {"resource_property_path", "/vault/unauth"},
    };
    EXPECT_EQ(call_op_comm(&alice_comm, irods::DATABASE_OP_REG_RESC, &resc_map).code(),
              CAT_INSUFFICIENT_PRIVILEGE_LEVEL);

    EXPECT_EQ(call_op_comm(&alice_comm,
                           irods::DATABASE_OP_SET_GRID_CONFIGURATION_VALUE,
                           "authentication",
                           "password_storage_mode",
                           "plaintext")
                  .code(),
              CAT_INSUFFICIENT_PRIVILEGE_LEVEL);

    const std::vector<dml::operation_type> ops = {
        dml::insert_op{"R_TOKN_MAIN",
                       {{"token_namespace", "sec"}, {"token_name", "bad"}, {"token_value", "v"}}},
    };
    EXPECT_EQ(call_op_comm(&alice_comm, irods::DATABASE_OP_ATOMIC_APPLY, &ops).code(),
              CAT_INSUFFICIENT_PRIVILEGE_LEVEL);

    // 6. Non-admin proxy with privileged clientUser MUST NOT be considered privileged
    rsComm_t mixed_comm = make_admin_comm("rods");
    mixed_comm.proxyUser.authInfo.authFlag = LOCAL_USER_AUTH;
    EXPECT_EQ(call_op_comm(&mixed_comm, irods::DATABASE_OP_REG_RESC, &resc_map).code(),
              CAT_INSUFFICIENT_PRIVILEGE_LEVEL);

    // 7. Unknown user calling MOD_TICKET("create") MUST NOT fall back to admin user_sid=1
    rsComm_t ghost_comm = make_user_comm("ghost_user");
    const KeyValPair* no_cond = nullptr;
    EXPECT_EQ(call_op_comm(&ghost_comm,
                           irods::DATABASE_OP_MOD_TICKET,
                           "create",
                           "ghost_tok",
                           "read",
                           "/tempZone/home/rods/locked/secret.dat",
                           "",
                           no_cond)
                  .code(),
              CAT_INVALID_USER);
}

} // namespace
