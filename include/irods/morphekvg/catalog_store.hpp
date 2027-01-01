#pragma once

#include "irods/morphekvg/binary_key.hpp"
#include "irods/morphekvg/catalog_models.hpp"
#include "irods/morphekvg/dendron_query_compiler.hpp"

#include "irods/irods_error.hpp"
#include "irods/private/genquery2_sql.hpp"

#include <dendron/ast.hpp>
#include <morphe/morphe.hpp>
#include <morphekvg/remote_client.hpp>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace irods::morphekvg_catalog {

class CatalogImpl;

/// Modular iRODS catalog persistence & query store backed by MorpheKVG + Dendron.
class CatalogStore {
public:
    explicit CatalogStore(CatalogConfig cfg = {});
    ~CatalogStore();

    CatalogStore(const CatalogStore&) = delete;
    CatalogStore& operator=(const CatalogStore&) = delete;

    // ------------------------------------------------------------------------
    // Lifecycle, Client, Sequences & Resolution
    // ------------------------------------------------------------------------
    irods::error connect();
    void disconnect();
    [[nodiscard]] bool is_connected() const noexcept;
    void reset_after_fork();

    irods::error initialize_catalog();
    irods::error get_catalog_version(int& out_version);
    irods::error get_next_sequence_value(std::string_view seq_name, uint64_t& out_val);

    [[nodiscard]] snowflake_id_t make_id(EntityType type, uint64_t irods_id) const noexcept;
    [[nodiscard]] snowflake_id_t resolve_id_from_index(EntityType type,
                                                       std::string_view attr,
                                                       std::string_view value);
    irods::error resolve_path(std::string_view path,
                              snowflake_id_t& out_sid,
                              EntityType& out_type);
    [[nodiscard]] snowflake_id_t resolve_target_entity_sid(std::string_view type,
                                                           std::string_view target_id_or_name);
    [[nodiscard]] snowflake_id_t get_zone_id(std::string_view zname = "");
    [[nodiscard]] std::string get_local_zone_name() const;
    [[nodiscard]] uint16_t get_cluster_id() const noexcept;
    [[nodiscard]] morphekvg::RemoteClient* get_client() const noexcept;

    [[nodiscard]] uint64_t rpc_count() const noexcept;
    void reset_rpc_count() noexcept;

    [[nodiscard]] static uint64_t get_write_generation() noexcept;
    static void bump_write_generation() noexcept;
    static void reset_caches();

    // ------------------------------------------------------------------------
    // Zones
    // ------------------------------------------------------------------------
    irods::error register_zone(const zone& z);
    irods::error modify_zone(std::string_view name, std::string_view prop, std::string_view value);
    irods::error delete_zone(std::string_view name);
    irods::error rename_local_zone(std::string_view old_name, std::string_view new_name);

    // ------------------------------------------------------------------------
    // Users, Groups & Authentication
    // ------------------------------------------------------------------------
    irods::error register_user(const user& usr, user_id_t& out_id);
    irods::error modify_user(std::string_view user_name,
                             std::string_view prop,
                             std::string_view value,
                             std::string_view zone = "");
    irods::error delete_user(std::string_view user_name, std::string_view zone = "");
    [[nodiscard]] snowflake_id_t resolve_user(std::string_view user_name,
                                              std::string_view zone = "");

    irods::error check_auth(std::string_view user_name, std::string_view zone, int& out_priv);
    irods::error get_user_password_and_priv(std::string_view user_name,
                                            std::string_view zone,
                                            std::string& out_pw,
                                            int& out_priv);
    irods::error check_auth_credentials(std::string_view user_name,
                                        std::string_view zone,
                                        std::string_view password,
                                        bool& out_correct);
    irods::error make_temp_password(std::string_view user_name,
                                    std::string_view zone,
                                    std::string& out_temp_pw);
    irods::error make_limited_password(std::string_view user_name,
                                       std::string_view zone,
                                       int ttl_seconds,
                                       std::string& out_temp_pw);
    irods::error update_pam_password(std::string_view user_name,
                                     std::string_view zone,
                                     std::string_view new_pw,
                                     int ttl_seconds = 0);
    irods::error remove_password(std::string_view user_name, std::string_view zone = "");

    irods::error add_user_to_group(std::string_view user_name,
                                   std::string_view zone,
                                   std::string_view group_name);
    irods::error remove_user_from_group(std::string_view user_name,
                                        std::string_view zone,
                                        std::string_view group_name);

    irods::error make_session_token(std::string_view user_name,
                                    std::string_view zone,
                                    std::string_view token,
                                    int ttl_seconds = 0);
    irods::error check_session_token(std::string_view user_name,
                                     std::string_view zone,
                                     std::string_view token,
                                     bool& out_valid);
    irods::error remove_session_tokens(std::string_view user_name,
                                       std::string_view zone = "",
                                       bool expired_only = false);

