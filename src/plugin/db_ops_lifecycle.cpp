#include "plugin_internal.hpp"

#include <charconv>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>

namespace irods::morphekvg_plugin {

using namespace irods::morphekvg_catalog;

namespace {

std::optional<int64_t> parse_i64(const char* s) noexcept {
    if (s == nullptr || *s == '\0') {
        return std::nullopt;
    }
    const std::string_view sv(s);
    int64_t v = 0;
    const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), v);
    if (ec != std::errc{} || ptr != sv.data() + sv.size()) {
        return std::nullopt;
    }
    return v;
}

} // namespace

// ============================================================================
// Maintenance & Lifecycle
// ============================================================================

irods::error db_maintenance_start_op(irods::plugin_property_map& props) {
    try {
        std::shared_ptr<PluginState> state;
        auto err = props.get<std::shared_ptr<PluginState>>(kPluginStateProp, state);
        if (!err.ok() || !state) {
            return ERROR(SYS_LIBRARY_ERROR, "MorpheKVG plugin state missing during start");
        }
        return ensure_connected(*state);
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_maintenance_start_op");
    }
}

irods::error db_maintenance_stop_op(irods::plugin_property_map& props) {
    try {
        std::shared_ptr<PluginState> state;
        auto err = props.get<std::shared_ptr<PluginState>>(kPluginStateProp, state);
        if (!err.ok() || !state) {
            return SUCCESS();
        }
        std::shared_ptr<CatalogStore> old_store;
        {
            std::lock_guard<std::mutex> lock(state->mu);
            old_store = std::move(state->store);
            state->connected = false;
            state->session_ticket.clear();
            state->session_client_addr.clear();
            state->session_client_user.clear();
            state->session_client_zone.clear();
            state->prev_chal_sig.clear();
        }
        if (old_store) {
            old_store->disconnect();
        }
        CatalogStore::reset_caches();
        return SUCCESS();
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_maintenance_stop_op");
    }
}

irods::error db_start_op(irods::plugin_context& ctx) {
    return db_maintenance_start_op(ctx.prop_map());
}

irods::error db_stop_op(irods::plugin_context& ctx) {
    return db_maintenance_stop_op(ctx.prop_map());
}

irods::error db_debug_op(irods::plugin_context& /*ctx*/, const char* /*mode*/) {
    return SUCCESS();
}

irods::error db_open_op(irods::plugin_context& ctx) {
    try {
        std::shared_ptr<CatalogStore> store;
        return get_catalog_store(ctx, store);
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_open_op");
    }
}

irods::error db_close_op(irods::plugin_context& ctx) {
    try {
        std::shared_ptr<PluginState> state;
        auto err = get_plugin_state(ctx, state);
        if (!err.ok()) {
            return SUCCESS();
        }
        std::shared_ptr<CatalogStore> cur_store;
        {
            std::lock_guard<std::mutex> lock(state->mu);
            cur_store = state->store;
            state->connected = false;
        }
        if (cur_store) {
            cur_store->disconnect();
        }
        return SUCCESS();
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_close_op");
    }
}

irods::error db_commit_op(irods::plugin_context& ctx) {
    try {
        std::shared_ptr<CatalogStore> store;
        if (auto err = get_catalog_store(ctx, store); !err.ok()) {
            return err;
        }
        return SUCCESS();
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_commit_op");
    }
}

irods::error db_rollback_op(irods::plugin_context& ctx) {
    try {
        std::shared_ptr<CatalogStore> store;
        if (auto err = get_catalog_store(ctx, store); !err.ok()) {
            return err;
        }
        CatalogStore::reset_caches();
        return SUCCESS();
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_rollback_op");
    }
}

irods::error db_get_local_zone_op(irods::plugin_context& ctx, std::string* out_zone) {
    if (out_zone == nullptr) {
        return ERROR(SYS_INVALID_INPUT_PARAM, "Null out_zone pointer");
    }
    try {
        std::shared_ptr<CatalogStore> store;
        if (auto err = get_catalog_store(ctx, store); !err.ok()) {
            return err;
        }
        *out_zone = store->get_local_zone_name();
        return SUCCESS();
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_get_local_zone_op");
    }
}

