#pragma once

#include "irods/morphekvg/binary_key.hpp"
#include "irods/morphekvg/catalog_models.hpp"
#include "irods/morphekvg/catalog_store.hpp"

#include "irods/irods_database_constants.hpp"
#include "irods/irods_database_plugin.hpp"
#include "irods/irods_error.hpp"
#include "irods/irods_exception.hpp"
#include "irods/irods_plugin_context.hpp"
#include "irods/logical_quota_utilities.hpp"
#include "irods/objInfo.h"
#include "irods/atomic_apply_database_operations.hpp"
#include "irods/private/genquery2_sql.hpp"
#include "irods/rodsErrorTable.h"
#include "irods/rodsType.h"
#include "irods/rodsUser.h"
#include "irods/ruleExecSubmit.h"
#include "irods/specificQuery.h"

#include <dendron/ast.hpp>
#include <morphe/morphe.hpp>

#include <sys/types.h>

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace irods::morphekvg_plugin {

inline constexpr const char* kPluginStateProp = "irods_morphekvg_plugin_state";

/// Per-plugin-instance runtime state stored in `plugin_property_map`.
struct PluginState {
    std::mutex mu;
    std::shared_ptr<irods::morphekvg_catalog::CatalogStore> store;
    irods::morphekvg_catalog::CatalogConfig config;
    std::string instance_name;
    std::string context_string;
    bool connected = false;
    pid_t last_pid = 0;
    uint64_t seen_fork_gen = 0;

    // Session-scoped ticket and auth challenge state
    std::string session_ticket;
    std::string session_client_addr;
    std::string session_client_user;
    std::string session_client_zone;
    std::string prev_chal_sig;
};

// ----------------------------------------------------------------------------
// Fork-Safety & Config Loading (implemented in db_plugin.cpp)
// ----------------------------------------------------------------------------
void ensure_atfork_registered();

[[nodiscard]] irods::morphekvg_catalog::CatalogConfig load_catalog_config(
    const std::string& context_str);

irods::error get_plugin_state(irods::plugin_context& ctx,
                              std::shared_ptr<PluginState>& out_state);

irods::error get_catalog_store(irods::plugin_context& ctx,
                               std::shared_ptr<irods::morphekvg_catalog::CatalogStore>& out_store,
                               std::shared_ptr<PluginState>* out_state = nullptr);

irods::error ensure_connected(
    PluginState& state,
    std::shared_ptr<irods::morphekvg_catalog::CatalogStore>* out_store = nullptr);

// ----------------------------------------------------------------------------
// Shared Utilities (implemented in db_plugin.cpp)
// ----------------------------------------------------------------------------
[[nodiscard]] std::string safe_string(const char* s);
[[nodiscard]] std::string normalize_timestamp(std::string_view ts);
[[nodiscard]] std::string escape_json_string(std::string_view sv);

irods::error serialize_flat_rows_to_json(morphe::BufferView bv, std::string& out_json);

[[nodiscard]] std::string resolve_zone_from_ctx(
    irods::plugin_context& ctx,
    const irods::morphekvg_catalog::CatalogStore& store);

[[nodiscard]] std::string resolve_user_from_ctx(irods::plugin_context& ctx,
                                                const PluginState& state);

[[nodiscard]] bool is_privileged_ctx(irods::plugin_context& ctx) noexcept;

int decode_obfuscated_password(irods::plugin_context& ctx,
                               PluginState& state,
                               irods::morphekvg_catalog::CatalogStore& store,
                               const char* encoded,
                               char* out_buf,
                               std::size_t out_cap);

// ----------------------------------------------------------------------------
// Lifecycle, Config, Quotas, Zones & Specific-Query Admin (db_ops_lifecycle.cpp)
// ----------------------------------------------------------------------------
irods::error db_maintenance_start_op(irods::plugin_property_map& props);
irods::error db_maintenance_stop_op(irods::plugin_property_map& props);

irods::error db_start_op(irods::plugin_context& ctx);
irods::error db_stop_op(irods::plugin_context& ctx);
irods::error db_debug_op(irods::plugin_context& ctx, const char* mode);
irods::error db_open_op(irods::plugin_context& ctx);
irods::error db_close_op(irods::plugin_context& ctx);
irods::error db_commit_op(irods::plugin_context& ctx);
irods::error db_rollback_op(irods::plugin_context& ctx);
irods::error db_get_local_zone_op(irods::plugin_context& ctx, std::string* out_zone);
irods::error db_get_catalog_version_op(irods::plugin_context& ctx, int* out_version);
irods::error db_initialize_catalog_op(irods::plugin_context& ctx);

irods::error db_set_grid_configuration_value_op(irods::plugin_context& ctx,
                                                const char* ns,
                                                const char* option_name,
                                                const char* option_value);
irods::error db_get_grid_configuration_value_op(irods::plugin_context& ctx,
                                                const char* ns,
                                                const char* option_name,
                                                char* option_value,
                                                std::size_t option_value_size);

irods::error db_reg_server_load_op(irods::plugin_context& ctx,
                                   const char* host_name,
                                   const char* resc_name,
                                   const char* cpu_used,
                                   const char* mem_used,
                                   const char* swap_used,
                                   const char* runq_load,
                                   const char* disk_space,
                                   const char* net_input,
                                   const char* net_output);
irods::error db_purge_server_load_op(irods::plugin_context& ctx, const char* seconds_ago);
irods::error db_reg_server_load_digest_op(irods::plugin_context& ctx,
                                          const char* resc_name,
                                          const char* load_factor);
irods::error db_purge_server_load_digest_op(irods::plugin_context& ctx, const char* seconds_ago);

irods::error db_reg_token_op(irods::plugin_context& ctx,
                             const char* name_space,
                             const char* name,
                             const char* value,
                             const char* value2,
                             const char* value3,
                             const char* comment);
irods::error db_del_token_op(irods::plugin_context& ctx,
                             const char* name_space,
                             const char* name);

irods::error db_set_quota_op(irods::plugin_context& ctx,
                             const char* type,
                             const char* name,
                             const char* resc_name,
                             const char* limit);
irods::error db_check_quota_op(irods::plugin_context& ctx,
                               const char* user_name,
                               const char* resc_name,
                               rodsLong_t* out_usage,
                               int* out_status);
irods::error db_calc_usage_and_quota_op(irods::plugin_context& ctx);

irods::error db_set_logical_quota_op(irods::plugin_context& ctx,
                                     const char* coll_name,
                                     const char* byte_limit,
                                     const char* object_limit);
irods::error db_check_logical_quota_op(irods::plugin_context& ctx,
                                       const char* coll_name,
                                       irods::logical_quotas::quota_vector* out_quotas);
irods::error db_calc_logical_usage_and_quota_op(irods::plugin_context& ctx,
                                                const char* coll_name);

irods::error db_reg_zone_op(irods::plugin_context& ctx,
                            const char* zone_name,
                            const char* zone_type,
                            const char* zone_conn_info,
                            const char* zone_comment);
irods::error db_mod_zone_op(irods::plugin_context& ctx,
                            const char* zone_name,
                            const char* option,
                            const char* option_value);
irods::error db_mod_zone_coll_acl_op(irods::plugin_context& ctx,
                                     const char* access_str,
                                     const char* user,
                                     const char* dir);
irods::error db_del_zone_op(irods::plugin_context& ctx, const char* zone_name);
irods::error db_rename_local_zone_op(irods::plugin_context& ctx,
                                     const char* old_zone,
                                     const char* new_zone);

irods::error db_add_specific_query_op(irods::plugin_context& ctx,
                                      const char* sql,
                                      const char* alias);
irods::error db_del_specific_query_op(irods::plugin_context& ctx, const char* sql_or_alias);

// ----------------------------------------------------------------------------
// Dendron AST Query, GenQuery2, Auth & Access Read Ops (db_ops_query.cpp)
// ----------------------------------------------------------------------------
irods::error db_execute_dendron_ast_op(irods::plugin_context& ctx,
                                       const dendron::AstModule* ast,
                                       const irods::experimental::genquery2::options* opts,
                                       morphe::Buffer* output);

irods::error db_execute_genquery2_buffer_op(irods::plugin_context& ctx,
                                            const irods::experimental::genquery2::statement* stmt,
                                            const irods::experimental::genquery2::options* opts,
                                            morphe::Buffer* output);

irods::error db_execute_genquery2_op(irods::plugin_context& ctx,
                                     const irods::experimental::genquery2::statement* stmt,
                                     const irods::experimental::genquery2::options* opts,
                                     char** output);

irods::error db_specific_query_op(irods::plugin_context& ctx,
                                  specificQueryInp_t* spec_query_inp,
                                  genQueryOut_t* result);

irods::error db_check_auth_op(irods::plugin_context& ctx,
                              const char* scheme,
                              const char* challenge,
                              const char* response,
                              const char* user_name,
                              int* user_priv_level,
                              int* client_priv_level);

irods::error db_check_auth_credentials_op(irods::plugin_context& ctx,
                                          const char* username,
                                          const char* zone,
                                          const char* password,
                                          int* out_correct);

irods::error db_check_password_op(irods::plugin_context& ctx,
                                  const char* json_input,
                                  int* out_valid);

irods::error db_check_and_get_object_id_op(irods::plugin_context& ctx,
                                           const char* type,
                                           const char* name,
                                           const char* access);

irods::error db_check_permission_to_modify_data_object_op(irods::plugin_context& ctx,
                                                          rodsLong_t data_id);

irods::error db_check_data_object_access_op(irods::plugin_context& ctx,
                                            rodsLong_t data_id,
                                            const char* access_perm);

irods::error db_get_hierarchy_for_resc_op(irods::plugin_context& ctx,
                                          const std::string* resc_name,
                                          const std::string* zone_name,
                                          std::string* out_hierarchy);

// ----------------------------------------------------------------------------
// Atomic DML & Entity Mutation Ops (db_ops_dml.cpp)
// ----------------------------------------------------------------------------
irods::error db_atomic_apply_op(
    irods::plugin_context& ctx,
    const std::vector<irods::experimental::dml::operation_type>* ops);

irods::error db_reg_data_obj_op(irods::plugin_context& ctx, dataObjInfo_t* info);
irods::error db_mod_data_obj_meta_op(irods::plugin_context& ctx,
                                     dataObjInfo_t* info,
                                     keyValPair_t* reg_param);
irods::error db_rename_object_op(irods::plugin_context& ctx,
                                 rodsLong_t obj_id,
                                 const char* new_name);
irods::error db_move_object_op(irods::plugin_context& ctx,
                               rodsLong_t obj_id,
                               rodsLong_t target_coll_id);
irods::error db_reg_replica_op(irods::plugin_context& ctx,
                               dataObjInfo_t* src,
                               dataObjInfo_t* dst,
                               keyValPair_t* cond);
irods::error db_unreg_replica_op(irods::plugin_context& ctx,
                                 dataObjInfo_t* info,
                                 keyValPair_t* cond);
irods::error db_data_object_finalize_op(irods::plugin_context& ctx, const char* json_input);
irods::error db_update_replica_access_time_op(irods::plugin_context& ctx,
                                              const char* json_input,
                                              char** out_json);

irods::error db_reg_coll_op(irods::plugin_context& ctx, collInfo_t* info);
irods::error db_reg_coll_by_admin_op(irods::plugin_context& ctx, collInfo_t* info);
irods::error db_mod_coll_op(irods::plugin_context& ctx, collInfo_t* info);
irods::error db_del_coll_op(irods::plugin_context& ctx, collInfo_t* info);
irods::error db_del_coll_by_admin_op(irods::plugin_context& ctx, collInfo_t* info);
irods::error db_rename_coll_op(irods::plugin_context& ctx,
                               const char* old_name,
                               const char* new_name);

irods::error db_reg_resc_op(irods::plugin_context& ctx,
                            std::map<std::string, std::string>* resc_input);
irods::error db_mod_resc_op(irods::plugin_context& ctx,
                            const char* resc_name,
                            const char* option,
                            const char* value);
irods::error db_del_resc_op(irods::plugin_context& ctx, const char* resc_name, int dryrun);
irods::error db_add_child_resc_op(irods::plugin_context& ctx,
                                  std::map<std::string, std::string>* resc_input);
irods::error db_del_child_resc_op(irods::plugin_context& ctx,
                                  std::map<std::string, std::string>* resc_input);
irods::error db_update_resc_obj_count_op(irods::plugin_context& ctx,
                                         const std::string* resc_name,
                                         int delta);

irods::error db_reg_user_re_op(irods::plugin_context& ctx, userInfo_t* info);
irods::error db_del_user_re_op(irods::plugin_context& ctx, userInfo_t* info);
irods::error db_mod_user_op(irods::plugin_context& ctx,
                            const char* user_name,
                            const char* option,
                            const char* value);
irods::error db_mod_group_op(irods::plugin_context& ctx,
                             const char* group_name,
                             const char* option,
                             const char* user_name,
                             const char* zone_name);
irods::error db_update_pam_password_op(irods::plugin_context& ctx,
                                       const char* user_name,
                                       int ttl,
                                       const char* test_time,
                                       char** password_buffer,
                                       std::size_t password_buffer_size);
irods::error db_make_temp_pw_op(irods::plugin_context& ctx,
                                char* pw_value_to_hash,
                                const char* other_user);
irods::error db_make_limited_pw_op(irods::plugin_context& ctx,
                                   int ttl,
                                   char* pw_value_to_hash);
irods::error db_make_session_token_op(irods::plugin_context& ctx,
                                      const char* json_input,
                                      char** out_token);
irods::error db_check_session_token_op(irods::plugin_context& ctx,
                                       const char* json_input,
                                       int* out_valid);
irods::error db_remove_session_tokens_op(irods::plugin_context& ctx, const char* json_input);
irods::error db_remove_password_op(irods::plugin_context& ctx, const char* json_input);

irods::error db_set_avu_metadata_op(irods::plugin_context& ctx,
                                    const char* type,
                                    const char* target,
                                    const char* attr,
                                    const char* val,
                                    const char* units,
                                    const KeyValPair* cond_input);
irods::error db_add_avu_metadata_op(irods::plugin_context& ctx,
                                    const char* type,
                                    const char* target,
                                    const char* attr,
                                    const char* val,
                                    const char* units,
                                    const KeyValPair* cond_input);
irods::error db_del_avu_metadata_op(irods::plugin_context& ctx,
                                    int option,
                                    const char* type,
                                    const char* target,
                                    const char* attr,
                                    const char* val,
                                    const char* units,
                                    int no_commit,
                                    const KeyValPair* cond_input);
irods::error db_mod_avu_metadata_op(irods::plugin_context& ctx,
                                    const char* type,
                                    const char* target,
                                    const char* attr,
                                    const char* val,
                                    const char* units_or_arg0,
                                    const char* arg1,
                                    const char* arg2,
                                    const char* arg3,
                                    const KeyValPair* cond_input);
irods::error db_copy_avu_metadata_op(irods::plugin_context& ctx,
                                     const char* src_type,
                                     const char* dst_type,
                                     const char* src_name,
                                     const char* dst_name,
                                     const KeyValPair* cond_input);
irods::error db_del_unused_avus_op(irods::plugin_context& ctx);

irods::error db_mod_access_control_op(irods::plugin_context& ctx,
                                      int recursive,
                                      const char* access_level,
                                      const char* user_name,
                                      const char* zone_name,
                                      const char* path);
irods::error db_mod_access_control_resc_op(irods::plugin_context& ctx,
                                           int recursive,
                                           const char* access_level,
                                           const char* user_name,
                                           const char* zone_name,
                                           const char* resc_name);

irods::error db_mod_ticket_op(irods::plugin_context& ctx,
                              const char* op_name,
                              const char* ticket_string,
                              const char* arg3,
                              const char* arg4,
                              const char* arg5,
                              const KeyValPair* cond_input);
irods::error db_update_ticket_write_byte_count_op(irods::plugin_context& ctx,
                                                  rodsLong_t data_id,
                                                  rodsLong_t bytes);

irods::error db_reg_rule_exec_op(irods::plugin_context& ctx, ruleExecSubmitInp_t* info);
irods::error db_mod_rule_exec_op(irods::plugin_context& ctx,
                                 const char* rule_exec_id,
                                 keyValPair_t* reg_param);
irods::error db_del_rule_exec_op(irods::plugin_context& ctx, const char* rule_exec_id);
irods::error db_delay_rule_lock_op(irods::plugin_context& ctx,
                                   const char* rule_id,
                                   const char* lock_host,
                                   int lock_host_pid);
irods::error db_delay_rule_unlock_op(irods::plugin_context& ctx, const char* rule_ids);
irods::error db_get_delay_rule_info_op(irods::plugin_context& ctx,
                                       const char* rule_id,
                                       std::vector<std::string>* out_info);

} // namespace irods::morphekvg_plugin
