#include "plugin_test_helpers.hpp"

#include <gtest/gtest.h>

#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

using namespace irods::morphekvg_catalog;
using namespace irods::morphekvg_test;

class PluginMiscTest : public MorphekvgPluginTestBase {};

TEST_F(PluginMiscTest, TokensGridConfigAndServerLoad) {
    // Tokens
    ASSERT_TRUE(call_op(irods::DATABASE_OP_REG_TOKEN,
                        "data_type",
                        "hdf5",
                        "HDF5 Scientific",
                        "",
                        "",
                        "comment")
                    .ok());
    ASSERT_TRUE(call_op(irods::DATABASE_OP_DEL_TOKEN, "data_type", "hdf5").ok());

    // Grid configuration
    ASSERT_TRUE(call_op(irods::DATABASE_OP_SET_GRID_CONFIGURATION_VALUE,
                        "authentication",
                        "password_storage_mode",
                        "hashed")
                    .ok());
    char buf[128]{};
    ASSERT_TRUE(call_op(irods::DATABASE_OP_GET_GRID_CONFIGURATION_VALUE,
                        "authentication",
                        "password_storage_mode",
                        buf,
                        sizeof(buf))
                    .ok());
    EXPECT_STREQ(buf, "hashed");

    // Server load
    ASSERT_TRUE(call_op(irods::DATABASE_OP_REG_SERVER_LOAD,
                        "node1.local",
                        "demoResc",
                        "35",
                        "40",
                        "0",
                        "1",
                        "500",
                        "10",
                        "12")
                    .ok());
    ASSERT_TRUE(call_op(irods::DATABASE_OP_PURGE_SERVER_LOAD, "node1.local").ok());
}

TEST_F(PluginMiscTest, QuotasAndLogicalQuotas) {
    ASSERT_TRUE(register_user("q_user", "rodsuser").ok());
    ASSERT_TRUE(register_collection("/tempZone/home/rods/qcoll").ok());
    ASSERT_TRUE(register_data_object("/tempZone/home/rods/qcoll/big.bin", 5000, "demoResc", "q_user").ok());

    // Regular quota
    ASSERT_TRUE(call_op(irods::DATABASE_OP_SET_QUOTA, "user", "q_user", "demoResc", "4000").ok());
    ASSERT_TRUE(call_op(irods::DATABASE_OP_CALC_USAGE_AND_QUOTA).ok());

    rodsLong_t usage = 0;
    int status = 0;
    ASSERT_TRUE(call_op(irods::DATABASE_OP_CHECK_QUOTA, "q_user", "demoResc", &usage, &status).ok());
    EXPECT_EQ(usage, 5000);
    EXPECT_EQ(status, 1); // exceeded

    // Logical quota
    ASSERT_TRUE(call_op(irods::DATABASE_OP_SET_LOGICAL_QUOTA,
                        "/tempZone/home/rods/qcoll",
                        "10000",
                        "100")
                    .ok());
    ASSERT_TRUE(call_op(irods::DATABASE_OP_CALC_LOGICAL_USAGE_AND_QUOTA,
                        "/tempZone/home/rods/qcoll")
                    .ok());
    irods::logical_quotas::quota_vector lq;
    ASSERT_TRUE(call_op(irods::DATABASE_OP_CHECK_LOGICAL_QUOTA,
                        "/tempZone/home/rods/qcoll",
                        &lq)
                    .ok());
    ASSERT_EQ(lq.size(), 1u);
    EXPECT_EQ(std::get<0>(lq[0]), "/tempZone/home/rods/qcoll");
    EXPECT_EQ(std::get<1>(lq[0]), 10000); // max_bytes
    EXPECT_EQ(std::get<2>(lq[0]), 0);     // max_objects
    EXPECT_EQ(std::get<3>(lq[0]), 0);     // over_bytes

    // Lower byte limit below current usage (5000) and verify over_bytes == 1000
    ASSERT_TRUE(call_op(irods::DATABASE_OP_SET_LOGICAL_QUOTA,
                        "/tempZone/home/rods/qcoll",
                        "4000",
                        "")
                    .ok());
    lq.clear();
    ASSERT_TRUE(call_op(irods::DATABASE_OP_CHECK_LOGICAL_QUOTA,
                        "/tempZone/home/rods/qcoll",
                        &lq)
                    .ok());
    ASSERT_EQ(lq.size(), 1u);
    EXPECT_EQ(std::get<1>(lq[0]), 4000);
    EXPECT_EQ(std::get<2>(lq[0]), 0);
    EXPECT_EQ(std::get<3>(lq[0]), 1000);
}