irods::error db_get_catalog_version_op(irods::plugin_context& ctx, int* out_version) {
    if (out_version == nullptr) {
        return ERROR(SYS_INVALID_INPUT_PARAM, "Null out_version pointer");
    }
    try {
        std::shared_ptr<CatalogStore> store;
        if (auto err = get_catalog_store(ctx, store); !err.ok()) {
            return err;
        }
        return store->get_catalog_version(*out_version);
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_get_catalog_version_op");
    }
}

irods::error db_initialize_catalog_op(irods::plugin_context& ctx) {
    try {
        if (!is_privileged_ctx(ctx)) {
            return ERROR(CAT_INSUFFICIENT_PRIVILEGE_LEVEL,
                         "Catalog initialization requires rodsadmin");
        }
        std::shared_ptr<CatalogStore> store;
        if (auto err = get_catalog_store(ctx, store); !err.ok()) {
            return err;
        }
        return store->initialize_catalog();
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_initialize_catalog_op");
    }
}

// ============================================================================
// Grid Configuration
// ============================================================================

irods::error db_set_grid_configuration_value_op(irods::plugin_context& ctx,
                                                const char* ns,
                                                const char* option_name,
                                                const char* option_value) {
    if (ns == nullptr || option_name == nullptr || option_value == nullptr) {
        return ERROR(CAT_INVALID_ARGUMENT, "Null grid configuration argument");
    }
    if (!is_privileged_ctx(ctx)) {
        return ERROR(CAT_INSUFFICIENT_PRIVILEGE_LEVEL,
                     "Modifying grid configuration requires rodsadmin");
    }
    try {
        std::shared_ptr<CatalogStore> store;
        if (auto err = get_catalog_store(ctx, store); !err.ok()) {
            return err;
        }
        const std::string key = safe_string(ns) + ":" + safe_string(option_name);
        return store->set_grid_configuration_value(key, safe_string(option_value));
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_set_grid_configuration_value_op");
    }
}

irods::error db_get_grid_configuration_value_op(irods::plugin_context& ctx,
                                                const char* ns,
                                                const char* option_name,
                                                char* option_value,
                                                std::size_t option_value_size) {
    if (ns == nullptr || option_name == nullptr || option_value == nullptr ||
        option_value_size == 0) {
        return ERROR(CAT_INVALID_ARGUMENT, "Null or empty grid configuration buffer");
    }
    try {
        std::shared_ptr<CatalogStore> store;
        if (auto err = get_catalog_store(ctx, store); !err.ok()) {
            return err;
        }
        const std::string key = safe_string(ns) + ":" + safe_string(option_name);
        std::string val;
        auto err = store->get_grid_configuration_value(key, val);
        if (!err.ok()) {
            return err;
        }
        std::strncpy(option_value, val.c_str(), option_value_size - 1);
        option_value[option_value_size - 1] = '\0';
        return SUCCESS();
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_get_grid_configuration_value_op");
    }
}

// ============================================================================
// Server Load
// ============================================================================

irods::error db_reg_server_load_op(irods::plugin_context& ctx,
                                   const char* host_name,
                                   const char* /*resc_name*/,
                                   const char* cpu_used,
                                   const char* /*mem_used*/,
                                   const char* /*swap_used*/,
                                   const char* /*runq_load*/,
                                   const char* /*disk_space*/,
                                   const char* /*net_input*/,
                                   const char* /*net_output*/) {
    if (host_name == nullptr || *host_name == '\0') {
        return ERROR(CAT_INVALID_ARGUMENT, "Null or empty host_name");
    }
    if (!is_privileged_ctx(ctx)) {
        return ERROR(CAT_INSUFFICIENT_PRIVILEGE_LEVEL, "Registering server load requires rodsadmin");
    }
    try {
        std::shared_ptr<CatalogStore> store;
        if (auto err = get_catalog_store(ctx, store); !err.ok()) {
            return err;
        }
        const int load = static_cast<int>(parse_i64(cpu_used).value_or(0));
        return store->register_server_load(safe_string(host_name), load);
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_reg_server_load_op");
    }
}

