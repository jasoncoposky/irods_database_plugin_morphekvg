#include "morphekvg_test_fixture.hpp"

#include "irods/irods_database_constants.hpp"
#include "irods/irods_database_plugin.hpp"

#include <gtest/gtest.h>

#include <cstdlib>
#include <string>

namespace {

using namespace irods::morphekvg_test;

class PluginEnvironmentTest : public MorphekvgPluginFixture {};

TEST_F(PluginEnvironmentTest, LifecycleOpsVersionZoneAndReopen) {
    irods::first_class_object_ptr fco;

    // Start & Open
    ASSERT_TRUE(plugin_->start_operation().ok());
    ASSERT_TRUE(plugin_->call(nullptr, irods::DATABASE_OP_OPEN, fco).ok());
    ASSERT_TRUE(plugin_->call(nullptr, irods::DATABASE_OP_INITIALIZE_CATALOG, fco).ok());

    // Catalog version
    int version = 0;
    ASSERT_TRUE(plugin_->call(nullptr, irods::DATABASE_OP_GET_CATALOG_VERSION, fco, &version).ok());
    EXPECT_GE(version, 11);

    // Local zone
    std::string zone;
    ASSERT_TRUE(plugin_->call(nullptr, irods::DATABASE_OP_GET_LOCAL_ZONE, fco, &zone).ok());
    EXPECT_EQ(zone, "tempZone");

    // Commit / Rollback / Debug
    ASSERT_TRUE(plugin_->call(nullptr, irods::DATABASE_OP_COMMIT, fco).ok());
    ASSERT_TRUE(plugin_->call(nullptr, irods::DATABASE_OP_ROLLBACK, fco).ok());
    ASSERT_TRUE(plugin_->call(nullptr, irods::DATABASE_OP_DEBUG, fco, "on").ok());

    // Close -> Stop -> Start -> Open cleanly reconnects
    ASSERT_TRUE(plugin_->call(nullptr, irods::DATABASE_OP_CLOSE, fco).ok());
    ASSERT_TRUE(plugin_->call(nullptr, irods::DATABASE_OP_STOP, fco).ok());
    ASSERT_TRUE(plugin_->call(nullptr, irods::DATABASE_OP_START, fco).ok());
    ASSERT_TRUE(plugin_->call(nullptr, irods::DATABASE_OP_OPEN, fco).ok());

    zone.clear();
    ASSERT_TRUE(plugin_->call(nullptr, irods::DATABASE_OP_GET_LOCAL_ZONE, fco, &zone).ok());
    EXPECT_EQ(zone, "tempZone");
}

TEST(PluginEnvConfigTest, ClusterIdEndpointsAndZoneEnvParsing) {
    MorphekvgServerProcess srv;
    srv.start(/*cluster_id=*/2);

    const std::string ep_spec = "2=" + srv.endpoint();
    ASSERT_EQ(::setenv("IRODS_MORPHEKVG_ENDPOINTS", ep_spec.c_str(), 1), 0);
    ASSERT_EQ(::setenv("IRODS_MORPHEKVG_CLUSTER_ID", "2", 1), 0);
    ASSERT_EQ(::setenv("IRODS_MORPHEKVG_ZONE", "customZone", 1), 0);
    ASSERT_EQ(::setenv("IRODS_MORPHEKVG_TIMEOUT_MS", "5000", 1), 0);

    void* handle = ::dlopen(MORPHEKVG_PLUGIN_SO, RTLD_NOW | RTLD_GLOBAL);
    ASSERT_NE(handle, nullptr) << ::dlerror();

    using factory_t = irods::database* (*)(const std::string&, const std::string&);
    auto factory = reinterpret_cast<factory_t>(::dlsym(handle, "plugin_factory"));
    ASSERT_NE(factory, nullptr);

    irods::database* plug = factory("env_test_inst", "");
    ASSERT_NE(plug, nullptr);

    irods::first_class_object_ptr fco;
    ASSERT_TRUE(plug->start_operation().ok());
    ASSERT_TRUE(plug->call(nullptr, irods::DATABASE_OP_INITIALIZE_CATALOG, fco).ok());

    std::string zone;
    ASSERT_TRUE(plug->call(nullptr, irods::DATABASE_OP_GET_LOCAL_ZONE, fco, &zone).ok());
    EXPECT_EQ(zone, "customZone");

    ASSERT_TRUE(plug->stop_operation().ok());
    delete plug;
    ::dlclose(handle);

    ::unsetenv("IRODS_MORPHEKVG_ENDPOINTS");
    ::unsetenv("IRODS_MORPHEKVG_CLUSTER_ID");
    ::unsetenv("IRODS_MORPHEKVG_ZONE");
    ::unsetenv("IRODS_MORPHEKVG_TIMEOUT_MS");
    srv.stop();
}

} // namespace