TEST_F(PluginMiscTest, TicketsAndWriteByteCount) {
    ASSERT_TRUE(register_collection("/tempZone/home/rods/tcoll").ok());
    dataObjInfo_t obj{};
    ASSERT_TRUE(register_data_object("/tempZone/home/rods/tcoll/data.bin", 512, "demoResc", "rods", &obj).ok());

    const KeyValPair* no_cond = nullptr;
    ASSERT_TRUE(call_op(irods::DATABASE_OP_MOD_TICKET,
                        "create",
                        "tick_alpha_01",
                        "write",
                        "/tempZone/home/rods/tcoll/data.bin",
                        "",
                        no_cond)
                    .ok());

    ASSERT_TRUE(call_op(irods::DATABASE_OP_MOD_TICKET,
                        "mod",
                        "tick_alpha_01",
                        "write-byte",
                        "4096",
                        "",
                        no_cond)
                    .ok());

    // Bind session ticket and update write byte count
    ASSERT_TRUE(call_op(irods::DATABASE_OP_MOD_TICKET,
                        "session",
                        "tick_alpha_01",
                        "127.0.0.1",
                        "",
                        "",
                        no_cond)
                    .ok());
    ASSERT_TRUE(call_op(irods::DATABASE_OP_UPDATE_TICKET_WRITE_BYTE_COUNT,
                        obj.dataId,
                        static_cast<rodsLong_t>(1024))
                    .ok());

    // Clear session ticket & delete ticket
    ASSERT_TRUE(call_op(irods::DATABASE_OP_MOD_TICKET, "session", "", "", "", "", no_cond).ok());
    ASSERT_TRUE(call_op(irods::DATABASE_OP_MOD_TICKET, "delete", "tick_alpha_01", "", "", "", no_cond).ok());
}

TEST_F(PluginMiscTest, DelayRulesAndSpecificQueries) {
    // Delay rule register -> info -> lock -> double-lock fails -> unlock -> delete
    ruleExecSubmitInp_t re{};
    std::strncpy(re.ruleName, "writeLine('serverLog', 'hello')", META_STR_LEN - 1);
    std::strncpy(re.reiFilePath, "/tmp/rei_1", MAX_NAME_LEN - 1);
    std::strncpy(re.userName, "rods", NAME_LEN - 1);
    std::strncpy(re.exeAddress, "localhost", NAME_LEN - 1);
    std::strncpy(re.exeTime, "01700000000", TIME_LEN - 1);
    std::strncpy(re.priority, "5", NAME_LEN - 1);
    ASSERT_TRUE(call_op(irods::DATABASE_OP_REG_RULE_EXEC, &re).ok());
    ASSERT_GT(std::strlen(re.ruleExecId), 0u);

    const char* rule_id_cstr = re.ruleExecId;
    std::vector<std::string> info;
    ASSERT_TRUE(call_op(irods::DATABASE_OP_GET_DELAY_RULE_INFO, rule_id_cstr, &info).ok());
    ASSERT_EQ(info.size(), 12u);
    EXPECT_EQ(info[0], "writeLine('serverLog', 'hello')");
    EXPECT_EQ(info[2], "rods");

    ASSERT_TRUE(call_op(irods::DATABASE_OP_DELAY_RULE_LOCK, rule_id_cstr, "hostA", 1234).ok());
    EXPECT_EQ(call_op(irods::DATABASE_OP_DELAY_RULE_LOCK, rule_id_cstr, "hostB", 5678).code(),
              SYS_FS_LOCK_ERR);

    const std::string unlock_json = nlohmann::json::array({re.ruleExecId}).dump();
    ASSERT_TRUE(call_op(irods::DATABASE_OP_DELAY_RULE_UNLOCK, unlock_json.c_str()).ok());
    ASSERT_TRUE(call_op(irods::DATABASE_OP_DEL_RULE_EXEC, rule_id_cstr).ok());

    // Specific queries: add -> grant ACL + ShowCollAcls -> del
    ASSERT_TRUE(call_op(irods::DATABASE_OP_ADD_SPECIFIC_QUERY,
                        "SELECT coll_name FROM R_COLL_MAIN",
                        "list_colls_sq")
                    .ok());

    ASSERT_TRUE(call_op(irods::DATABASE_OP_MOD_ACCESS_CONTROL,
                        0,
                        "own",
                        "rods",
                        "tempZone",
                        "/tempZone/home/rods")
                    .ok());

    specificQueryInp_t sq{};
    sq.sql = const_cast<char*>("ShowCollAcls");
    sq.args[0] = const_cast<char*>("/tempZone/home/rods");
    genQueryOut_t out{};
    ASSERT_TRUE(call_op(irods::DATABASE_OP_SPECIFIC_QUERY, &sq, &out).ok());
    EXPECT_EQ(out.attriCnt, 4);
    ASSERT_GE(out.rowCnt, 1);
    EXPECT_STREQ(out.sqlResult[0].value, "rods");
    EXPECT_STREQ(out.sqlResult[1].value, "tempZone");
    EXPECT_STREQ(out.sqlResult[2].value, "own");
    for (int i = 0; i < out.attriCnt; ++i) {
        std::free(out.sqlResult[i].value);
    }

    ASSERT_TRUE(call_op(irods::DATABASE_OP_DEL_SPECIFIC_QUERY, "list_colls_sq").ok());
}

} // namespace