irods::error db_purge_server_load_op(irods::plugin_context& ctx, const char* seconds_ago) {
    if (!is_privileged_ctx(ctx)) {
        return ERROR(CAT_INSUFFICIENT_PRIVILEGE_LEVEL, "Purging server load requires rodsadmin");
    }
    try {
        std::shared_ptr<CatalogStore> store;
        if (auto err = get_catalog_store(ctx, store); !err.ok()) {
            return err;
        }
        // If caller passes a non-numeric host filter, purge that host; otherwise purge all.
        const std::string arg = safe_string(seconds_ago);
        const std::string host_filter = parse_i64(seconds_ago).has_value() ? std::string{} : arg;
        return store->purge_server_load(host_filter);
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_purge_server_load_op");
    }
}

irods::error db_reg_server_load_digest_op(irods::plugin_context& ctx,
                                          const char* resc_name,
                                          const char* load_factor) {
    if (resc_name == nullptr || *resc_name == '\0') {
        return ERROR(CAT_INVALID_ARGUMENT, "Null or empty resc_name");
    }
    if (!is_privileged_ctx(ctx)) {
        return ERROR(CAT_INSUFFICIENT_PRIVILEGE_LEVEL,
                     "Registering server load digest requires rodsadmin");
    }
    try {
        std::shared_ptr<CatalogStore> store;
        if (auto err = get_catalog_store(ctx, store); !err.ok()) {
            return err;
        }
        const int load = static_cast<int>(parse_i64(load_factor).value_or(0));
        return store->register_server_load(safe_string(resc_name), load);
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_reg_server_load_digest_op");
    }
}

irods::error db_purge_server_load_digest_op(irods::plugin_context& ctx, const char* seconds_ago) {
    return db_purge_server_load_op(ctx, seconds_ago);
}

// ============================================================================
// Tokens
// ============================================================================

irods::error db_reg_token_op(irods::plugin_context& ctx,
                             const char* name_space,
                             const char* name,
                             const char* value,
                             const char* /*value2*/,
                             const char* /*value3*/,
                             const char* /*comment*/) {
    if (name_space == nullptr || *name_space == '\0' || name == nullptr || *name == '\0') {
        return ERROR(CAT_INVALID_ARGUMENT, "Token namespace and name are required");
    }
    if (!is_privileged_ctx(ctx)) {
        return ERROR(CAT_INSUFFICIENT_PRIVILEGE_LEVEL, "Token registration requires rodsadmin");
    }
    try {
        std::shared_ptr<CatalogStore> store;
        if (auto err = get_catalog_store(ctx, store); !err.ok()) {
            return err;
        }
        return store->register_token(safe_string(name), safe_string(value), safe_string(name_space));
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_reg_token_op");
    }
}

irods::error db_del_token_op(irods::plugin_context& ctx,
                             const char* name_space,
                             const char* name) {
    if (name_space == nullptr || *name_space == '\0' || name == nullptr || *name == '\0') {
        return ERROR(CAT_INVALID_ARGUMENT, "Token namespace and name are required");
    }
    if (!is_privileged_ctx(ctx)) {
        return ERROR(CAT_INSUFFICIENT_PRIVILEGE_LEVEL, "Token deletion requires rodsadmin");
    }
    try {
        std::shared_ptr<CatalogStore> store;
        if (auto err = get_catalog_store(ctx, store); !err.ok()) {
            return err;
        }
        return store->delete_token(safe_string(name), safe_string(name_space));
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_del_token_op");
    }
}

// ============================================================================
// Quotas & Logical Quotas
// ============================================================================

