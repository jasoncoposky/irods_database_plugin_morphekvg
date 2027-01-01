#include "morphekvg_test_fixture.hpp"

#include "irods/irods_database_constants.hpp"
#include "irods/irods_database_plugin.hpp"
#include "irods/irods_server_properties.hpp"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <cstdlib>
#include <dlfcn.h>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace {

using namespace irods::morphekvg_test;

class EnvVarGuard {
public:
    explicit EnvVarGuard(std::vector<std::string> names) {
        saved_.reserve(names.size());
        for (auto& name : names) {
            const char* cur = std::getenv(name.c_str());
            if (cur != nullptr) {
                saved_.emplace_back(std::move(name), std::string(cur));
            } else {
                saved_.emplace_back(std::move(name), std::nullopt);
            }
        }
    }

    ~EnvVarGuard() {
        for (const auto& [name, val] : saved_) {
            if (val.has_value()) {
                (void)::setenv(name.c_str(), val->c_str(), 1);
            } else {
                (void)::unsetenv(name.c_str());
            }
        }
    }

    EnvVarGuard(const EnvVarGuard&) = delete;
    EnvVarGuard& operator=(const EnvVarGuard&) = delete;

private:
    std::vector<std::pair<std::string, std::optional<std::string>>> saved_;
};

class ServerConfigGuard {
public:
    ServerConfigGuard() : prev_(irods::server_properties::copy_configuration()) {}
    ~ServerConfigGuard() {
        irods::server_properties::instance().set_configuration(prev_);
    }

    ServerConfigGuard(const ServerConfigGuard&) = delete;
    ServerConfigGuard& operator=(const ServerConfigGuard&) = delete;

private:
    nlohmann::json prev_;
};

class DlPluginGuard {
public:
    DlPluginGuard(const char* so_path, const std::string& inst_name, const std::string& ctx_str) {
        handle_ = ::dlopen(so_path, RTLD_NOW | RTLD_GLOBAL);
        if (handle_ == nullptr) {
            return;
        }
        using factory_t = irods::database* (*)(const std::string&, const std::string&);
        auto factory = reinterpret_cast<factory_t>(::dlsym(handle_, "plugin_factory"));
        if (factory != nullptr) {
            plug_ = factory(inst_name, ctx_str);
        }
    }

    ~DlPluginGuard() {
        if (plug_ != nullptr) {
            (void)plug_->stop_operation();
            delete plug_;
            plug_ = nullptr;
        }
        if (handle_ != nullptr) {
            ::dlclose(handle_);
            handle_ = nullptr;
        }
    }

    DlPluginGuard(const DlPluginGuard&) = delete;
    DlPluginGuard& operator=(const DlPluginGuard&) = delete;

    irods::database* get() const noexcept { return plug_; }

private:
    void* handle_ = nullptr;
    irods::database* plug_ = nullptr;
};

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
    EnvVarGuard env_guard({
        "IRODS_MORPHEKVG_ENDPOINTS",
        "IRODS_MORPHEKVG_CLUSTER_ID",
        "IRODS_MORPHEKVG_ZONE",
        "IRODS_MORPHEKVG_TIMEOUT_MS",
    });

    MorphekvgServerProcess srv;
    srv.start(/*cluster_id=*/2);

    const std::string ep_spec = "2=" + srv.endpoint();
    ASSERT_EQ(::setenv("IRODS_MORPHEKVG_ENDPOINTS", ep_spec.c_str(), 1), 0);
    ASSERT_EQ(::setenv("IRODS_MORPHEKVG_CLUSTER_ID", "2", 1), 0);
    ASSERT_EQ(::setenv("IRODS_MORPHEKVG_ZONE", "customZone", 1), 0);
    ASSERT_EQ(::setenv("IRODS_MORPHEKVG_TIMEOUT_MS", "5000", 1), 0);

    DlPluginGuard plug(MORPHEKVG_PLUGIN_SO, "env_test_inst", "");
    ASSERT_NE(plug.get(), nullptr);

    irods::first_class_object_ptr fco;
    ASSERT_TRUE(plug.get()->start_operation().ok());
    ASSERT_TRUE(plug.get()->call(nullptr, irods::DATABASE_OP_INITIALIZE_CATALOG, fco).ok());

    std::string zone;
    ASSERT_TRUE(plug.get()->call(nullptr, irods::DATABASE_OP_GET_LOCAL_ZONE, fco, &zone).ok());
    EXPECT_EQ(zone, "customZone");
}

