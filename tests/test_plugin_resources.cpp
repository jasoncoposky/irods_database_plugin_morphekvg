#include "plugin_test_helpers.hpp"

#include "irods/irods_resource_constants.hpp"

#include <gtest/gtest.h>

#include <map>
#include <string>

namespace {

using namespace irods::morphekvg_catalog;
using namespace irods::morphekvg_test;
namespace gq2 = irods::experimental::genquery2;

class PluginResourcesTest : public MorphekvgPluginTestBase {};

TEST_F(PluginResourcesTest, RegModHierarchyObjCountAndDelete) {
    // Register parent passthru and child unixfilesystem resources
    std::map<std::string, std::string> root_resc{
        {"resource_property_name", "rootPt"},
        {"resource_property_type", "passthru"},
        {"resource_property_location", "EMPTY_RESC_HOST"},
        {"resource_property_path", "EMPTY_RESC_PATH"},
    };
    ASSERT_TRUE(call_op(irods::DATABASE_OP_REG_RESC, &root_resc).ok());

    std::map<std::string, std::string> leaf_resc{
        {"resource_property_name", "leafUfs"},
        {"resource_property_type", "unixfilesystem"},
        {"resource_property_location", "localhost"},
        {"resource_property_path", "/tmp/leaf_vault"},
    };
    ASSERT_TRUE(call_op(irods::DATABASE_OP_REG_RESC, &leaf_resc).ok());

    // Modify resource comment & context
    ASSERT_TRUE(call_op(irods::DATABASE_OP_MOD_RESC, "leafUfs", "comment", "nvme-tier").ok());
    ASSERT_TRUE(call_op(irods::DATABASE_OP_MOD_RESC, "leafUfs", "context", "fast=true").ok());

    // Link leafUfs as child of rootPt
    std::map<std::string, std::string> link_map{
        {irods::RESOURCE_NAME, "rootPt"},
        {irods::RESOURCE_CHILDREN, "leafUfs{read=1.0}"},
    };
    ASSERT_TRUE(call_op(irods::DATABASE_OP_ADD_CHILD_RESC, &link_map).ok());

    // Query hierarchy for leafUfs -> "rootPt;leafUfs"
    const std::string resc_name = "leafUfs";
    const std::string zone_name = "tempZone";
    std::string hier;
    ASSERT_TRUE(call_op(irods::DATABASE_OP_GET_HIERARCHY_FOR_RESC,
                        &resc_name,
                        &zone_name,
                        &hier)
                    .ok());
    EXPECT_EQ(hier, "rootPt;leafUfs");

    // Update resource object count
    ASSERT_TRUE(call_op(irods::DATABASE_OP_UPDATE_RESC_OBJ_COUNT, &resc_name, 3).ok());
    ASSERT_TRUE(call_op(irods::DATABASE_OP_UPDATE_RESC_OBJ_COUNT, &resc_name, -1).ok());

    // Unlink child resource and verify hierarchy collapses back to "leafUfs"
    std::map<std::string, std::string> unlink_map{
        {irods::RESOURCE_NAME, "rootPt"},
        {irods::RESOURCE_CHILDREN, "leafUfs"},
    };
    ASSERT_TRUE(call_op(irods::DATABASE_OP_DEL_CHILD_RESC, &unlink_map).ok());

    hier.clear();
    ASSERT_TRUE(call_op(irods::DATABASE_OP_GET_HIERARCHY_FOR_RESC,
                        &resc_name,
                        &zone_name,
                        &hier)
                    .ok());
    EXPECT_EQ(hier, "leafUfs");

    // Delete both resources
    ASSERT_TRUE(call_op(irods::DATABASE_OP_DEL_RESC, "leafUfs", 0).ok());
    ASSERT_TRUE(call_op(irods::DATABASE_OP_DEL_RESC, "rootPt", 0).ok());

    // Deleting already-deleted resource returns CAT_INVALID_RESOURCE
    EXPECT_EQ(call_op(irods::DATABASE_OP_DEL_RESC, "leafUfs", 0).code(), CAT_INVALID_RESOURCE);
}

} // namespace
