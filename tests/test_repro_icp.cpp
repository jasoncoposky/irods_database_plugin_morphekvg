#include "plugin_test_helpers.hpp"

#include <gtest/gtest.h>

#include <string>

namespace {

using namespace irods::morphekvg_catalog;
using namespace irods::morphekvg_test;
namespace gq2 = irods::experimental::genquery2;

class ReproIcpTest : public MorphekvgPluginTestBase {};

TEST_F(ReproIcpTest, SourceToDestinationCopyFinalizeAndAvuPreservation) {
    ASSERT_TRUE(register_collection("/tempZone/home/rods/src_dir").ok());
    ASSERT_TRUE(register_collection("/tempZone/home/rods/dst_dir").ok());

    // 1. Register source object + AVUs
    dataObjInfo_t src{};
    ASSERT_TRUE(register_data_object("/tempZone/home/rods/src_dir/dataset.h5",
                                     65536,
                                     "demoResc",
                                     "rods",
                                     &src)
                    .ok());

    const KeyValPair* no_cond = nullptr;
    ASSERT_TRUE(call_op(irods::DATABASE_OP_ADD_AVU_METADATA,
                        "-d",
                        "/tempZone/home/rods/src_dir/dataset.h5",
                        "instrument",
                        "cryo-em",
                        "",
                        no_cond)
                    .ok());
    ASSERT_TRUE(call_op(irods::DATABASE_OP_ADD_AVU_METADATA,
                        "-d",
                        "/tempZone/home/rods/src_dir/dataset.h5",
                        "resolution",
                        "2.4",
                        "angstrom",
                        no_cond)
                    .ok());

    // 2. Register destination object (initially size 0, intermediate status 2)
    dataObjInfo_t dst{};
    ASSERT_TRUE(register_data_object("/tempZone/home/rods/dst_dir/dataset_copy.h5",
                                     0,
                                     "demoResc",
                                     "rods",
                                     &dst)
                    .ok());
    ASSERT_GT(dst.dataId, 0);

    // 3. Finalize destination replica with copied size, checksum, and good status
    const std::string finalize_json = nlohmann::json{
        {"replicas",
         nlohmann::json::array({{{"before", {{"data_id", dst.dataId}, {"data_repl_num", 0}}},
                                 {"after",
                                  {{"data_id", dst.dataId},
                                   {"data_repl_num", 0},
                                   {"data_size", 65536},
                                   {"data_checksum", "sha2:copy65536"},
                                   {"data_is_dirty", "1"}}}}})}}.dump();
    ASSERT_TRUE(call_op(irods::DATABASE_OP_DATA_OBJECT_FINALIZE, finalize_json.c_str()).ok());

    // 4. Copy AVUs from source to destination (`icp -M`)
    ASSERT_TRUE(call_op(irods::DATABASE_OP_COPY_AVU_METADATA,
                        "-d",
                        "-d",
                        "/tempZone/home/rods/src_dir/dataset.h5",
                        "/tempZone/home/rods/dst_dir/dataset_copy.h5",
                        no_cond)
                    .ok());

    // 5. Verify destination data object + replica + AVUs via GenQuery2
    gq2::options admin_opts{};
    admin_opts.admin_mode = true;
    admin_opts.user_name = "rods";
    admin_opts.user_zone = "tempZone";

    nlohmann::json data_rows;
    ASSERT_TRUE(exec_gq2_json(
                    "SELECT COLL_NAME, DATA_NAME, DATA_SIZE, DATA_CHECKSUM, DATA_REPL_STATUS "
                    "WHERE COLL_NAME = '/tempZone/home/rods/dst_dir' AND DATA_NAME = 'dataset_copy.h5'",
                    admin_opts,
                    data_rows)
                    .ok());
    ASSERT_EQ(data_rows.size(), 1u);
    EXPECT_EQ(data_rows[0][0], "/tempZone/home/rods/dst_dir");
    EXPECT_EQ(data_rows[0][1], "dataset_copy.h5");
    EXPECT_EQ(data_rows[0][2], "65536");
    EXPECT_EQ(data_rows[0][3], "sha2:copy65536");
    EXPECT_EQ(data_rows[0][4], "1");

    nlohmann::json avu_rows;
    ASSERT_TRUE(exec_gq2_json(
                    "SELECT META_DATA_ATTR_NAME, META_DATA_ATTR_VALUE, META_DATA_ATTR_UNITS "
                    "WHERE COLL_NAME = '/tempZone/home/rods/dst_dir' AND DATA_NAME = 'dataset_copy.h5' "
                    "ORDER BY META_DATA_ATTR_NAME ASC",
                    admin_opts,
                    avu_rows)
                    .ok());
    ASSERT_EQ(avu_rows.size(), 2u);
    EXPECT_EQ(avu_rows[0][0], "instrument");
    EXPECT_EQ(avu_rows[0][1], "cryo-em");
    EXPECT_EQ(avu_rows[1][0], "resolution");
    EXPECT_EQ(avu_rows[1][1], "2.4");
    EXPECT_EQ(avu_rows[1][2], "angstrom");
}

} // namespace