TEST(PluginEnvConfigTest, ServerConfigL3kvgFallbackAndContextStrPrecedence) {
    EnvVarGuard env_guard({
        "IRODS_MORPHEKVG_ENDPOINTS",
        "IRODS_MORPHEKVG_CLUSTER_ID",
        "IRODS_MORPHEKVG_ZONE",
        "IRODS_MORPHEKVG_TIMEOUT_MS",
    });
    ::unsetenv("IRODS_MORPHEKVG_ENDPOINTS");
    ::unsetenv("IRODS_MORPHEKVG_CLUSTER_ID");
    ::unsetenv("IRODS_MORPHEKVG_ZONE");
    ::unsetenv("IRODS_MORPHEKVG_TIMEOUT_MS");

    ServerConfigGuard cfg_guard;

    MorphekvgServerProcess srv_fallback;
    srv_fallback.start(/*cluster_id=*/3);

    MorphekvgServerProcess srv_ctx;
    srv_ctx.start(/*cluster_id=*/4);

    // Configure legacy server_config.json layout under plugin_configuration.database.l3kvg
    nlohmann::json legacy_cfg = nlohmann::json::object();
    legacy_cfg["zone_name"] = "legacyJsonZone";
    legacy_cfg["zone_user"] = "rods";
    legacy_cfg["default_resource_name"] = "demoResc";
    legacy_cfg["plugin_configuration"]["database"]["l3kvg"]["plugin_specific_configuration"] = {
        {"cluster_id", 3},
        {"endpoint", srv_fallback.endpoint()},
        {"rpc_timeout_ms", 4000},
    };
    irods::server_properties::instance().set_configuration(std::move(legacy_cfg));

    // 1. Empty context_str falls back cleanly to plugin_configuration.database.l3kvg
    {
        DlPluginGuard plug(MORPHEKVG_COMPAT_PLUGIN_SO, "l3kvg_fallback_inst", "");
        ASSERT_NE(plug.get(), nullptr);

        irods::first_class_object_ptr fco;
        ASSERT_TRUE(plug.get()->start_operation().ok());
        ASSERT_TRUE(plug.get()->call(nullptr, irods::DATABASE_OP_INITIALIZE_CATALOG, fco).ok());

        std::string zone;
        ASSERT_TRUE(plug.get()->call(nullptr, irods::DATABASE_OP_GET_LOCAL_ZONE, fco, &zone).ok());
        EXPECT_EQ(zone, "legacyJsonZone");
    }

    // 2. Explicit context_str MUST take precedence over server_config.json fallback
    {
        const std::string ctx =
            "endpoint=" + srv_ctx.endpoint() + ";cluster_id=4;zone=contextOverrideZone;timeout_ms=6000";
        DlPluginGuard plug(MORPHEKVG_PLUGIN_SO, "ctx_override_inst", ctx);
        ASSERT_NE(plug.get(), nullptr);

        irods::first_class_object_ptr fco;
        ASSERT_TRUE(plug.get()->start_operation().ok());
        ASSERT_TRUE(plug.get()->call(nullptr, irods::DATABASE_OP_INITIALIZE_CATALOG, fco).ok());

        std::string zone;
        ASSERT_TRUE(plug.get()->call(nullptr, irods::DATABASE_OP_GET_LOCAL_ZONE, fco, &zone).ok());
        EXPECT_EQ(zone, "contextOverrideZone");
    }

    // 3. Explicit IRODS_MORPHEKVG_CLUSTER_ID=1 is NOT hijacked by "2=...,1=..." ordering
    {
        MorphekvgServerProcess srv_c1;
        srv_c1.start(/*cluster_id=*/1);

        const std::string ep_spec = "2=" + srv_ctx.endpoint() + ",1=" + srv_c1.endpoint();
        ASSERT_EQ(::setenv("IRODS_MORPHEKVG_CLUSTER_ID", "1", 1), 0);
        ASSERT_EQ(::setenv("IRODS_MORPHEKVG_ENDPOINTS", ep_spec.c_str(), 1), 0);
        ASSERT_EQ(::setenv("IRODS_MORPHEKVG_ZONE", "cluster1Zone", 1), 0);

        DlPluginGuard plug(MORPHEKVG_PLUGIN_SO, "cluster1_explicit_inst", "");
        ASSERT_NE(plug.get(), nullptr);

        irods::first_class_object_ptr fco;
        ASSERT_TRUE(plug.get()->start_operation().ok());
        ASSERT_TRUE(plug.get()->call(nullptr, irods::DATABASE_OP_INITIALIZE_CATALOG, fco).ok());

        std::string zone;
        ASSERT_TRUE(plug.get()->call(nullptr, irods::DATABASE_OP_GET_LOCAL_ZONE, fco, &zone).ok());
        EXPECT_EQ(zone, "cluster1Zone");
    }
}

} // namespace