    // ------------------------------------------------------------------------
    // Resources
    // ------------------------------------------------------------------------
    irods::error register_resource(const resource& resc, resc_id_t& out_id);
    irods::error modify_resource(snowflake_id_t sid,
                                 std::string_view prop,
                                 std::string_view value);
    irods::error delete_resource(snowflake_id_t sid);
    irods::error resolve_resource_name(std::string_view name, snowflake_id_t& out_sid);
    irods::error add_child_resource(std::string_view parent_name,
                                    std::string_view child_name,
                                    std::string_view context = "");
    irods::error remove_child_resource(std::string_view parent_name,
                                       std::string_view child_name);
    irods::error get_hierarchy_for_resource(std::string_view name, std::string& out_hier);
    irods::error update_resource_object_count(resc_id_t resc_id, int delta);

    // ------------------------------------------------------------------------
    // Collections
    // ------------------------------------------------------------------------
    irods::error register_collection(const collection& coll, coll_id_t& out_id);
    irods::error modify_collection(coll_id_t coll_id,
                                   std::string_view prop,
                                   std::string_view value);
    irods::error rename_collection(std::string_view old_name, std::string_view new_name);
    irods::error delete_collection(coll_id_t coll_id,
                                   snowflake_id_t resolved_sid = 0,
                                   std::string_view resolved_payload = "");
    irods::error is_collection_empty(coll_id_t coll_id, bool& out_is_empty);
    irods::error get_collection_subtree_ids(snowflake_id_t coll_sid,
                                            std::vector<snowflake_id_t>& out_ids);
    irods::error get_child_collection_ids(snowflake_id_t parent_sid,
                                          std::string_view parent_path,
                                          std::vector<snowflake_id_t>& out_ids);
    /// Batched recursive subtree delete (`irm -rf` fast path): uses prefix scan + multi-read +
    /// chunked atomic `MutationBatch` commits with complete AVU `PropertyIndex` cleanup.
    irods::error delete_collection_subtree_batched(std::string_view coll_path,
                                                   size_t* out_deleted_objects = nullptr,
                                                   size_t* out_deleted_collections = nullptr);

    // ------------------------------------------------------------------------
    // Data Objects & Replicas
    // ------------------------------------------------------------------------
    irods::error register_data_object(const data_object& obj,
                                      data_id_t& out_id,
                                      const replica* initial_repl = nullptr,
                                      bool skip_existence_check = false);
    irods::error delete_data_object(data_id_t id);
    irods::error modify_data_object(data_id_t obj_id,
                                    std::string_view prop,
                                    std::string_view value);
    irods::error rename_object(uint64_t obj_id, std::string_view new_name);
    irods::error move_data_object(data_id_t obj_id, coll_id_t target_coll_id);
    irods::error register_replica(const replica& repl);
    irods::error unregister_replica(data_id_t data_id, uint32_t repl_num);
    irods::error update_replica_access_time(data_id_t data_id,
                                            uint32_t repl_num,
                                            std::string_view access_time);
    irods::error modify_replicas_for_data_object(
        data_id_t obj_id,
        uint32_t repl_num,
        std::string_view resc_hier,
        const std::vector<std::pair<std::string, std::string>>& updates,
        bool all_repl_status,
        bool all_replicas = false);
    irods::error modify_data_object_and_replica(
        data_id_t data_id,
        uint32_t repl_num,
        std::string_view resc_hier,
        const std::vector<std::pair<std::string, std::string>>& updates,
        bool all_repl_status,
        bool all_replicas = false);
    [[nodiscard]] uint32_t get_next_replica_number(data_id_t data_id);
    irods::error finalize_data_object(data_id_t data_id,
                                      uint32_t repl_num,
                                      int64_t data_size,
                                      std::string_view checksum,
                                      std::string_view repl_status,
                                      std::string_view modify_ts = "");

    // ------------------------------------------------------------------------
    // Metadata (AVUs) — with atomic MorpheKVG PropertyIndex maintenance
    // ------------------------------------------------------------------------
    irods::error add_avu_metadata(std::string_view type,
                                  std::string_view target_id,
                                  const avu& metadata);
    irods::error delete_avu_metadata(std::string_view type,
                                     std::string_view target_id,
                                     const avu& metadata,
                                     int option = 0);
    irods::error modify_avu_metadata(std::string_view type,
                                     std::string_view target_id,
                                     const avu& old_avu,
                                     const avu& new_avu);
    irods::error copy_avu_metadata(std::string_view src_type,
                                   std::string_view src_id,
                                   std::string_view dst_type,
                                   std::string_view dst_id);
    irods::error set_avu_metadata(std::string_view type,
                                  std::string_view target_id,
                                  const avu& metadata);
    irods::error delete_unused_avus(size_t* out_deleted = nullptr);