irods::error db_set_quota_op(irods::plugin_context& ctx,
                             const char* type,
                             const char* name,
                             const char* resc_name,
                             const char* limit) {
    if (type == nullptr || name == nullptr || limit == nullptr) {
        return ERROR(CAT_INVALID_ARGUMENT, "Null quota parameter");
    }
    if (!is_privileged_ctx(ctx)) {
        return ERROR(CAT_INSUFFICIENT_PRIVILEGE_LEVEL, "Setting quota requires rodsadmin");
    }
    try {
        const std::string type_s = safe_string(type);
        if (type_s != "user" && type_s != "group") {
            return ERROR(CAT_INVALID_ARGUMENT, "Quota type must be 'user' or 'group'");
        }
        const auto parsed_limit = parse_i64(limit);
        if (!parsed_limit) {
            return ERROR(CAT_INVALID_ARGUMENT, "Invalid quota limit: " + safe_string(limit));
        }
        std::shared_ptr<CatalogStore> store;
        if (auto err = get_catalog_store(ctx, store); !err.ok()) {
            return err;
        }
        return store->set_quota(safe_string(name), safe_string(resc_name), *parsed_limit);
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_set_quota_op");
    }
}

irods::error db_check_quota_op(irods::plugin_context& ctx,
                               const char* user_name,
                               const char* resc_name,
                               rodsLong_t* out_usage,
                               int* out_status) {
    if (user_name == nullptr || out_usage == nullptr || out_status == nullptr) {
        return ERROR(CAT_INVALID_ARGUMENT, "Null check_quota parameter");
    }
    try {
        std::shared_ptr<CatalogStore> store;
        if (auto err = get_catalog_store(ctx, store); !err.ok()) {
            return err;
        }
        int64_t usage = 0;
        int64_t limit = -1;
        auto err = store->check_quota(safe_string(user_name), safe_string(resc_name), usage, limit);
        if (!err.ok()) {
            return err;
        }
        *out_usage = static_cast<rodsLong_t>(usage);
        *out_status = (limit >= 0 && usage > limit) ? 1 : 0;
        return SUCCESS();
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_check_quota_op");
    }
}

irods::error db_calc_usage_and_quota_op(irods::plugin_context& ctx) {
    if (!is_privileged_ctx(ctx)) {
        return ERROR(CAT_INSUFFICIENT_PRIVILEGE_LEVEL,
                     "Calculating usage and quota requires rodsadmin");
    }
    try {
        std::shared_ptr<CatalogStore> store;
        if (auto err = get_catalog_store(ctx, store); !err.ok()) {
            return err;
        }
        // Usage is calculated dynamically in check_quota/calculate_usage.
        return SUCCESS();
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_calc_usage_and_quota_op");
    }
}

irods::error db_set_logical_quota_op(irods::plugin_context& ctx,
                                     const char* coll_name,
                                     const char* byte_limit,
                                     const char* object_limit) {
    if (coll_name == nullptr || *coll_name == '\0') {
        return ERROR(CAT_INVALID_ARGUMENT, "Null or empty collection name for logical quota");
    }
    if (!is_privileged_ctx(ctx)) {
        return ERROR(CAT_INSUFFICIENT_PRIVILEGE_LEVEL, "Setting logical quota requires rodsadmin");
    }
    try {
        const char* effective =
            (byte_limit != nullptr && *byte_limit != '\0') ? byte_limit : object_limit;
        const auto parsed = parse_i64(effective);
        if (!parsed) {
            return ERROR(CAT_INVALID_ARGUMENT, "Invalid logical quota limit");
        }
        std::shared_ptr<CatalogStore> store;
        if (auto err = get_catalog_store(ctx, store); !err.ok()) {
            return err;
        }
        return store->set_logical_quota(safe_string(coll_name), *parsed);
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_set_logical_quota_op");
    }
}

