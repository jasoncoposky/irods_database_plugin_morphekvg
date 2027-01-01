#include "plugin_test_helpers.hpp"

#include <gtest/gtest.h>

#include <cstring>
#include <map>
#include <string>

namespace {

using namespace irods::morphekvg_catalog;
using namespace irods::morphekvg_test;
namespace gq2 = irods::experimental::genquery2;

class PluginDataTest : public MorphekvgPluginTestBase {};

TEST_F(PluginDataTest, RegisterModifyRenameMoveAndReplicas) {
    ASSERT_TRUE(register_collection("/tempZone/home/rods/src").ok());
    coll_id_t dst_coll_id = 0;
    ASSERT_TRUE(register_collection("/tempZone/home/rods/dst", "rods", &dst_coll_id).ok());

    // Register secondary resource
    std::map<std::string, std::string> r2{
        {"resource_property_name", "rescB"},
        {"resource_property_type", "unixfilesystem"},
        {"resource_property_location", "localhost"},
        {"resource_property_path", "/vault/rescB"},
    };
    ASSERT_TRUE(call_op(irods::DATABASE_OP_REG_RESC, &r2).ok());

    // Register data object
    dataObjInfo_t obj{};
    ASSERT_TRUE(register_data_object("/tempZone/home/rods/src/report.csv", 2048, "demoResc", "rods", &obj).ok());
    EXPECT_GT(obj.dataId, 0);
    EXPECT_GT(obj.collId, 0);

    // Duplicate registration rejected
    EXPECT_EQ(register_data_object("/tempZone/home/rods/src/report.csv", 10).code(),
              CATALOG_ALREADY_HAS_ITEM_BY_THAT_NAME);

    // Modify metadata via DATABASE_OP_MOD_DATA_OBJ_META
    keyValPair_t reg_param{};
    addKeyVal(&reg_param, DATA_SIZE_KW, "4096");
    addKeyVal(&reg_param, CHKSUM_KW, "sha2:abc123");
    addKeyVal(&reg_param, DATA_COMMENTS_KW, "quarterly");
    ASSERT_TRUE(call_op(irods::DATABASE_OP_MOD_DATA_OBJ_META, &obj, &reg_param).ok());
    clearKeyVal(&reg_param);

    // Register second replica on rescB
    dataObjInfo_t dst_repl = obj;
    std::strncpy(dst_repl.rescName, "rescB", NAME_LEN - 1);
    std::strncpy(dst_repl.rescHier, "rescB", MAX_NAME_LEN - 1);
    std::strncpy(dst_repl.filePath, "/vault/rescB/report.csv", MAX_NAME_LEN - 1);
    dst_repl.rescId = 0;
    dst_repl.replNum = 0;
    dst_repl.dataSize = 4096;
    ASSERT_TRUE(call_op(irods::DATABASE_OP_REG_REPLICA, &obj, &dst_repl, static_cast<keyValPair_t*>(nullptr)).ok());
    EXPECT_EQ(dst_repl.replNum, 1);

    // Finalize replica 1 via DATABASE_OP_DATA_OBJECT_FINALIZE
    const std::string finalize_json = nlohmann::json{
        {"replicas",
         nlohmann::json::array({{{"before", {{"data_id", obj.dataId}, {"data_repl_num", 1}}},
                                 {"after",
                                  {{"data_id", obj.dataId},
                                   {"data_repl_num", 1},
                                   {"data_size", 8192},
                                   {"data_checksum", "sha2:final8192"},
                                   {"data_is_dirty", "1"}}}}})}}.dump();
    ASSERT_TRUE(call_op(irods::DATABASE_OP_DATA_OBJECT_FINALIZE, finalize_json.c_str()).ok());

    // Update replica access time via DATABASE_OP_UPDATE_REPLICA_ACCESS_TIME
    const std::string atime_json = nlohmann::json{
        {"access_time_updates",
         nlohmann::json::array({{{"data_id", obj.dataId},
                                 {"replica_number", 1},
                                 {"atime", "01700000000"}}})}}.dump();
    char* atime_out = nullptr;
    ASSERT_TRUE(call_op(irods::DATABASE_OP_UPDATE_REPLICA_ACCESS_TIME,
                        atime_json.c_str(),
                        &atime_out)
                    .ok());
    if (atime_out != nullptr) std::free(atime_out);

    // Rename object
    ASSERT_TRUE(call_op(irods::DATABASE_OP_RENAME_OBJECT, obj.dataId, "report_v2.csv").ok());

    // Move object to dst collection
    ASSERT_TRUE(call_op(irods::DATABASE_OP_MOVE_OBJECT,
                        obj.dataId,
                        static_cast<rodsLong_t>(dst_coll_id))
                    .ok());

    // Verify via GenQuery2
    gq2::options admin_opts{};
    admin_opts.admin_mode = true;
    admin_opts.user_name = "rods";
    admin_opts.user_zone = "tempZone";

    nlohmann::json rows;
    ASSERT_TRUE(exec_gq2_json(
                    "SELECT COLL_NAME, DATA_NAME, DATA_REPL_NUM, DATA_SIZE, DATA_CHECKSUM "
                    "WHERE DATA_NAME = 'report_v2.csv' ORDER BY DATA_REPL_NUM ASC",
                    admin_opts,
                    rows)
                    .ok());
    ASSERT_EQ(rows.size(), 2u);
    EXPECT_EQ(rows[0][0], "/tempZone/home/rods/dst");
    EXPECT_EQ(rows[0][1], "report_v2.csv");
    EXPECT_EQ(rows[1][2], "1");
    EXPECT_EQ(rows[1][3], "8192");
    EXPECT_EQ(rows[1][4], "sha2:final8192");

    // Negative replNum rejected with CAT_INVALID_ARGUMENT
    dataObjInfo_t bad_unreg = dst_repl;
    bad_unreg.replNum = -1;
    EXPECT_EQ(call_op(irods::DATABASE_OP_UNREG_REPLICA, &bad_unreg, static_cast<keyValPair_t*>(nullptr))
                  .code(),
              CAT_INVALID_ARGUMENT);

    // Non-admin cannot modify rods's data object metadata (even with ADMIN_KW or empty username)
    ASSERT_TRUE(register_user("alice", "rodsuser").ok());
    rsComm_t alice_comm = make_user_comm("alice");
    keyValPair_t admin_param{};
    addKeyVal(&admin_param, ADMIN_KW, "");
    addKeyVal(&admin_param, DATA_COMMENTS_KW, "tampered");
    EXPECT_EQ(call_op_comm(&alice_comm, irods::DATABASE_OP_MOD_DATA_OBJ_META, &obj, &admin_param).code(),
              CAT_INSUFFICIENT_PRIVILEGE_LEVEL);
    clearKeyVal(&admin_param);

    keyValPair_t normal_param{};
    addKeyVal(&normal_param, DATA_COMMENTS_KW, "tampered");
    EXPECT_EQ(call_op_comm(&alice_comm, irods::DATABASE_OP_MOD_DATA_OBJ_META, &obj, &normal_param).code(),
              CAT_NO_ACCESS_PERMISSION);
    rsComm_t empty_user_comm{};
    EXPECT_EQ(call_op_comm(&empty_user_comm, irods::DATABASE_OP_MOD_DATA_OBJ_META, &obj, &normal_param).code(),
              CAT_INSUFFICIENT_PRIVILEGE_LEVEL);
    clearKeyVal(&normal_param);

    // Unregister replica 1
    dataObjInfo_t unreg = dst_repl;
    unreg.replNum = 1;
    ASSERT_TRUE(call_op(irods::DATABASE_OP_UNREG_REPLICA, &unreg, static_cast<keyValPair_t*>(nullptr)).ok());

    nlohmann::json after_unreg;
    ASSERT_TRUE(exec_gq2_json("SELECT DATA_REPL_NUM WHERE DATA_NAME = 'report_v2.csv'",
                              admin_opts,
                              after_unreg)
                    .ok());
    ASSERT_EQ(after_unreg.size(), 1u);
    EXPECT_EQ(after_unreg[0][0], "0");
}

} // namespace