    // ------------------------------------------------------------------------
    // Access Control (ACLs)
    // ------------------------------------------------------------------------
    irods::error set_access(std::string_view user_name,
                            std::string_view zone,
                            std::string_view target_path,
                            std::string_view level,
                            bool recursive = false);
    irods::error set_resource_access(std::string_view user_name,
                                     std::string_view zone,
                                     std::string_view resc_name,
                                     std::string_view level);
    irods::error check_permission(snowflake_id_t user_sid,
                                  snowflake_id_t target_sid,
                                  std::string_view level,
                                  bool& out_allowed,
                                  bool check_parents = true);
    irods::error check_permission_to_modify_data_object(snowflake_id_t user_sid,
                                                        snowflake_id_t target_sid,
                                                        bool& out_allowed);
    irods::error get_collection_acls(std::string_view coll_name,
                                     std::vector<AclEntry>& out_acls);

    // ------------------------------------------------------------------------
    // Tickets
    // ------------------------------------------------------------------------
    irods::error create_ticket(uint64_t ticket_id,
                               std::string_view ticket_string,
                               std::string_view ticket_type,
                               snowflake_id_t target_sid,
                               EntityType target_type,
                               snowflake_id_t user_sid,
                               std::string_view user_name,
                               std::string_view target_path = "");
    irods::error delete_ticket(std::string_view ticket_string,
                               std::string_view calling_user = "",
                               bool is_admin = false);
    irods::error modify_ticket(std::string_view ticket_string,
                               std::string_view op,
                               std::string_view arg1,
                               std::string_view arg2 = "",
                               std::string_view calling_user = "",
                               bool is_admin = false);
    irods::error get_ticket_restrictions(
        std::string_view ticket_id_or_str,
        std::string_view restriction_type,
        std::vector<std::pair<std::string, std::string>>& out_restrictions);
    irods::error validate_ticket(std::string_view ticket_str,
                                 std::string_view client_user,
                                 std::string_view client_host,
                                 std::string* out_target_path = nullptr,
                                 std::string* out_target_type = nullptr);
    irods::error check_ticket_access(std::string_view ticket_str,
                                     snowflake_id_t obj_sid,
                                     std::string_view access_type,
                                     std::string_view client_user,
                                     std::string_view client_host);
    irods::error update_ticket_write_bytes(std::string_view ticket_str,
                                           snowflake_id_t obj_sid,
                                           int64_t bytes);
    irods::error increment_ticket_uses(std::string_view ticket_str, uint64_t data_id);
    void reset_ticket_session_state();

    // ------------------------------------------------------------------------
    // Tokens, Quotas, Logical Quotas, ServerLoad, GridConfig, Rules, SpecificQueries
    // ------------------------------------------------------------------------
    irods::error register_token(std::string_view name,
                                std::string_view value,
                                std::string_view namespace_str);
    irods::error delete_token(std::string_view name, std::string_view namespace_str);

    irods::error set_quota(std::string_view user_name, std::string_view resc_name, int64_t limit);
    irods::error check_quota(std::string_view user_name,
                             std::string_view resc_name,
                             int64_t& out_usage,
                             int64_t& out_limit);
    irods::error calculate_usage(std::string_view user_name,
                                 std::string_view resc_name,
                                 int64_t& out_usage);

    irods::error set_logical_quota(std::string_view coll_name, int64_t limit);
    irods::error check_logical_quota(std::string_view coll_name,
                                     int64_t& out_usage,
                                     int64_t& out_limit);
    irods::error calculate_logical_usage(std::string_view coll_name, int64_t& out_usage);

    irods::error register_server_load(std::string_view host, int load);
    irods::error purge_server_load(std::string_view host);

    irods::error set_grid_configuration_value(std::string_view key, std::string_view value);
    irods::error get_grid_configuration_value(std::string_view key, std::string& out_value);

    irods::error register_rule_execution(const rule_exec& re, uint64_t& out_id);
    irods::error get_rule_execution(uint64_t id, rule_exec& out_re);
    irods::error lock_rule_execution(uint64_t id,
                                     std::string_view lock_host,
                                     int lock_host_pid);
    irods::error unlock_rule_execution(uint64_t id);
    irods::error delete_rule_execution(uint64_t id);

    irods::error register_specific_query(std::string_view alias, std::string_view sql);
    irods::error delete_specific_query(std::string_view alias);
    irods::error has_specific_query(std::string_view alias_or_sql, bool& out_has);

    // ------------------------------------------------------------------------
    // Dendron-Native Queries & DML
    // ------------------------------------------------------------------------
    irods::error execute_dendron_query(
        const dendron::AstModule& ast,
        const irods::experimental::genquery2::options* opts,
        morphe::Buffer& out_buf,
        const std::vector<uint64_t>& explicit_starts = {},
        std::string_view client_host = {});

    irods::error execute_dendron_query_to_resultset(
        const dendron::AstModule& ast,
        ResultSet& out_rs,
        const irods::experimental::genquery2::options* opts = nullptr,
        const std::vector<uint64_t>& explicit_starts = {},
        std::string_view client_host = {});

    irods::error execute_dendron_dml(const dendron::AstModule& ast, morphe::Buffer& out_buf);
    irods::error execute_dendron_dml_batch(const dendron::AstModule& ast);

private:
    std::unique_ptr<CatalogImpl> impl_;
};

} // namespace irods::morphekvg_catalog