irods::error db_check_logical_quota_op(irods::plugin_context& ctx,
                                       const char* coll_name,
                                       irods::logical_quotas::quota_vector* out_quotas) {
    if (coll_name == nullptr || out_quotas == nullptr) {
        return ERROR(CAT_INVALID_ARGUMENT, "Null check_logical_quota parameter");
    }
    try {
        std::shared_ptr<CatalogStore> store;
        if (auto err = get_catalog_store(ctx, store); !err.ok()) {
            return err;
        }
        int64_t usage = 0;
        int64_t limit = -1;
        auto err = store->check_logical_quota(safe_string(coll_name), usage, limit);
        if (!err.ok()) {
            return err;
        }
        const int64_t over_bytes = (limit >= 0 && usage > limit) ? (usage - limit) : 0;
        // irods::logical_quotas::quota_vector tuple layout:
        // (coll_name, max_bytes, max_objects, over_bytes, over_objects, modify_time)
        out_quotas->emplace_back(safe_string(coll_name),
                                 limit,
                                 int64_t{0},
                                 over_bytes,
                                 int64_t{0},
                                 normalize_timestamp("now"));
        return SUCCESS();
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_check_logical_quota_op");
    }
}

irods::error db_calc_logical_usage_and_quota_op(irods::plugin_context& ctx,
                                                const char* coll_name) {
    if (coll_name == nullptr || *coll_name == '\0') {
        return ERROR(CAT_INVALID_ARGUMENT, "Null or empty collection name");
    }
    if (!is_privileged_ctx(ctx)) {
        return ERROR(CAT_INSUFFICIENT_PRIVILEGE_LEVEL,
                     "Calculating logical quota requires rodsadmin");
    }
    try {
        std::shared_ptr<CatalogStore> store;
        if (auto err = get_catalog_store(ctx, store); !err.ok()) {
            return err;
        }
        int64_t usage = 0;
        return store->calculate_logical_usage(safe_string(coll_name), usage);
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_calc_logical_usage_and_quota_op");
    }
}

// ============================================================================
// Zones
// ============================================================================

irods::error db_reg_zone_op(irods::plugin_context& ctx,
                            const char* zone_name,
                            const char* zone_type,
                            const char* zone_conn_info,
                            const char* zone_comment) {
    if (zone_name == nullptr || *zone_name == '\0' || zone_type == nullptr || *zone_type == '\0') {
        return ERROR(CAT_INVALID_ARGUMENT, "Zone name and type are required");
    }
    if (!is_privileged_ctx(ctx)) {
        return ERROR(CAT_INSUFFICIENT_PRIVILEGE_LEVEL, "Zone registration requires rodsadmin");
    }
    try {
        std::shared_ptr<CatalogStore> store;
        if (auto err = get_catalog_store(ctx, store); !err.ok()) {
            return err;
        }
        zone z;
        z.name = safe_string(zone_name);
        z.type = safe_string(zone_type);
        z.connection = safe_string(zone_conn_info);
        z.comment = safe_string(zone_comment);
        return store->register_zone(z);
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_reg_zone_op");
    }
}

irods::error db_mod_zone_op(irods::plugin_context& ctx,
                            const char* zone_name,
                            const char* option,
                            const char* option_value) {
    if (zone_name == nullptr || *zone_name == '\0' || option == nullptr || *option == '\0' ||
        option_value == nullptr) {
        return ERROR(CAT_INVALID_ARGUMENT, "Invalid mod_zone arguments");
    }
    if (!is_privileged_ctx(ctx)) {
        return ERROR(CAT_INSUFFICIENT_PRIVILEGE_LEVEL, "Zone modification requires rodsadmin");
    }
    try {
        std::shared_ptr<CatalogStore> store;
        if (auto err = get_catalog_store(ctx, store); !err.ok()) {
            return err;
        }
        return store->modify_zone(
            safe_string(zone_name), safe_string(option), safe_string(option_value));
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_mod_zone_op");
    }
}

irods::error db_mod_zone_coll_acl_op(irods::plugin_context& ctx,
                                     const char* access_str,
                                     const char* user,
                                     const char* dir) {
    if (access_str == nullptr || user == nullptr || dir == nullptr) {
        return ERROR(CAT_INVALID_ARGUMENT, "Null mod_zone_coll_acl argument");
    }
    if (!is_privileged_ctx(ctx)) {
        return ERROR(CAT_INSUFFICIENT_PRIVILEGE_LEVEL, "Zone collection ACL requires rodsadmin");
    }
    try {
        std::shared_ptr<CatalogStore> store;
        if (auto err = get_catalog_store(ctx, store); !err.ok()) {
            return err;
        }
        std::string level = safe_string(access_str);
        if (level.starts_with("admin:")) {
            level.erase(0, 6);
        }
        return store->set_access(
            safe_string(user), store->get_local_zone_name(), safe_string(dir), level, false);
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_mod_zone_coll_acl_op");
    }
}

irods::error db_del_zone_op(irods::plugin_context& ctx, const char* zone_name) {
    if (zone_name == nullptr || *zone_name == '\0') {
        return ERROR(CAT_INVALID_ARGUMENT, "Zone name is required");
    }
    if (!is_privileged_ctx(ctx)) {
        return ERROR(CAT_INSUFFICIENT_PRIVILEGE_LEVEL, "Zone deletion requires rodsadmin");
    }
    try {
        std::shared_ptr<CatalogStore> store;
        if (auto err = get_catalog_store(ctx, store); !err.ok()) {
            return err;
        }
        return store->delete_zone(safe_string(zone_name));
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_del_zone_op");
    }
}

irods::error db_rename_local_zone_op(irods::plugin_context& ctx,
                                     const char* old_zone,
                                     const char* new_zone) {
    if (old_zone == nullptr || *old_zone == '\0' || new_zone == nullptr || *new_zone == '\0') {
        return ERROR(CAT_INVALID_ARGUMENT, "Old and new zone names are required");
    }
    if (!is_privileged_ctx(ctx)) {
        return ERROR(CAT_INSUFFICIENT_PRIVILEGE_LEVEL, "Zone rename requires rodsadmin");
    }
    try {
        std::shared_ptr<CatalogStore> store;
        if (auto err = get_catalog_store(ctx, store); !err.ok()) {
            return err;
        }
        return store->rename_local_zone(safe_string(old_zone), safe_string(new_zone));
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_rename_local_zone_op");
    }
}

// ============================================================================
// Specific Query Registration / Deletion
// ============================================================================

irods::error db_add_specific_query_op(irods::plugin_context& ctx,
                                      const char* sql,
                                      const char* alias) {
    if (sql == nullptr || *sql == '\0' || alias == nullptr || *alias == '\0') {
        return ERROR(CAT_INVALID_ARGUMENT, "Specific query SQL and alias are required");
    }
    if (!is_privileged_ctx(ctx)) {
        return ERROR(CAT_INSUFFICIENT_PRIVILEGE_LEVEL, "Adding specific query requires rodsadmin");
    }
    try {
        std::shared_ptr<CatalogStore> store;
        if (auto err = get_catalog_store(ctx, store); !err.ok()) {
            return err;
        }
        return store->register_specific_query(safe_string(alias), safe_string(sql));
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_add_specific_query_op");
    }
}

irods::error db_del_specific_query_op(irods::plugin_context& ctx, const char* sql_or_alias) {
    if (sql_or_alias == nullptr || *sql_or_alias == '\0') {
        return ERROR(CAT_INVALID_ARGUMENT, "Specific query alias is required");
    }
    if (!is_privileged_ctx(ctx)) {
        return ERROR(CAT_INSUFFICIENT_PRIVILEGE_LEVEL, "Deleting specific query requires rodsadmin");
    }
    try {
        std::shared_ptr<CatalogStore> store;
        if (auto err = get_catalog_store(ctx, store); !err.ok()) {
            return err;
        }
        return store->delete_specific_query(safe_string(sql_or_alias));
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_del_specific_query_op");
    }
}

} // namespace irods::morphekvg_plugin
