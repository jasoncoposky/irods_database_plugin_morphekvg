#include "plugin_internal.hpp"

#include "irods/authenticate.h"
#include "irods/filesystem/path.hpp"
#include "irods/genquery2_dendron_dialect.hpp"
#include "irods/irods_children_parser.hpp"
#include "irods/irods_random.hpp"
#include "irods/irods_resource_constants.hpp"
#include "irods/obf.h"
#include "irods/rcMisc.h"
#include "irods/rodsLog.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <strings.h>
#include <utility>
#include <vector>

namespace irods::morphekvg_plugin {

using namespace irods::morphekvg_catalog;
using namespace morphe::literals;
namespace gq2 = irods::experimental::genquery2;
namespace dml = irods::experimental::dml;

namespace {

struct ScrubBuffer {
    void* ptr;
    size_t len;
    ~ScrubBuffer() {
        if (ptr != nullptr && len > 0) {
            ::explicit_bzero(ptr, len);
        }
    }
};

struct ScrubString {
    std::string& str;
    ~ScrubString() {
        if (!str.empty()) {
            ::explicit_bzero(str.data(), str.size());
        }
    }
};

std::optional<uint64_t> parse_u64_strict(std::string_view sv) noexcept {
    if (sv.empty()) return std::nullopt;
    uint64_t v = 0;
    const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), v);
    if (ec != std::errc{} || ptr != sv.data() + sv.size()) return std::nullopt;
    return v;
}

std::optional<int64_t> parse_i64_strict(std::string_view sv) noexcept {
    if (sv.empty()) return std::nullopt;
    int64_t v = 0;
    const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), v);
    if (ec != std::errc{} || ptr != sv.data() + sv.size()) return std::nullopt;
    return v;
}

uint64_t read_node_numeric_id(CatalogStore& store, snowflake_id_t sid) {
    if (sid == 0 || store.get_client() == nullptr) {
        return 0;
    }
    const auto raw = store.get_client()->get_node_payload(store.get_cluster_id(), sid);
    if (!raw || raw->size() < morphe::config::node_size) {
        return 0;
    }
    return static_cast<uint64_t>(raw->view().try_get_i64(0, "id"_hk).value_or(0));
}

std::string read_node_name(CatalogStore& store, snowflake_id_t sid) {
    if (sid == 0 || store.get_client() == nullptr) {
        return {};
    }
    const auto raw = store.get_client()->get_node_payload(store.get_cluster_id(), sid);
    if (!raw || raw->size() < morphe::config::node_size) {
        return {};
    }
    if (auto sv = raw->view().try_get_str(0, "n"_hk)) {
        return std::string(*sv);
    }
    return {};
}

int check_mod_avu_arg_type(const char* arg) noexcept {
    if (arg == nullptr || *arg == '\0') {
        return CAT_INVALID_ARGUMENT;
    }
    if (arg[1] != ':') {
        return 0;
    }
    switch (arg[0]) {
        case 'n': return 1;
        case 'v': return 2;
        case 'u': return 3;
        default:  return 0;
    }
}

irods::error check_avu_access(irods::plugin_context& ctx,
                              PluginState& state,
                              CatalogStore& store,
                              const char* type,
                              const char* target,
                              const char* req_level,
                              const KeyValPair* cond_input,
                              snowflake_id_t& out_target_sid) {
    out_target_sid = 0;
    if (type == nullptr || *type == '\0' || target == nullptr || *target == '\0') {
        return ERROR(CAT_INVALID_ARGUMENT, "AVU type and target are required");
    }

    const std::string type_s = safe_string(type);
    const std::string target_s = safe_string(target);

    const bool is_resc = (type_s == "-r" || type_s == "-R" || type_s == "Resource" || type_s == "resc");
    const bool is_user = (type_s == "-u" || type_s == "-U" || type_s == "User" || type_s == "user");
    const bool is_data = (type_s == "-d" || type_s == "-D" || type_s == "DataObject" || type_s == "data");
    const bool is_coll = (type_s == "-c" || type_s == "-C" || type_s == "Collection" || type_s == "coll");

    if (!is_resc && !is_user && !is_data && !is_coll) {
        return ERROR(CAT_INVALID_ARGUMENT, "Invalid AVU object type: " + type_s);
    }

    const bool admin_kw = (cond_input != nullptr &&
                           getValByKey(const_cast<KeyValPair*>(cond_input), ADMIN_KW) != nullptr);
    const bool is_priv = is_privileged_ctx(ctx);
    if (admin_kw && !is_priv) {
        return ERROR(CAT_INSUFFICIENT_PRIVILEGE_LEVEL, "Insufficient privileges for admin mode");
    }

    if (ctx.comm() != nullptr && (is_resc || is_user) && !is_priv) {
        return ERROR(CAT_INSUFFICIENT_PRIVILEGE_LEVEL,
                     "Modifying resource/user metadata requires rodsadmin");
    }

    out_target_sid = store.resolve_target_entity_sid(type_s, target_s);
    if (out_target_sid == 0) {
        if (is_resc) return ERROR(CAT_INVALID_RESOURCE, "Resource not found: " + target_s);
        if (is_user) return ERROR(CAT_INVALID_USER, "User not found: " + target_s);
        if (is_data) return ERROR(CAT_UNKNOWN_FILE, "Data object not found: " + target_s);
        return ERROR(CAT_UNKNOWN_COLLECTION, "Collection not found: " + target_s);
    }

    if (ctx.comm() == nullptr || (admin_kw && is_priv) || is_resc || is_user) {
        return SUCCESS();
    }

    const std::string user_name = resolve_user_from_ctx(ctx, state);
    const std::string user_zone = resolve_zone_from_ctx(ctx, store);
    const snowflake_id_t usid = store.resolve_user(user_name, user_zone);
    if (usid == 0) {
        return ERROR(CAT_INVALID_USER, "Unknown user: " + user_name);
    }

    bool allowed = false;
    auto err = store.check_permission(usid, out_target_sid, safe_string(req_level), allowed, false);
    if (!err.ok()) {
        return err;
    }
    if (!allowed) {
        return ERROR(CAT_NO_ACCESS_PERMISSION, "User does not have permission on " + target_s);
    }
    return SUCCESS();
}

uint64_t json_u64_or(const nlohmann::json& j, const char* key, uint64_t def = 0) {
    if (!j.is_object() || !j.contains(key)) return def;
    const auto& v = j.at(key);
    if (v.is_number_unsigned()) return v.get<uint64_t>();
    if (v.is_number_integer()) {
        const auto iv = v.get<int64_t>();
        return iv > 0 ? static_cast<uint64_t>(iv) : def;
    }
    if (v.is_string()) {
        return parse_u64_strict(v.get_ref<const std::string&>()).value_or(def);
    }
    return def;
}

std::string json_str_or(const nlohmann::json& j, const char* key, std::string_view def = "") {
    if (!j.is_object() || !j.contains(key)) return std::string(def);
    const auto& v = j.at(key);
    if (v.is_string()) return v.get<std::string>();
    if (v.is_number_integer()) return std::to_string(v.get<int64_t>());
    if (v.is_number_unsigned()) return std::to_string(v.get<uint64_t>());
    return std::string(def);
}

std::string canonicalize_data_update_key(std::string_view kw) {
    if (kw == DATA_SIZE_KW || kw == "dataSize") return "data_size";
    if (kw == CHKSUM_KW || kw == "chksum") return "data_checksum";
    if (kw == REPL_STATUS_KW || kw == "replStatus") return "repl_status";
    if (kw == FILE_PATH_KW || kw == "filePath") return "data_path";
    if (kw == RESC_HIER_STR_KW || kw == "rescHier") return "resc_hier";
    if (kw == "rescId") return "resc_id";
    if (kw == DATA_MODIFY_KW || kw == "dataModify") return "modify_ts";
    if (kw == DATA_COMMENTS_KW || kw == "dataComments" || kw == "r_comment") return "comments";
    if (kw == DATA_EXPIRY_KW || kw == "dataExpiry" || kw == "ex") return "expiry";
    if (kw == DATA_TYPE_KW || kw == "dataType") return "data_type_name";
    if (kw == DATA_MODE_KW || kw == "dataMode") return "data_mode";
    if (kw == DATA_ACCESS_TIME_KW || kw == "dataAccessTime") return "access_time";
    if (kw == DATA_OWNER_KW || kw == "dataOwnerName") return "data_owner_name";
    if (kw == DATA_OWNER_ZONE_KW || kw == "dataOwnerZone") return "data_owner_zone";
    return std::string(kw);
}

std::string canonicalize_coll_update_key(std::string_view kw) {
    if (kw == "collectionType" || kw == "collType") return "type";
    if (kw == "collectionInfo1" || kw == "collInfo1") return "info1";
    if (kw == "collectionInfo2" || kw == "collInfo2") return "info2";
    if (kw == "collectionInheritance" || kw == "collInheritance") return "inheritance";
    if (kw == "collComments" || kw == "collectionComments") return "comments";
    if (kw == "collectionMtime" || kw == "collModify") return "modify_ts";
    return std::string(kw);
}

} // namespace

// ============================================================================
// Atomic DML Batch (Lowered Directly to Dendron AST)
// ============================================================================

irods::error db_atomic_apply_op(irods::plugin_context& ctx,
                                const std::vector<dml::operation_type>* ops) {
    if (ops == nullptr) {
        return ERROR(SYS_INTERNAL_NULL_INPUT_ERR, "Null operations pointer");
    }
    if (!is_privileged_ctx(ctx)) {
        return ERROR(CAT_INSUFFICIENT_PRIVILEGE_LEVEL,
                     "Atomic DML apply requires rodsadmin privilege");
    }
    if (ops->empty()) {
        return SUCCESS();
    }

    try {
        std::shared_ptr<CatalogStore> store;
        if (auto err = get_catalog_store(ctx, store); !err.ok()) {
            return err;
        }
        const auto ast_res = gq2::dml_batch_to_dendron_ast(*ops);
        if (!ast_res.ok()) {
            const std::string msg = !ast_res.diagnostics().empty()
                                        ? ast_res.diagnostics().front().message
                                        : std::string("Failed to lower DML batch to Dendron AST");
            return ERROR(SYS_INVALID_INPUT_PARAM, msg);
        }
        return store->execute_dendron_dml_batch(ast_res.value());
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_atomic_apply_op");
    }
}

// ============================================================================
// Data Objects & Replicas
// ============================================================================

irods::error db_reg_data_obj_op(irods::plugin_context& ctx, dataObjInfo_t* info) {
    if (info == nullptr) {
        return ERROR(SYS_INVALID_INPUT_PARAM, "Null dataObjInfo_t");
    }

    try {
        std::shared_ptr<CatalogStore> store;
        std::shared_ptr<PluginState> state;
        if (auto err = get_catalog_store(ctx, store, &state); !err.ok()) {
            return err;
        }

        const std::string full_path = safe_string(info->objPath);
        if (full_path.empty()) {
            return ERROR(CAT_INVALID_ARGUMENT, "Empty objPath in db_reg_data_obj_op");
        }

        const irods::experimental::filesystem::path p(full_path);
        const std::string obj_name = p.object_name().string();
        const std::string parent_path = p.parent_path().string();

        EntityType parent_type = EntityType::Collection;
        snowflake_id_t parent_sid = 0;
        if (!store->resolve_path(parent_path, parent_sid, parent_type).ok() || parent_sid == 0 ||
            parent_type != EntityType::Collection) {
            return ERROR(CAT_UNKNOWN_COLLECTION, "Parent collection unknown: " + parent_path);
        }

        uint64_t coll_id = (info->collId > 0) ? static_cast<uint64_t>(info->collId)
                                              : read_node_numeric_id(*store, parent_sid);
        info->collId = static_cast<rodsLong_t>(coll_id);

        if (!is_privileged_ctx(ctx)) {
            const std::string caller = resolve_user_from_ctx(ctx, *state);
            const std::string caller_zone = resolve_zone_from_ctx(ctx, *store);
            bool allowed = false;

            std::string ticket;
            std::string caddr;
            {
                std::lock_guard<std::mutex> lock(state->mu);
                ticket = state->session_ticket;
                caddr = state->session_client_addr;
            }
            if (!ticket.empty()) {
                auto terr = store->check_ticket_access(ticket, parent_sid, "write", caller, caddr);
                if (terr.ok()) {
                    allowed = true;
                } else {
                    std::string tpath;
                    std::string ttype;
                    auto vret = store->validate_ticket(ticket, caller, caddr, &tpath, &ttype);
                    if (!vret.ok()) return vret;
                    if (ttype != "write") {
                        return ERROR(CAT_NO_ACCESS_PERMISSION, "Ticket is read-only");
                    }
                    if (tpath == full_path || tpath == parent_path ||
                        full_path.starts_with(tpath == "/" ? "/" : (tpath + "/"))) {
                        allowed = true;
                    } else {
                        return ERROR(CAT_TICKET_INVALID, "Ticket does not apply to this path");
                    }
                }
            } else {
                const snowflake_id_t usid = store->resolve_user(caller, caller_zone);
                if (usid != 0) {
                    (void)store->check_permission(usid, parent_sid, "write", allowed);
                }
            }
            if (!allowed) {
                return ERROR(CAT_NO_ACCESS_PERMISSION,
                             "User does not have permission to register data object in collection");
            }
        }

        // Check existing path before allocating ID
        {
            EntityType existing_type = EntityType::DataObject;
            snowflake_id_t existing_sid = 0;
            if (store->resolve_path(full_path, existing_sid, existing_type).ok() &&
                existing_sid != 0) {
                if (existing_type == EntityType::Collection) {
                    return ERROR(CAT_NAME_EXISTS_AS_COLLECTION,
                                 "Collection already exists with name: " + full_path);
                }
                return ERROR(CATALOG_ALREADY_HAS_ITEM_BY_THAT_NAME,
                             "Data object already exists: " + full_path);
            }
        }

        data_object obj;
        obj.id = (info->dataId > 0) ? static_cast<data_id_t>(info->dataId) : 0;
        obj.coll_id = coll_id;
        obj.name = obj_name;
        obj.coll_name = parent_path;
        obj.full_path = full_path;
        obj.size = (info->dataSize > 0) ? static_cast<uint64_t>(info->dataSize) : 0;
        obj.owner_name = safe_string(info->dataOwnerName);
        if (obj.owner_name.empty()) {
            obj.owner_name = resolve_user_from_ctx(ctx, *state);
        }
        obj.owner_zone = safe_string(info->dataOwnerZone);
        if (obj.owner_zone.empty()) {
            obj.owner_zone = resolve_zone_from_ctx(ctx, *store);
        }
        obj.expiry = safe_string(info->dataExpiry);
        if (obj.expiry.empty()) {
            obj.expiry = "00000000000";
            std::strncpy(info->dataExpiry, "00000000000", sizeof(info->dataExpiry) - 1);
        }
        obj.mode = safe_string(info->dataMode);
        obj.version = safe_string(info->version);
        obj.comments = safe_string(info->dataComments);
        obj.create_ts = normalize_timestamp(safe_string(info->dataCreate));
        obj.modify_ts = normalize_timestamp(safe_string(info->dataModify));
        obj.type = safe_string(info->dataType);
        if (obj.type.empty()) obj.type = "generic";
        obj.checksum = safe_string(info->chksum);
        obj.status = safe_string(info->statusString);

        if (obj.id == 0) {
            if (auto err = store->get_next_sequence_value("R_DATA_MAIN", obj.id); !err.ok()) {
                return err;
            }
        }

        replica repl;
        repl.data_id = obj.id;
        repl.replica_number = (info->replNum >= 0) ? static_cast<uint32_t>(info->replNum) : 0;
        repl.resource_id = (info->rescId > 0) ? static_cast<resc_id_t>(info->rescId) : 0;
        repl.physical_path = safe_string(info->filePath);
        repl.resc_hier = safe_string(info->rescHier);
        if (repl.resc_hier.empty() && info->rescName[0] != '\0') {
            repl.resc_hier = safe_string(info->rescName);
        }
        if (repl.resc_hier.empty()) {
            repl.resc_hier = state->config.default_resource;
        }
        repl.status = std::to_string(info->replStatus);
        repl.checksum = obj.checksum;
        repl.modify_ts = obj.modify_ts;
        repl.size = static_cast<int64_t>(info->dataSize);
        repl.comments = obj.comments;

        std::string leaf_resc =
            (info->rescName[0] != '\0') ? safe_string(info->rescName) : repl.resc_hier;
        if (const auto sep = leaf_resc.rfind(';'); sep != std::string::npos) {
            leaf_resc = leaf_resc.substr(sep + 1);
        }
        if (repl.resource_id == 0 && !leaf_resc.empty()) {
            snowflake_id_t rsid = 0;
            if (store->resolve_resource_name(leaf_resc, rsid).ok()) {
                repl.resource_id = read_node_numeric_id(*store, rsid);
            }
        }
        if (info->rescHier[0] == '\0' && !repl.resc_hier.empty()) {
            std::snprintf(info->rescHier, sizeof(info->rescHier), "%s", repl.resc_hier.c_str());
        }
        if (info->rescName[0] == '\0' && !leaf_resc.empty()) {
            std::snprintf(info->rescName, sizeof(info->rescName), "%s", leaf_resc.c_str());
        }
        if (info->rescId == 0 && repl.resource_id > 0) {
            info->rescId = static_cast<rodsLong_t>(repl.resource_id);
        }

        data_id_t out_id = 0;
        auto err = store->register_data_object(obj, out_id, &repl, /*skip_existence_check=*/true);
        if (!err.ok()) {
            return err;
        }
        info->dataId = static_cast<rodsLong_t>(out_id);
        return SUCCESS();
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_reg_data_obj_op");
    }
}

irods::error db_mod_data_obj_meta_op(irods::plugin_context& ctx,
                                     dataObjInfo_t* info,
                                     keyValPair_t* reg_param) {
    if (info == nullptr) {
        return ERROR(SYS_INVALID_INPUT_PARAM, "Null dataObjInfo_t");
    }

    try {
        std::shared_ptr<CatalogStore> store;
        std::shared_ptr<PluginState> state;
        if (auto err = get_catalog_store(ctx, store, &state); !err.ok()) {
            return err;
        }

        data_id_t data_id = (info->dataId > 0) ? static_cast<data_id_t>(info->dataId) : 0;
        snowflake_id_t sid = 0;
        if (data_id == 0 && info->objPath[0] != '\0') {
            EntityType type = EntityType::DataObject;
            if (store->resolve_path(info->objPath, sid, type).ok() &&
                type == EntityType::DataObject) {
                data_id = read_node_numeric_id(*store, sid);
                info->dataId = static_cast<rodsLong_t>(data_id);
            }
        }
        if (data_id == 0) {
            return ERROR(CAT_UNKNOWN_FILE, "Data object not found");
        }

        bool admin_mode = false;
        if (reg_param != nullptr && getValByKey(reg_param, ADMIN_KW) != nullptr) {
            if (!is_privileged_ctx(ctx)) {
                return ERROR(CAT_INSUFFICIENT_PRIVILEGE_LEVEL,
                             "Admin mode requires rodsadmin privilege");
            }
            admin_mode = true;
        }

        if (ctx.comm() != nullptr && !admin_mode && !is_privileged_ctx(ctx)) {
            const std::string caller = resolve_user_from_ctx(ctx, *state);
            if (caller.empty()) {
                return ERROR(CAT_INSUFFICIENT_PRIVILEGE_LEVEL,
                             "Missing client user for data object metadata modification");
            }
            const std::string caller_zone = resolve_zone_from_ctx(ctx, *store);

            std::string req_level = "modify_object";
            if (reg_param != nullptr && getValByKey(reg_param, DATA_EXPIRY_KW) != nullptr) {
                req_level = "own";
            } else if (reg_param != nullptr && reg_param->len == 1 &&
                       (safe_string(reg_param->keyWord[0]) == CHKSUM_KW ||
                        safe_string(reg_param->keyWord[0]) == "chksum")) {
                req_level = "read";
            }

            const snowflake_id_t dsid =
                (sid != 0) ? sid : store->make_id(EntityType::DataObject, data_id);
            bool allowed = false;
            std::string ticket;
            std::string caddr;
            {
                std::lock_guard<std::mutex> lock(state->mu);
                ticket = state->session_ticket;
                caddr = state->session_client_addr;
            }
            if (!ticket.empty()) {
                auto terr = store->check_ticket_access(ticket, dsid, req_level, caller, caddr);
                if (!terr.ok()) return terr;
                allowed = true;
            } else {
                const snowflake_id_t usid = store->resolve_user(caller, caller_zone);
                if (usid == 0) {
                    return ERROR(CAT_NO_ACCESS_PERMISSION, "Unknown user");
                }
                if (req_level == "modify_object") {
                    (void)store->check_permission_to_modify_data_object(usid, dsid, allowed);
                } else {
                    (void)store->check_permission(usid, dsid, req_level, allowed, true);
                }
            }
            if (!allowed) {
                return ERROR(CAT_NO_ACCESS_PERMISSION,
                             "User does not have permission to modify data object metadata");
            }
        }

        bool all_repl_status = false;
        std::vector<std::pair<std::string, std::string>> updates;
        if (reg_param != nullptr) {
            for (int i = 0; i < reg_param->len; ++i) {
                const std::string kw = safe_string(reg_param->keyWord[i]);
                std::string val = safe_string(reg_param->value[i]);
                if (kw == DATA_MODIFY_KW || kw == "dataModify" || kw == DATA_CREATE_KW ||
                    kw == DATA_EXPIRY_KW || kw == DATA_ACCESS_TIME_KW || kw == "dataAccessTime") {
                    val = normalize_timestamp(val);
                }
                if (kw == ALL_REPL_STATUS_KW) {
                    all_repl_status = true;
                }
                updates.emplace_back(canonicalize_data_update_key(kw), std::move(val));
            }
        }

        if (info->dataSize > 0) {
            const bool has_size = std::any_of(updates.begin(), updates.end(), [](const auto& kv) {
                return kv.first == "data_size" || kv.first == "size" || kv.first == "sz";
            });
            if (!has_size) {
                updates.emplace_back("data_size", std::to_string(info->dataSize));
            }
        }

        uint32_t target_repl_num = (info->replNum >= 0) ? static_cast<uint32_t>(info->replNum) : 0;
        bool explicit_repl_num = false;
        if (reg_param != nullptr) {
            if (const char* rn = getValByKey(reg_param, REPL_NUM_KW); rn != nullptr) {
                if (auto parsed = parse_u64_strict(rn)) {
                    target_repl_num = static_cast<uint32_t>(*parsed);
                    explicit_repl_num = true;
                }
            }
        }

        std::string target_resc_hier;
        if (reg_param != nullptr) {
            if (const char* rh = getValByKey(reg_param, RESC_HIER_STR_KW); rh != nullptr) {
                target_resc_hier = rh;
            } else if (const char* rn = getValByKey(reg_param, RESC_NAME_KW); rn != nullptr) {
                target_resc_hier = rn;
            }
        }
        if (target_resc_hier.empty() && !explicit_repl_num) {
            target_resc_hier = safe_string(info->rescHier);
            if (target_resc_hier.empty() && info->rescName[0] != '\0') {
                target_resc_hier = safe_string(info->rescName);
            }
        }

        const bool all_replicas =
            (reg_param != nullptr && getValByKey(reg_param, ALL_KW) != nullptr);

        return store->modify_data_object_and_replica(
            data_id, target_repl_num, target_resc_hier, updates, all_repl_status, all_replicas);
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_mod_data_obj_meta_op");
    }
}

irods::error db_rename_object_op(irods::plugin_context& ctx,
                                 rodsLong_t obj_id,
                                 const char* new_name) {
    if (obj_id <= 0 || new_name == nullptr || *new_name == '\0') {
        return ERROR(CAT_INVALID_ARGUMENT, "Invalid obj_id or new_name");
    }
    try {
        std::shared_ptr<CatalogStore> store;
        if (auto err = get_catalog_store(ctx, store); !err.ok()) {
            return err;
        }
        return store->rename_object(static_cast<uint64_t>(obj_id), safe_string(new_name));
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_rename_object_op");
    }
}

irods::error db_move_object_op(irods::plugin_context& ctx,
                               rodsLong_t obj_id,
                               rodsLong_t target_coll_id) {
    if (obj_id <= 0 || target_coll_id <= 0) {
        return ERROR(CAT_INVALID_ARGUMENT, "Invalid obj_id or target_coll_id");
    }
    try {
        std::shared_ptr<CatalogStore> store;
        if (auto err = get_catalog_store(ctx, store); !err.ok()) {
            return err;
        }
        return store->move_data_object(static_cast<data_id_t>(obj_id),
                                       static_cast<coll_id_t>(target_coll_id));
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_move_object_op");
    }
}

irods::error db_reg_replica_op(irods::plugin_context& ctx,
                               dataObjInfo_t* src,
                               dataObjInfo_t* dst,
                               keyValPair_t* cond) {
    if (dst == nullptr) {
        return ERROR(SYS_INVALID_INPUT_PARAM, "Null dst dataObjInfo_t");
    }
    try {
        std::shared_ptr<CatalogStore> store;
        if (auto err = get_catalog_store(ctx, store); !err.ok()) {
            return err;
        }

        const data_id_t data_id = (dst->dataId > 0)
                                      ? static_cast<data_id_t>(dst->dataId)
                                      : ((src != nullptr && src->dataId > 0)
                                             ? static_cast<data_id_t>(src->dataId)
                                             : 0);
        if (data_id == 0) {
            return ERROR(CAT_INVALID_ARGUMENT, "Missing data_id for replica registration");
        }

        const uint32_t next_rn = store->get_next_replica_number(data_id);
        dst->replNum = static_cast<int>(next_rn);
        if (dst->dataId == 0) {
            dst->dataId = static_cast<rodsLong_t>(data_id);
        }

        std::string status_str = std::to_string(dst->replStatus);
        if (cond != nullptr && getValByKey(cond, REGISTER_AS_INTERMEDIATE_KW) != nullptr) {
            status_str = "2";
        } else if (dst->replStatus == 0 && src != nullptr && src->replStatus > 0) {
            status_str = std::to_string(src->replStatus);
        }

        int64_t size = static_cast<int64_t>(dst->dataSize);
        if (size <= 0 && src != nullptr && src->dataSize > 0) {
            size = static_cast<int64_t>(src->dataSize);
            dst->dataSize = src->dataSize;
        }

        std::string chksum = safe_string(dst->chksum);
        if (chksum.empty() && src != nullptr && src->chksum[0] != '\0') {
            chksum = safe_string(src->chksum);
            rstrcpy(dst->chksum, src->chksum, static_cast<int>(sizeof(dst->chksum)));
        }

        std::string resc_hier = safe_string(dst->rescHier);
        if (resc_hier.empty() && dst->rescName[0] != '\0') {
            resc_hier = safe_string(dst->rescName);
            rstrcpy(dst->rescHier, dst->rescName, static_cast<int>(sizeof(dst->rescHier)));
        }

        resc_id_t resc_id = (dst->rescId > 0) ? static_cast<resc_id_t>(dst->rescId) : 0;
        if (resc_id == 0 && !resc_hier.empty()) {
            std::string leaf = resc_hier;
            if (const auto sep = leaf.rfind(';'); sep != std::string::npos) {
                leaf = leaf.substr(sep + 1);
            }
            snowflake_id_t rsid = 0;
            if (store->resolve_resource_name(leaf, rsid).ok()) {
                resc_id = read_node_numeric_id(*store, rsid);
                dst->rescId = static_cast<rodsLong_t>(resc_id);
            }
        }

        replica repl;
        repl.data_id = data_id;
        repl.replica_number = next_rn;
        repl.resource_id = resc_id;
        repl.physical_path = safe_string(dst->filePath);
        repl.resc_hier = resc_hier;
        repl.status = status_str;
        repl.checksum = chksum;
        repl.modify_ts = normalize_timestamp(safe_string(dst->dataModify));
        repl.size = size;
        repl.comments = (dst->dataComments[0] != '\0')
                            ? safe_string(dst->dataComments)
                            : ((src != nullptr) ? safe_string(src->dataComments) : std::string{});

        return store->register_replica(repl);
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_reg_replica_op");
    }
}

irods::error db_unreg_replica_op(irods::plugin_context& ctx,
                                 dataObjInfo_t* info,
                                 keyValPair_t* cond) {
    if (info == nullptr) {
        return ERROR(SYS_INVALID_INPUT_PARAM, "Null dataObjInfo_t");
    }
    if (info->replNum < 0) {
        return ERROR(CAT_INVALID_ARGUMENT, "Invalid negative replica number");
    }

    try {
        std::shared_ptr<CatalogStore> store;
        std::shared_ptr<PluginState> state;
        if (auto err = get_catalog_store(ctx, store, &state); !err.ok()) {
            return err;
        }

        bool admin_mode = false;
        bool trash_mode = false;
        if (cond != nullptr) {
            if (getValByKey(cond, ADMIN_KW) != nullptr) {
                admin_mode = true;
            }
            if (getValByKey(cond, ADMIN_RMTRASH_KW) != nullptr) {
                admin_mode = true;
                trash_mode = true;
            }
        }

        data_id_t data_id = (info->dataId > 0) ? static_cast<data_id_t>(info->dataId) : 0;
        snowflake_id_t dsid = 0;
        if (data_id > 0) {
            dsid = store->make_id(EntityType::DataObject, data_id);
        } else if (info->objPath[0] != '\0') {
            EntityType t = EntityType::DataObject;
            if (store->resolve_path(info->objPath, dsid, t).ok() && t == EntityType::DataObject) {
                data_id = read_node_numeric_id(*store, dsid);
                info->dataId = static_cast<rodsLong_t>(data_id);
            }
        }
        if (data_id == 0 || dsid == 0) {
            return ERROR(CAT_UNKNOWN_FILE, "Data object not found");
        }

        if (!admin_mode && ctx.comm() != nullptr && !is_privileged_ctx(ctx)) {
            const std::string caller = resolve_user_from_ctx(ctx, *state);
            const std::string caller_zone = resolve_zone_from_ctx(ctx, *store);
            const snowflake_id_t usid = store->resolve_user(caller, caller_zone);
            bool allowed = false;
            auto perm_ret = store->check_permission(usid, dsid, "delete_object", allowed, false);
            if (perm_ret.code() == CAT_UNKNOWN_FILE) {
                return perm_ret;
            }
            if (!perm_ret.ok() || !allowed) {
                return ERROR(CAT_NO_ACCESS_PERMISSION,
                             "User does not have permission to unregister replica");
            }
        } else if (admin_mode) {
            if (ctx.comm() != nullptr && !is_privileged_ctx(ctx)) {
                return ERROR(CAT_INSUFFICIENT_PRIVILEGE_LEVEL, "Insufficient privilege");
            }
            if (trash_mode) {
                const std::string zone = resolve_zone_from_ctx(ctx, *store);
                const std::string check_path = "/" + zone + "/trash";
                const std::string path = safe_string(info->objPath);
                if (!(path == check_path || path.starts_with(check_path + "/"))) {
                    return ERROR(CAT_INVALID_ARGUMENT, "TRASH_KW requires /<zone>/trash path");
                }
            }
        }

        return store->unregister_replica(data_id, static_cast<uint32_t>(info->replNum));
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_unreg_replica_op");
    }
}

irods::error db_data_object_finalize_op(irods::plugin_context& ctx, const char* json_input) {
    if (json_input == nullptr || *json_input == '\0') {
        return ERROR(CAT_INVALID_ARGUMENT, "Null or empty JSON input for data_object_finalize");
    }

    try {
        std::shared_ptr<CatalogStore> store;
        if (auto err = get_catalog_store(ctx, store); !err.ok()) {
            return err;
        }

        const auto j = nlohmann::json::parse(json_input);
        if (!j.is_object()) {
            return ERROR(CAT_INVALID_ARGUMENT, "Finalize payload must be a JSON object");
        }

        if (j.contains("replicas") && j.at("replicas").is_array()) {
            for (const auto& entry : j.at("replicas")) {
                if (!entry.is_object() || !entry.contains("after") || !entry.at("after").is_object()) {
                    continue;
                }
                const auto& after = entry.at("after");
                const auto& before = (entry.contains("before") && entry.at("before").is_object())
                                         ? entry.at("before")
                                         : after;

                uint64_t data_id = json_u64_or(before, "data_id");
                if (data_id == 0) data_id = json_u64_or(after, "data_id");
                const uint32_t before_rn = static_cast<uint32_t>(json_u64_or(before, "data_repl_num"));
                const uint32_t after_rn = static_cast<uint32_t>(json_u64_or(after, "data_repl_num"));
                const uint64_t resc_id = json_u64_or(after, "resc_id", json_u64_or(before, "resc_id"));
                const int64_t data_size = static_cast<int64_t>(json_u64_or(after, "data_size"));
                const std::string checksum = json_str_or(after, "data_checksum");
                const std::string repl_status = json_str_or(after, "data_is_dirty", "1");
                const std::string modify_ts = normalize_timestamp(json_str_or(after, "modify_ts"));
                const std::string phys_path = json_str_or(after, "data_path");
                std::string resc_hier = json_str_or(after, "resc_hier");
                if (resc_hier.empty()) resc_hier = json_str_or(before, "resc_hier");

                std::vector<std::pair<std::string, std::string>> updates;
                updates.emplace_back("data_size", std::to_string(data_size));
                updates.emplace_back("modify_ts", modify_ts);
                updates.emplace_back("repl_status", repl_status);
                if (after.contains("data_checksum") || !checksum.empty()) {
                    updates.emplace_back("data_checksum", checksum);
                }
                if (!phys_path.empty()) updates.emplace_back("data_path", phys_path);
                if (!resc_hier.empty()) updates.emplace_back("resc_hier", resc_hier);
                if (resc_id > 0) updates.emplace_back("resc_id", std::to_string(resc_id));
                if (after.contains("r_comment")) {
                    updates.emplace_back("comments", json_str_or(after, "r_comment"));
                }
                if (after.contains("data_expiry_ts")) {
                    const std::string exp = json_str_or(after, "data_expiry_ts");
                    if (!exp.empty()) updates.emplace_back("expiry", normalize_timestamp(exp));
                }

                auto err = store->modify_data_object_and_replica(
                    data_id, before_rn, "", updates, false, false);
                if (!err.ok()) {
                    // Fallback: invoke finalize_data_object directly or register missing replica
                    auto ferr = store->finalize_data_object(
                        data_id, after_rn, data_size, checksum, repl_status, modify_ts);
                    if (!ferr.ok()) {
                        replica r;
                        r.data_id = data_id;
                        r.replica_number = after_rn;
                        r.resource_id = resc_id;
                        r.physical_path = phys_path;
                        r.resc_hier = resc_hier;
                        r.status = repl_status;
                        r.checksum = checksum;
                        r.modify_ts = modify_ts;
                        r.size = data_size;
                        auto rerr = store->register_replica(r);
                        if (!rerr.ok()) {
                            return rerr;
                        }
                        (void)store->modify_data_object(data_id, "DATA_SIZE", std::to_string(data_size));
                    }
                }
            }
            return SUCCESS();
        }

        // Direct flat finalize payload support
        const uint64_t data_id = json_u64_or(j, "data_id");
        if (data_id == 0) {
            return ERROR(CAT_INVALID_ARGUMENT, "Missing replicas or data_id in finalize payload");
        }
        const uint32_t repl_num =
            static_cast<uint32_t>(json_u64_or(j, "replica_number", json_u64_or(j, "data_repl_num")));
        const int64_t data_size = static_cast<int64_t>(json_u64_or(j, "data_size"));
        const std::string checksum = json_str_or(j, "checksum", json_str_or(j, "data_checksum"));
        const std::string status = json_str_or(j, "repl_status", json_str_or(j, "data_is_dirty", "1"));
        const std::string mtime = normalize_timestamp(json_str_or(j, "modify_ts"));
        return store->finalize_data_object(data_id, repl_num, data_size, checksum, status, mtime);
    } catch (const nlohmann::json::exception& e) {
        return ERROR(CAT_INVALID_ARGUMENT, e.what());
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_data_object_finalize_op");
    }
}

irods::error db_update_replica_access_time_op(irods::plugin_context& ctx,
                                              const char* json_input,
                                              char** out_json) {
    if (json_input == nullptr || out_json == nullptr) {
        return ERROR(SYS_INTERNAL_NULL_INPUT_ERR, "Null parameter in db_update_replica_access_time_op");
    }
    *out_json = nullptr;

    try {
        std::shared_ptr<CatalogStore> store;
        if (auto err = get_catalog_store(ctx, store); !err.ok()) {
            return err;
        }

        const auto j = nlohmann::json::parse(json_input);
        if (!j.is_object() || !j.contains("access_time_updates") ||
            !j.at("access_time_updates").is_array()) {
            return ERROR(CAT_INVALID_ARGUMENT, "Missing access_time_updates array");
        }

        for (const auto& item : j.at("access_time_updates")) {
            if (!item.is_object()) {
                return ERROR(CAT_INVALID_ARGUMENT, "Update item must be an object");
            }
            const uint64_t data_id = json_u64_or(item, "data_id");
            if (data_id == 0 || !item.contains("replica_number") || !item.contains("atime")) {
                return ERROR(CAT_INVALID_ARGUMENT, "Missing data_id, replica_number, or atime");
            }
            const uint32_t repl_num = static_cast<uint32_t>(json_u64_or(item, "replica_number"));
            const std::string atime = json_str_or(item, "atime");
            if (atime.empty()) continue;
            auto err = store->update_replica_access_time(data_id, repl_num, atime);
            if (!err.ok()) {
                return err;
            }
        }
        return SUCCESS();
    } catch (const nlohmann::json::exception& e) {
        return ERROR(CAT_INVALID_ARGUMENT, e.what());
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_update_replica_access_time_op");
    }
}

// ============================================================================
// Collections
// ============================================================================

irods::error db_reg_coll_op(irods::plugin_context& ctx, collInfo_t* info) {
    if (info == nullptr) {
        return ERROR(SYS_INVALID_INPUT_PARAM, "Null collInfo_t");
    }

    try {
        std::shared_ptr<CatalogStore> store;
        std::shared_ptr<PluginState> state;
        if (auto err = get_catalog_store(ctx, store, &state); !err.ok()) {
            return err;
        }

        collection coll;
        coll.id = (info->collId > 0) ? static_cast<coll_id_t>(info->collId) : 0;
        coll.name = safe_string(info->collName);
        if (coll.name.size() > 1 && coll.name.back() == '/') {
            coll.name.pop_back();
        }
        if (coll.name.empty()) {
            return ERROR(CAT_INVALID_ARGUMENT, "Empty collection name");
        }

        coll.parent_name = safe_string(info->collParentName);
        if (coll.parent_name.empty() && coll.name != "/") {
            const auto slash = coll.name.find_last_of('/');
            if (slash != std::string::npos) {
                coll.parent_name = (slash == 0) ? "/" : coll.name.substr(0, slash);
            }
        }

        snowflake_id_t parent_sid = 0;
        if (!coll.parent_name.empty()) {
            EntityType ptype = EntityType::Collection;
            if (store->resolve_path(coll.parent_name, parent_sid, ptype).ok() &&
                parent_sid != 0 && ptype == EntityType::Collection) {
                coll.parent_id = read_node_numeric_id(*store, parent_sid);
            } else {
                parent_sid = 0;
            }
        }

        if (ctx.comm() != nullptr && !is_privileged_ctx(ctx)) {
            const std::string caller = resolve_user_from_ctx(ctx, *state);
            if (caller.empty()) {
                return ERROR(CAT_INSUFFICIENT_PRIVILEGE_LEVEL,
                             "Missing client user for collection registration");
            }
            const std::string caller_zone = resolve_zone_from_ctx(ctx, *store);
            const snowflake_id_t usid = store->resolve_user(caller, caller_zone);
            if (usid == 0) {
                return ERROR(CAT_NO_ACCESS_PERMISSION, "Unknown user: " + caller);
            }
            if (parent_sid == 0) {
                return ERROR(CAT_UNKNOWN_COLLECTION,
                             "Parent collection not found: " + coll.parent_name);
            }
            bool allowed = false;
            auto perr = store->check_permission(usid, parent_sid, "modify_object", allowed, true);
            if (!perr.ok()) {
                return perr;
            }
            if (!allowed) {
                return ERROR(CAT_NO_ACCESS_PERMISSION,
                             "User does not have permission to create collection in " +
                                 coll.parent_name);
            }
        }

        coll.owner_name = safe_string(info->collOwnerName);
        if (coll.owner_name.empty()) {
            coll.owner_name = resolve_user_from_ctx(ctx, *state);
        }
        coll.owner_zone = safe_string(info->collOwnerZone);
        if (coll.owner_zone.empty()) {
            coll.owner_zone = resolve_zone_from_ctx(ctx, *store);
        }
        coll.type = safe_string(info->collType);
        if (coll.type == "collection") coll.type.clear();
        coll.info1 = safe_string(info->collInfo1);
        coll.info2 = safe_string(info->collInfo2);
        coll.inheritance = safe_string(info->collInheritance);
        coll.comments = safe_string(info->collComments);

        for (int i = 0; i < info->condInput.len; ++i) {
            const std::string kw = safe_string(info->condInput.keyWord[i]);
            const std::string val = safe_string(info->condInput.value[i]);
            if (kw == "collectionType" || kw == "coll_type" || kw == "collType") {
                coll.type = (val == "collection") ? std::string{} : val;
            } else if (kw == "collectionInfo1" || kw == "coll_info1" || kw == "collInfo1") {
                coll.info1 = val;
            } else if (kw == "collectionInfo2" || kw == "coll_info2" || kw == "collInfo2") {
                coll.info2 = val;
            }
        }

        coll.create_ts = normalize_timestamp(safe_string(info->collCreate));
        coll.modify_ts = normalize_timestamp(safe_string(info->collModify));

        coll_id_t out_id = 0;
        auto err = store->register_collection(coll, out_id);
        if (!err.ok()) {
            return err;
        }
        info->collId = static_cast<rodsLong_t>(out_id);
        return SUCCESS();
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_reg_coll_op");
    }
}

irods::error db_reg_coll_by_admin_op(irods::plugin_context& ctx, collInfo_t* info) {
    if (!is_privileged_ctx(ctx)) {
        return ERROR(CAT_INSUFFICIENT_PRIVILEGE_LEVEL, "reg_coll_by_admin requires rodsadmin");
    }
    return db_reg_coll_op(ctx, info);
}

irods::error db_mod_coll_op(irods::plugin_context& ctx, collInfo_t* info) {
    if (info == nullptr) {
        return ERROR(SYS_INVALID_INPUT_PARAM, "Null collInfo_t");
    }

    try {
        std::shared_ptr<CatalogStore> store;
        std::shared_ptr<PluginState> state;
        if (auto err = get_catalog_store(ctx, store, &state); !err.ok()) {
            return err;
        }

        coll_id_t coll_id = (info->collId > 0) ? static_cast<coll_id_t>(info->collId) : 0;
        snowflake_id_t coll_sid = 0;
        if (coll_id == 0 && info->collName[0] != '\0') {
            std::string cname = safe_string(info->collName);
            if (cname.size() > 1 && cname.back() == '/') cname.pop_back();
            EntityType t = EntityType::Collection;
            if (store->resolve_path(cname, coll_sid, t).ok() && coll_sid != 0 &&
                t == EntityType::Collection) {
                coll_id = read_node_numeric_id(*store, coll_sid);
            }
        } else if (coll_id > 0) {
            coll_sid = store->make_id(EntityType::Collection, coll_id);
        }
        if (coll_id == 0 || coll_sid == 0) {
            return ERROR(CAT_UNKNOWN_COLLECTION, "Collection not found");
        }

        if (ctx.comm() != nullptr && !is_privileged_ctx(ctx)) {
            const std::string caller = resolve_user_from_ctx(ctx, *state);
            if (caller.empty()) {
                return ERROR(CAT_INSUFFICIENT_PRIVILEGE_LEVEL,
                             "Missing client user for collection modification");
            }
            const std::string caller_zone = resolve_zone_from_ctx(ctx, *store);
            const snowflake_id_t usid = store->resolve_user(caller, caller_zone);
            if (usid == 0) {
                return ERROR(CAT_NO_ACCESS_PERMISSION, "Unknown user: " + caller);
            }
            bool modifying_inheritance = (info->collInheritance[0] != '\0');
            for (int i = 0; !modifying_inheritance && i < info->condInput.len; ++i) {
                if (canonicalize_coll_update_key(safe_string(info->condInput.keyWord[i])) ==
                    "inheritance") {
                    modifying_inheritance = true;
                }
            }
            const std::string_view req_perm = modifying_inheritance ? "own" : "modify_object";
            bool allowed = false;
            auto perr = store->check_permission(usid, coll_sid, req_perm, allowed, true);
            if (!perr.ok()) {
                return perr;
            }
            if (!allowed) {
                return ERROR(CAT_NO_ACCESS_PERMISSION,
                             "User does not have permission to modify collection");
            }
        }

        auto apply_field = [&](const char* raw, std::string_view prop) -> irods::error {
            if (raw == nullptr || *raw == '\0') return SUCCESS();
            const std::string val = (std::strcmp(raw, "NULL_SPECIAL_VALUE") == 0)
                                        ? std::string{}
                                        : safe_string(raw);
            return store->modify_collection(coll_id, prop, val);
        };

        if (auto e = apply_field(info->collType, "type"); !e.ok()) return e;
        if (auto e = apply_field(info->collInfo1, "info1"); !e.ok()) return e;
        if (auto e = apply_field(info->collInfo2, "info2"); !e.ok()) return e;
        if (auto e = apply_field(info->collInheritance, "inheritance"); !e.ok()) return e;
        if (auto e = apply_field(info->collComments, "comments"); !e.ok()) return e;
        if (info->collModify[0] != '\0') {
            if (auto e = store->modify_collection(
                    coll_id, "modify_ts", normalize_timestamp(info->collModify));
                !e.ok()) {
                return e;
            }
        }

        for (int i = 0; i < info->condInput.len; ++i) {
            if (auto e = store->modify_collection(
                    coll_id,
                    canonicalize_coll_update_key(safe_string(info->condInput.keyWord[i])),
                    safe_string(info->condInput.value[i]));
                !e.ok()) {
                return e;
            }
        }
        return SUCCESS();
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_mod_coll_op");
    }
}

irods::error db_del_coll_op(irods::plugin_context& ctx, collInfo_t* info) {
    if (info == nullptr) {
        return ERROR(SYS_INVALID_INPUT_PARAM, "Null collInfo_t");
    }

    try {
        std::shared_ptr<CatalogStore> store;
        std::shared_ptr<PluginState> state;
        if (auto err = get_catalog_store(ctx, store, &state); !err.ok()) {
            return err;
        }

        coll_id_t coll_id = (info->collId > 0) ? static_cast<coll_id_t>(info->collId) : 0;
        std::string coll_name = safe_string(info->collName);
        if (coll_name.size() > 1 && coll_name.back() == '/') coll_name.pop_back();
        snowflake_id_t sid = 0;

        if (!coll_name.empty()) {
            EntityType t = EntityType::Collection;
            if (store->resolve_path(coll_name, sid, t).ok() && t == EntityType::Collection) {
                coll_id = read_node_numeric_id(*store, sid);
            }
        } else if (coll_id != 0) {
            sid = store->make_id(EntityType::Collection, coll_id);
            coll_name = read_node_name(*store, sid);
        }

        if (sid == 0 && coll_id == 0) {
            return ERROR(CAT_UNKNOWN_COLLECTION, "Collection not found: " + coll_name);
        }

        const bool admin_mode = (getValByKey(&info->condInput, ADMIN_KW) != nullptr);
        if (admin_mode && ctx.comm() != nullptr && !is_privileged_ctx(ctx)) {
            return ERROR(CAT_INSUFFICIENT_PRIVILEGE_LEVEL, "Insufficient privilege");
        }

        if (ctx.comm() != nullptr && !admin_mode && !is_privileged_ctx(ctx)) {
            const std::string caller = resolve_user_from_ctx(ctx, *state);
            const std::string caller_zone = resolve_zone_from_ctx(ctx, *store);
            const snowflake_id_t usid = store->resolve_user(caller, caller_zone);
            bool allowed = false;
            auto perm_ret = store->check_permission(usid, sid, "delete_object", allowed, false);
            if (!perm_ret.ok() || !allowed) {
                return ERROR(CAT_NO_ACCESS_PERMISSION,
                             "User does not have permission to delete collection " + coll_name);
            }
        }

        return store->delete_collection(coll_id, sid);
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_del_coll_op");
    }
}

irods::error db_del_coll_by_admin_op(irods::plugin_context& ctx, collInfo_t* info) {
    if (!is_privileged_ctx(ctx)) {
        return ERROR(CAT_INSUFFICIENT_PRIVILEGE_LEVEL, "del_coll_by_admin requires rodsadmin");
    }
    return db_del_coll_op(ctx, info);
}

irods::error db_rename_coll_op(irods::plugin_context& ctx,
                               const char* old_name,
                               const char* new_name) {
    if (old_name == nullptr || *old_name == '\0' || new_name == nullptr || *new_name == '\0') {
        return ERROR(CAT_INVALID_ARGUMENT, "Old and new collection names are required");
    }
    try {
        std::shared_ptr<CatalogStore> store;
        if (auto err = get_catalog_store(ctx, store); !err.ok()) {
            return err;
        }
        std::string old_s = safe_string(old_name);
        std::string new_s = safe_string(new_name);
        if (!old_s.empty() && old_s.front() == '/' && !new_s.empty() && new_s.front() != '/') {
            new_s = "/" + new_s;
        }
        return store->rename_collection(old_s, new_s);
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_rename_coll_op");
    }
}

// ============================================================================
// Resources
// ============================================================================

irods::error db_reg_resc_op(irods::plugin_context& ctx,
                            std::map<std::string, std::string>* resc_input) {
    if (resc_input == nullptr) {
        return ERROR(SYS_INTERNAL_NULL_INPUT_ERR, "Null resource input map");
    }
    if (!is_privileged_ctx(ctx)) {
        return ERROR(CAT_INSUFFICIENT_PRIVILEGE_LEVEL, "Resource registration requires rodsadmin");
    }
    try {
        std::shared_ptr<CatalogStore> store;
        if (auto err = get_catalog_store(ctx, store); !err.ok()) {
            return err;
        }

        resource r;
        for (const auto& [k, v] : *resc_input) {
            if (k == "resource_property_id" || k == "resc_id" || k == "RESC_ID") {
                r.id = parse_u64_strict(v).value_or(0);
            } else if (k == "resource_property_name" || k == "resc_name" || k == "RESC_NAME" ||
                       k == irods::RESOURCE_NAME) {
                r.name = v;
            } else if (k == "resource_property_type" || k == "resc_type_name" ||
                       k == "RESC_TYPE_NAME" || k == "resc_type" || k == irods::RESOURCE_TYPE) {
                r.type = v;
            } else if (k == "resource_property_location" || k == "resc_net" || k == "RESC_LOC" ||
                       k == irods::RESOURCE_LOCATION) {
                r.location = v;
            } else if (k == "resource_property_path" || k == "resc_def_path" ||
                       k == "RESC_VAULT_PATH" || k == irods::RESOURCE_PATH) {
                r.vault_path = v;
            } else if (k == "resource_property_comment" || k == "r_comment" ||
                       k == "RESC_COMMENT" || k == irods::RESOURCE_COMMENTS) {
                r.comments = v;
            } else if (k == "resource_property_status" || k == "resc_status" ||
                       k == "RESC_STATUS" || k == irods::RESOURCE_STATUS) {
                r.status = static_cast<int>(parse_i64_strict(v).value_or(0));
            } else if (k == "resource_property_context" || k == "resc_context" ||
                       k == "RESC_CONTEXT" || k == irods::RESOURCE_CONTEXT) {
                r.context = v;
            } else if (k == "resource_property_create_time" || k == "create_ts" ||
                       k == "RESC_CREATE_TIME") {
                r.create_ts = v;
            } else if (k == "resource_property_modify_time" || k == "modify_ts" ||
                       k == "RESC_MODIFY_TIME") {
                r.modify_ts = v;
            }
        }

        resc_id_t out_id = 0;
        auto err = store->register_resource(r, out_id);
        if (err.ok()) {
            (*resc_input)["resource_property_id"] = std::to_string(out_id);
        }
        return err;
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_reg_resc_op");
    }
}

irods::error db_mod_resc_op(irods::plugin_context& ctx,
                            const char* resc_name,
                            const char* option,
                            const char* value) {
    if (resc_name == nullptr || *resc_name == '\0' || option == nullptr || *option == '\0' ||
        value == nullptr) {
        return ERROR(CAT_INVALID_ARGUMENT, "Invalid mod_resc parameters");
    }
    if (!is_privileged_ctx(ctx)) {
        return ERROR(CAT_INSUFFICIENT_PRIVILEGE_LEVEL, "Resource modification requires rodsadmin");
    }
    try {
        std::shared_ptr<CatalogStore> store;
        if (auto err = get_catalog_store(ctx, store); !err.ok()) {
            return err;
        }
        const std::string opt_s = safe_string(option);
        const std::string val_s = safe_string(value);
        if (val_s.empty() && opt_s != "comment" && opt_s != "info" && opt_s != "context" &&
            opt_s != "parent_context") {
            return ERROR(CAT_INVALID_ARGUMENT, "Empty value not permitted for option: " + opt_s);
        }
        snowflake_id_t rsid = 0;
        if (auto err = store->resolve_resource_name(resc_name, rsid); !err.ok()) {
            return err;
        }
        return store->modify_resource(rsid, opt_s, val_s);
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_mod_resc_op");
    }
}

irods::error db_del_resc_op(irods::plugin_context& ctx, const char* resc_name, int /*dryrun*/) {
    if (resc_name == nullptr || *resc_name == '\0') {
        return ERROR(CAT_INVALID_ARGUMENT, "Resource name is required");
    }
    if (!is_privileged_ctx(ctx)) {
        return ERROR(CAT_INSUFFICIENT_PRIVILEGE_LEVEL, "Resource deletion requires rodsadmin");
    }
    try {
        std::shared_ptr<CatalogStore> store;
        if (auto err = get_catalog_store(ctx, store); !err.ok()) {
            return err;
        }
        snowflake_id_t rsid = 0;
        if (auto err = store->resolve_resource_name(resc_name, rsid); !err.ok()) {
            return err;
        }
        return store->delete_resource(rsid);
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_del_resc_op");
    }
}

irods::error db_add_child_resc_op(irods::plugin_context& ctx,
                                  std::map<std::string, std::string>* resc_input) {
    if (resc_input == nullptr) {
        return ERROR(SYS_INTERNAL_NULL_INPUT_ERR, "Null resc_input map");
    }
    if (!is_privileged_ctx(ctx)) {
        return ERROR(CAT_INSUFFICIENT_PRIVILEGE_LEVEL,
                     "Adding child resource requires rodsadmin");
    }
    try {
        std::shared_ptr<CatalogStore> store;
        if (auto err = get_catalog_store(ctx, store); !err.ok()) {
            return err;
        }
        const auto name_it = resc_input->find(irods::RESOURCE_NAME);
        const auto child_it = resc_input->find(irods::RESOURCE_CHILDREN);
        if (name_it == resc_input->end() || child_it == resc_input->end() ||
            name_it->second.empty() || child_it->second.empty()) {
            return ERROR(SYS_INVALID_INPUT_PARAM, "Parent name and child string are required");
        }

        irods::children_parser parser;
        parser.set_string(child_it->second);
        irods::children_parser::children_map_t cmap;
        parser.list(cmap);
        if (cmap.empty()) {
            return ERROR(SYS_INVALID_INPUT_PARAM, "Empty child map");
        }
        return store->add_child_resource(name_it->second, cmap.begin()->first, cmap.begin()->second);
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_add_child_resc_op");
    }
}

irods::error db_del_child_resc_op(irods::plugin_context& ctx,
                                  std::map<std::string, std::string>* resc_input) {
    if (resc_input == nullptr) {
        return ERROR(SYS_INTERNAL_NULL_INPUT_ERR, "Null resc_input map");
    }
    if (!is_privileged_ctx(ctx)) {
        return ERROR(CAT_INSUFFICIENT_PRIVILEGE_LEVEL,
                     "Removing child resource requires rodsadmin");
    }
    try {
        std::shared_ptr<CatalogStore> store;
        if (auto err = get_catalog_store(ctx, store); !err.ok()) {
            return err;
        }
        const auto name_it = resc_input->find(irods::RESOURCE_NAME);
        const auto child_it = resc_input->find(irods::RESOURCE_CHILDREN);
        if (name_it == resc_input->end() || child_it == resc_input->end() ||
            name_it->second.empty() || child_it->second.empty()) {
            return ERROR(SYS_INVALID_INPUT_PARAM, "Parent name and child string are required");
        }

        irods::children_parser parser;
        parser.set_string(child_it->second);
        std::string child_name;
        parser.first_child(child_name);
        if (child_name.empty()) {
            child_name = child_it->second;
        }
        return store->remove_child_resource(name_it->second, child_name);
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_del_child_resc_op");
    }
}

irods::error db_update_resc_obj_count_op(irods::plugin_context& ctx,
                                         const std::string* resc_name,
                                         int delta) {
    if (resc_name == nullptr || resc_name->empty()) {
        return ERROR(CAT_INVALID_ARGUMENT, "Null or empty resource name");
    }
    try {
        std::shared_ptr<CatalogStore> store;
        if (auto err = get_catalog_store(ctx, store); !err.ok()) {
            return err;
        }
        snowflake_id_t rsid = 0;
        if (auto err = store->resolve_resource_name(*resc_name, rsid); !err.ok()) {
            return err;
        }
        const resc_id_t rid = read_node_numeric_id(*store, rsid);
        if (rid == 0) {
            return ERROR(CAT_INVALID_RESOURCE, "Resource numeric ID missing for " + *resc_name);
        }
        return store->update_resource_object_count(rid, delta);
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_update_resc_obj_count_op");
    }
}

// ============================================================================
// Users, Groups, Passwords & Session Tokens
// ============================================================================

irods::error db_reg_user_re_op(irods::plugin_context& ctx, userInfo_t* info) {
    if (info == nullptr) {
        return ERROR(SYS_INVALID_INPUT_PARAM, "Null userInfo_t");
    }
    if (!is_privileged_ctx(ctx)) {
        return ERROR(CAT_INSUFFICIENT_PRIVILEGE_LEVEL, "Registering user requires rodsadmin");
    }
    try {
        std::shared_ptr<CatalogStore> store;
        if (auto err = get_catalog_store(ctx, store); !err.ok()) {
            return err;
        }

        char parsed_name[NAME_LEN]{};
        char parsed_zone[NAME_LEN]{};
        const int status = parseUserName(info->userName, parsed_name, parsed_zone);
        if (status < 0) {
            return ERROR(status, "Invalid username format");
        }

        std::string zone_to_use;
        if (parsed_zone[0] != '\0') {
            zone_to_use = parsed_zone;
        } else if (info->rodsZone[0] != '\0') {
            zone_to_use = safe_string(info->rodsZone);
        } else {
            zone_to_use = store->get_local_zone_name();
        }

        user u;
        u.name = parsed_name;
        u.zone = zone_to_use;
        u.type = safe_string(info->userType);
        if (u.type.empty()) u.type = "rodsuser";
        u.dn = safe_string(info->authInfo.authStr);
        u.info = safe_string(info->userOtherInfo.userInfo);
        u.comment = safe_string(info->userOtherInfo.userComments);
        if (info->sysUid > 0) {
            u.id = static_cast<user_id_t>(info->sysUid);
        }

        user_id_t out_id = 0;
        auto err = store->register_user(u, out_id);
        if (!err.ok()) {
            return err;
        }
        info->sysUid = static_cast<int>(out_id);
        if (info->rodsZone[0] == '\0') {
            rstrcpy(info->rodsZone, zone_to_use.c_str(), NAME_LEN);
        }
        return SUCCESS();
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_reg_user_re_op");
    }
}

irods::error db_del_user_re_op(irods::plugin_context& ctx, userInfo_t* info) {
    if (info == nullptr) {
        return ERROR(SYS_INVALID_INPUT_PARAM, "Null userInfo_t");
    }
    if (ctx.comm() != nullptr && !is_privileged_ctx(ctx)) {
        return ERROR(CAT_INSUFFICIENT_PRIVILEGE_LEVEL, "Deleting user requires rodsadmin");
    }

    try {
        std::shared_ptr<CatalogStore> store;
        if (auto err = get_catalog_store(ctx, store); !err.ok()) {
            return err;
        }

        char parsed_name[NAME_LEN]{};
        char parsed_zone[NAME_LEN]{};
        const int status = parseUserName(info->userName, parsed_name, parsed_zone);
        if (status < 0) {
            return ERROR(status, "Invalid username format");
        }

        std::string zone_to_use = store->get_local_zone_name();
        if (parsed_zone[0] != '\0') {
            zone_to_use = parsed_zone;
        } else if (info->rodsZone[0] != '\0') {
            zone_to_use = safe_string(info->rodsZone);
        }

        if (ctx.comm() != nullptr &&
            std::strcmp(ctx.comm()->clientUser.userName, parsed_name) == 0 &&
            std::strcmp(ctx.comm()->clientUser.rodsZone, zone_to_use.c_str()) == 0) {
            return ERROR(CAT_INVALID_USER, "Cannot remove your own admin account");
        }

        return store->delete_user(parsed_name, zone_to_use);
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_del_user_re_op");
    }
}

irods::error db_mod_user_op(irods::plugin_context& ctx,
                            const char* user_name,
                            const char* option,
                            const char* value) {
    if (user_name == nullptr || *user_name == '\0' || option == nullptr || *option == '\0' ||
        value == nullptr) {
        return ERROR(SYS_INVALID_INPUT_PARAM, "Null parameter in db_mod_user_op");
    }

    try {
        std::shared_ptr<CatalogStore> store;
        std::shared_ptr<PluginState> state;
        if (auto err = get_catalog_store(ctx, store, &state); !err.ok()) {
            return err;
        }

        char parsed_name[NAME_LEN]{};
        char parsed_zone[NAME_LEN]{};
        std::string target_user = safe_string(user_name);
        std::string target_zone;
        if (parseUserName(user_name, parsed_name, parsed_zone) >= 0) {
            target_user = parsed_name;
            target_zone = parsed_zone;
        }
        const std::string eff_target_zone =
            target_zone.empty() ? store->get_local_zone_name() : target_zone;

        std::string opt = safe_string(option);
        std::string val = safe_string(value);
        ScrubString scrub_val{val};

        if (ctx.comm() != nullptr && !is_privileged_ctx(ctx)) {
            const std::string caller = resolve_user_from_ctx(ctx, *state);
            const std::string caller_zone = resolve_zone_from_ctx(ctx, *store);
            const bool is_self =
                (!caller.empty() && caller == target_user && caller_zone == eff_target_zone);
            const bool allowed_opt = (opt == "password" || opt == "temp_password");
            if (!is_self || !allowed_opt) {
                return ERROR(CAT_INSUFFICIENT_PRIVILEGE_LEVEL,
                             "Non-admin may only update their own password");
            }
        }

        if (opt == "password") {
            std::string chal_sig;
            {
                std::lock_guard<std::mutex> lock(state->mu);
                chal_sig = state->prev_chal_sig;
            }
            if (!chal_sig.empty()) {
                char decoded[MAX_PASSWORD_LEN + 32]{};
                ScrubBuffer scrub_dec{decoded, sizeof(decoded)};
                const int ec = decode_obfuscated_password(
                    ctx, *state, *store, value, decoded, sizeof(decoded));
                if (ec < 0) {
                    return ERROR(ec, "decode_obfuscated_password failed");
                }
                val = decoded;
            }
        } else if (opt == "password-unobfuscated") {
            opt = "password";
        }

        return store->modify_user(target_user, opt, val, target_zone);
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_mod_user_op");
    }
}

irods::error db_mod_group_op(irods::plugin_context& ctx,
                             const char* group_name,
                             const char* option,
                             const char* user_name,
                             const char* zone_name) {
    if (group_name == nullptr || *group_name == '\0' || option == nullptr || *option == '\0' ||
        user_name == nullptr || *user_name == '\0') {
        return ERROR(CAT_INVALID_ARGUMENT, "Invalid db_mod_group_op arguments");
    }
    if (!is_privileged_ctx(ctx)) {
        return ERROR(CAT_INSUFFICIENT_PRIVILEGE_LEVEL, "Group modification requires rodsadmin");
    }

    try {
        std::shared_ptr<CatalogStore> store;
        if (auto err = get_catalog_store(ctx, store); !err.ok()) {
            return err;
        }
        const std::string zone_s = (zone_name != nullptr && *zone_name != '\0')
                                       ? safe_string(zone_name)
                                       : store->get_local_zone_name();
        const std::string opt_s = safe_string(option);
        if (opt_s == "add") {
            return store->add_user_to_group(safe_string(user_name), zone_s, safe_string(group_name));
        }
        if (opt_s == "remove") {
            return store->remove_user_from_group(
                safe_string(user_name), zone_s, safe_string(group_name));
        }
        return ERROR(CAT_INVALID_ARGUMENT, "Unsupported mod_group option: " + opt_s);
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_mod_group_op");
    }
}

irods::error db_update_pam_password_op(irods::plugin_context& ctx,
                                       const char* user_name,
                                       int ttl,
                                       const char* /*test_time*/,
                                       char** password_buffer,
                                       std::size_t password_buffer_size) {
    if (user_name == nullptr || *user_name == '\0' || password_buffer == nullptr ||
        *password_buffer == nullptr) {
        return ERROR(CAT_INVALID_ARGUMENT, "Null parameter in db_update_pam_password_op");
    }
    constexpr std::size_t kRandomPwLen = MAX_PASSWORD_LEN - 8;
    if (kRandomPwLen + 1 > password_buffer_size) {
        return ERROR(SYS_INVALID_INPUT_PARAM, "Password buffer too small");
    }

    try {
        std::shared_ptr<CatalogStore> store;
        std::shared_ptr<PluginState> state;
        if (auto err = get_catalog_store(ctx, store, &state); !err.ok()) {
            return err;
        }
        const std::string target_user = safe_string(user_name);
        if (ctx.comm() != nullptr && !is_privileged_ctx(ctx)) {
            const std::string caller = resolve_user_from_ctx(ctx, *state);
            if (caller.empty() || caller != target_user) {
                return ERROR(CAT_INSUFFICIENT_PRIVILEGE_LEVEL,
                             "Cannot update PAM password for another user");
            }
        }
        std::string new_pw = irods::generate_random_alphanumeric_string(kRandomPwLen);
        ScrubString scrub_pw{new_pw};
        auto err = store->update_pam_password(
            target_user, store->get_local_zone_name(), new_pw, ttl);
        if (!err.ok()) {
            return err;
        }
        std::strncpy(*password_buffer, new_pw.c_str(), password_buffer_size - 1);
        (*password_buffer)[password_buffer_size - 1] = '\0';
        return SUCCESS();
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_update_pam_password_op");
    }
}

irods::error db_make_temp_pw_op(irods::plugin_context& ctx,
                                char* pw_value_to_hash,
                                const char* other_user) {
    if (pw_value_to_hash == nullptr || other_user == nullptr) {
        return ERROR(CAT_INVALID_ARGUMENT, "Null parameter in db_make_temp_pw_op");
    }
    try {
        std::shared_ptr<CatalogStore> store;
        std::shared_ptr<PluginState> state;
        if (auto err = get_catalog_store(ctx, store, &state); !err.ok()) {
            return err;
        }
        const std::string caller = resolve_user_from_ctx(ctx, *state);
        const std::string other_s = safe_string(other_user);
        if (ctx.comm() != nullptr && !is_privileged_ctx(ctx)) {
            if (caller.empty()) {
                return ERROR(CAT_INSUFFICIENT_PRIVILEGE_LEVEL,
                             "Missing calling user for temporary password");
            }
            if (!other_s.empty() && other_s != caller) {
                return ERROR(CAT_INSUFFICIENT_PRIVILEGE_LEVEL,
                             "Creating temporary password for another user requires rodsadmin");
            }
        }
        const std::string target_user = !other_s.empty() ? other_s : caller;
        const std::string zone = resolve_zone_from_ctx(ctx, *store);

        std::string temp_pw;
        ScrubString scrub_tpw{temp_pw};
        auto err = store->make_temp_password(target_user, zone, temp_pw);
        if (!err.ok()) {
            return err;
        }
        std::snprintf(pw_value_to_hash, MAX_PASSWORD_LEN, "%s", temp_pw.c_str());
        return SUCCESS();
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_make_temp_pw_op");
    }
}

irods::error db_make_limited_pw_op(irods::plugin_context& ctx,
                                   int ttl,
                                   char* pw_value_to_hash) {
    if (pw_value_to_hash == nullptr) {
        return ERROR(CAT_INVALID_ARGUMENT, "Null parameter in db_make_limited_pw_op");
    }
    try {
        std::shared_ptr<CatalogStore> store;
        std::shared_ptr<PluginState> state;
        if (auto err = get_catalog_store(ctx, store, &state); !err.ok()) {
            return err;
        }
        const std::string target_user = resolve_user_from_ctx(ctx, *state);
        if (target_user.empty()) {
            return ERROR(CAT_INSUFFICIENT_PRIVILEGE_LEVEL, "Missing calling user");
        }
        const std::string zone = resolve_zone_from_ctx(ctx, *store);

        std::string temp_pw;
        ScrubString scrub_tpw{temp_pw};
        auto err = store->make_limited_password(target_user, zone, ttl, temp_pw);
        if (!err.ok()) {
            return err;
        }
        std::snprintf(pw_value_to_hash, MAX_PASSWORD_LEN, "%s", temp_pw.c_str());
        return SUCCESS();
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_make_limited_pw_op");
    }
}

irods::error db_make_session_token_op(irods::plugin_context& ctx,
                                      const char* json_input,
                                      char** out_token) {
    if (json_input == nullptr || out_token == nullptr) {
        return ERROR(SYS_INVALID_INPUT_PARAM, "Null parameter in db_make_session_token_op");
    }
    *out_token = nullptr;
    try {
        std::shared_ptr<CatalogStore> store;
        std::shared_ptr<PluginState> state;
        if (auto err = get_catalog_store(ctx, store, &state); !err.ok()) {
            return err;
        }
        const auto j = nlohmann::json::parse(json_input);
        const std::string uname = j.at("user_name").get<std::string>();
        const std::string zname = j.value("zone_name", store->get_local_zone_name());
        std::string token = j.value("token", std::string{});
        if (token.empty()) {
            token = irods::generate_random_alphanumeric_string(32);
        }
        int ttl = 3600;
        if (j.contains("ttl_seconds")) {
            if (!j.at("ttl_seconds").is_number_integer()) {
                return ERROR(CAT_INVALID_ARGUMENT, "ttl_seconds must be an integer");
            }
            ttl = j.at("ttl_seconds").get<int>();
        }
        bool no_expire = false;
        if (j.contains("expires")) {
            if (!j.at("expires").is_boolean()) {
                return ERROR(CAT_INVALID_ARGUMENT, "expires must be a boolean");
            }
            if (!j.at("expires").get<bool>()) {
                no_expire = true;
                ttl = 0;
            }
        }

        if (ctx.comm() != nullptr && !is_privileged_ctx(ctx)) {
            if (no_expire || ttl == 0) {
                return ERROR(CAT_INSUFFICIENT_PRIVILEGE_LEVEL,
                             "Non-expiring session tokens require rodsadmin");
            }
            const std::string caller = resolve_user_from_ctx(ctx, *state);
            const std::string caller_zone = resolve_zone_from_ctx(ctx, *store);
            if (caller.empty() || caller != uname || caller_zone != zname) {
                return ERROR(CAT_INSUFFICIENT_PRIVILEGE_LEVEL,
                             "Cannot create session token for another user");
            }
        }

        auto err = store->make_session_token(uname, zname, token, ttl);
        if (!err.ok()) {
            return err;
        }
        char* dup = ::strdup(token.c_str());
        if (dup == nullptr) {
            return ERROR(SYS_MALLOC_ERR, "Failed to allocate session token string");
        }
        *out_token = dup;
        return SUCCESS();
    } catch (const nlohmann::json::exception& e) {
        return ERROR(CAT_INVALID_ARGUMENT, e.what());
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_make_session_token_op");
    }
}

irods::error db_check_session_token_op(irods::plugin_context& ctx,
                                       const char* json_input,
                                       int* out_valid) {
    if (json_input == nullptr || out_valid == nullptr) {
        return ERROR(SYS_INVALID_INPUT_PARAM, "Null parameter in db_check_session_token_op");
    }
    *out_valid = 0;
    try {
        std::shared_ptr<CatalogStore> store;
        if (auto err = get_catalog_store(ctx, store); !err.ok()) {
            return err;
        }
        const auto j = nlohmann::json::parse(json_input);
        const std::string uname = j.at("user_name").get<std::string>();
        const std::string zname = j.value("zone_name", store->get_local_zone_name());
        std::string token;
        if (j.contains("session_token")) {
            token = j.at("session_token").get<std::string>();
        } else {
            token = j.at("token").get<std::string>();
        }

        bool valid = false;
        auto err = store->check_session_token(uname, zname, token, valid);
        if (!err.ok()) {
            return err;
        }
        *out_valid = valid ? 1 : 0;
        return SUCCESS();
    } catch (const nlohmann::json::exception& e) {
        return ERROR(CAT_INVALID_ARGUMENT, e.what());
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_check_session_token_op");
    }
}

irods::error db_remove_session_tokens_op(irods::plugin_context& ctx, const char* json_input) {
    if (json_input == nullptr) {
        return ERROR(SYS_INVALID_INPUT_PARAM, "Null json_input in db_remove_session_tokens_op");
    }
    try {
        std::shared_ptr<CatalogStore> store;
        std::shared_ptr<PluginState> state;
        if (auto err = get_catalog_store(ctx, store, &state); !err.ok()) {
            return err;
        }
        const auto j = nlohmann::json::parse(json_input);
        if (!j.is_object()) {
            return ERROR(CAT_INVALID_ARGUMENT, "Session token removal payload must be a JSON object");
        }

        bool expired_only = false;
        if (j.contains("expired_only")) {
            if (!j.at("expired_only").is_boolean()) {
                return ERROR(CAT_INVALID_ARGUMENT, "expired_only must be a boolean");
            }
            expired_only = j.at("expired_only").get<bool>();
        }

        const bool has_user = j.contains("user_name");
        const bool has_zone = j.contains("zone_name");
        std::string uname;
        std::string zname;
        if (has_user) {
            if (!j.at("user_name").is_string()) {
                return ERROR(CAT_INVALID_ARGUMENT, "user_name must be a string");
            }
            uname = j.at("user_name").get<std::string>();
        }
        if (has_zone) {
            if (!j.at("zone_name").is_string()) {
                return ERROR(CAT_INVALID_ARGUMENT, "zone_name must be a string");
            }
            zname = j.at("zone_name").get<std::string>();
        }

        // Per icatHighLevelRoutines.hpp:693-698:
        // If user_name or zone_name is specified as empty string, no user matches -> delete none.
        if ((has_user && uname.empty()) || (has_zone && zname.empty())) {
            if (ctx.comm() != nullptr && !is_privileged_ctx(ctx)) {
                return ERROR(CAT_INSUFFICIENT_PRIVILEGE_LEVEL,
                             "Removing session tokens requires matching user or rodsadmin");
            }
            return SUCCESS();
        }

        const std::string eff_zone = has_zone ? zname : store->get_local_zone_name();

        if (ctx.comm() != nullptr && !is_privileged_ctx(ctx)) {
            if (!has_user) {
                return ERROR(CAT_INSUFFICIENT_PRIVILEGE_LEVEL,
                             "Removing all users' session tokens requires rodsadmin");
            }
            const std::string caller = resolve_user_from_ctx(ctx, *state);
            const std::string caller_zone = resolve_zone_from_ctx(ctx, *store);
            if (caller.empty() || caller != uname || caller_zone != eff_zone) {
                return ERROR(CAT_INSUFFICIENT_PRIVILEGE_LEVEL,
                             "Removing another user's session tokens requires rodsadmin");
            }
        }

        if (!has_user) {
            return store->remove_session_tokens("", "", expired_only);
        }
        return store->remove_session_tokens(uname, eff_zone, expired_only);
    } catch (const nlohmann::json::exception& e) {
        return ERROR(CAT_INVALID_ARGUMENT, e.what());
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_remove_session_tokens_op");
    }
}

irods::error db_remove_password_op(irods::plugin_context& ctx, const char* json_input) {
    if (json_input == nullptr) {
        return ERROR(SYS_INVALID_INPUT_PARAM, "Null json_input in db_remove_password_op");
    }
    try {
        std::shared_ptr<CatalogStore> store;
        std::shared_ptr<PluginState> state;
        if (auto err = get_catalog_store(ctx, store, &state); !err.ok()) {
            return err;
        }
        const auto j = nlohmann::json::parse(json_input);
        const std::string uname = j.at("user_name").get<std::string>();
        const std::string zname = j.value("zone_name", store->get_local_zone_name());
        if (ctx.comm() != nullptr && !is_privileged_ctx(ctx)) {
            const std::string caller = resolve_user_from_ctx(ctx, *state);
            const std::string caller_zone = resolve_zone_from_ctx(ctx, *store);
            if (caller.empty() || caller != uname || caller_zone != zname) {
                return ERROR(CAT_INSUFFICIENT_PRIVILEGE_LEVEL,
                             "Removing another user's password requires rodsadmin");
            }
        }
        return store->remove_password(uname, zname);
    } catch (const nlohmann::json::exception& e) {
        return ERROR(CAT_INVALID_ARGUMENT, e.what());
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_remove_password_op");
    }
}

// ============================================================================
// Metadata (AVUs)
// ============================================================================

irods::error db_set_avu_metadata_op(irods::plugin_context& ctx,
                                    const char* type,
                                    const char* target,
                                    const char* attr,
                                    const char* val,
                                    const char* units,
                                    const KeyValPair* cond_input) {
    if (attr == nullptr || *attr == '\0' || val == nullptr || *val == '\0') {
        return ERROR(CAT_INVALID_ARGUMENT, "AVU attribute and value are required");
    }
    try {
        std::shared_ptr<CatalogStore> store;
        std::shared_ptr<PluginState> state;
        if (auto err = get_catalog_store(ctx, store, &state); !err.ok()) {
            return err;
        }
        snowflake_id_t target_sid = 0;
        if (auto err = check_avu_access(ctx, *state, *store, type, target, "write", cond_input, target_sid);
            !err.ok()) {
            return err;
        }
        avu m;
        m.attribute = safe_string(attr);
        m.value = safe_string(val);
        m.units = safe_string(units);
        return store->set_avu_metadata(safe_string(type), safe_string(target), m);
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_set_avu_metadata_op");
    }
}

irods::error db_add_avu_metadata_op(irods::plugin_context& ctx,
                                    const char* type,
                                    const char* target,
                                    const char* attr,
                                    const char* val,
                                    const char* units,
                                    const KeyValPair* cond_input) {
    if (attr == nullptr || *attr == '\0' || val == nullptr || *val == '\0') {
        return ERROR(CAT_INVALID_ARGUMENT, "AVU attribute and value are required");
    }
    try {
        std::shared_ptr<CatalogStore> store;
        std::shared_ptr<PluginState> state;
        if (auto err = get_catalog_store(ctx, store, &state); !err.ok()) {
            return err;
        }
        snowflake_id_t target_sid = 0;
        if (auto err = check_avu_access(ctx, *state, *store, type, target, "write", cond_input, target_sid);
            !err.ok()) {
            return err;
        }
        avu m;
        m.attribute = safe_string(attr);
        m.value = safe_string(val);
        m.units = safe_string(units);
        return store->add_avu_metadata(safe_string(type), safe_string(target), m);
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_add_avu_metadata_op");
    }
}

irods::error db_del_avu_metadata_op(irods::plugin_context& ctx,
                                    int option,
                                    const char* type,
                                    const char* target,
                                    const char* attr,
                                    const char* val,
                                    const char* units,
                                    int /*no_commit*/,
                                    const KeyValPair* cond_input) {
    if (attr == nullptr || *attr == '\0') {
        return ERROR(CAT_INVALID_ARGUMENT, "AVU attribute is required");
    }
    try {
        std::shared_ptr<CatalogStore> store;
        std::shared_ptr<PluginState> state;
        if (auto err = get_catalog_store(ctx, store, &state); !err.ok()) {
            return err;
        }
        snowflake_id_t target_sid = 0;
        if (auto err = check_avu_access(ctx, *state, *store, type, target, "write", cond_input, target_sid);
            !err.ok()) {
            return err;
        }
        avu m;
        m.attribute = safe_string(attr);
        m.value = safe_string(val);
        m.units = safe_string(units);
        return store->delete_avu_metadata(safe_string(type), safe_string(target), m, option);
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_del_avu_metadata_op");
    }
}

irods::error db_mod_avu_metadata_op(irods::plugin_context& ctx,
                                    const char* type,
                                    const char* target,
                                    const char* attr,
                                    const char* val,
                                    const char* units_or_arg0,
                                    const char* arg1,
                                    const char* arg2,
                                    const char* arg3,
                                    const KeyValPair* cond_input) {
    if (type == nullptr || target == nullptr || attr == nullptr || val == nullptr ||
        units_or_arg0 == nullptr) {
        return ERROR(CAT_INVALID_ARGUMENT, "Null parameter in db_mod_avu_metadata_op");
    }

    try {
        std::shared_ptr<CatalogStore> store;
        std::shared_ptr<PluginState> state;
        if (auto err = get_catalog_store(ctx, store, &state); !err.ok()) {
            return err;
        }
        snowflake_id_t target_sid = 0;
        if (auto err = check_avu_access(ctx, *state, *store, type, target, "write", cond_input, target_sid);
            !err.ok()) {
            return err;
        }

        const char* first_mod = nullptr;
        const char* old_units = "";
        const char* new_attr = "";
        const char* new_val = "";
        const char* new_units = nullptr;

        const int first_type = check_mod_avu_arg_type(units_or_arg0);
        if (first_type == 0) {
            old_units = units_or_arg0;
        } else {
            first_mod = units_or_arg0;
        }

        bool attr_set = false;
        bool val_set = false;
        bool unit_set = false;

        for (const char* arg : {first_mod, arg1, arg2, arg3}) {
            if (arg == nullptr || *arg == '\0') continue;
            const int atype = check_mod_avu_arg_type(arg);
            if (atype == 1) {
                if (attr_set) return ERROR(CAT_INVALID_ARGUMENT, "Duplicate n: modifier");
                attr_set = true;
                new_attr = arg + 2;
            } else if (atype == 2) {
                if (val_set) return ERROR(CAT_INVALID_ARGUMENT, "Duplicate v: modifier");
                val_set = true;
                new_val = arg + 2;
            } else if (atype == 3) {
                if (unit_set) return ERROR(CAT_INVALID_ARGUMENT, "Duplicate u: modifier");
                unit_set = true;
                new_units = arg + 2;
            } else {
                return ERROR(CAT_INVALID_ARGUMENT, "Invalid AVU modifier: " + safe_string(arg));
            }
        }

        if (*new_attr == '\0' && *new_val == '\0' && new_units == nullptr) {
            return ERROR(CAT_INVALID_ARGUMENT, "No AVU modification specified");
        }
        if (*new_attr == '\0') new_attr = attr;
        if (*new_val == '\0') new_val = val;
        if (new_units == nullptr) new_units = old_units;

        avu old_m;
        old_m.attribute = safe_string(attr);
        old_m.value = safe_string(val);
        old_m.units = safe_string(old_units);

        avu new_m;
        new_m.attribute = safe_string(new_attr);
        new_m.value = safe_string(new_val);
        new_m.units = safe_string(new_units);

        return store->modify_avu_metadata(safe_string(type), safe_string(target), old_m, new_m);
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_mod_avu_metadata_op");
    }
}

irods::error db_copy_avu_metadata_op(irods::plugin_context& ctx,
                                     const char* src_type,
                                     const char* dst_type,
                                     const char* src_name,
                                     const char* dst_name,
                                     const KeyValPair* cond_input) {
    if (src_type == nullptr || dst_type == nullptr || src_name == nullptr || dst_name == nullptr) {
        return ERROR(CAT_INVALID_ARGUMENT, "Null parameter in db_copy_avu_metadata_op");
    }
    try {
        std::shared_ptr<CatalogStore> store;
        std::shared_ptr<PluginState> state;
        if (auto err = get_catalog_store(ctx, store, &state); !err.ok()) {
            return err;
        }
        snowflake_id_t src_sid = 0;
        if (auto err = check_avu_access(ctx, *state, *store, src_type, src_name, "read", cond_input, src_sid);
            !err.ok()) {
            return err;
        }
        snowflake_id_t dst_sid = 0;
        if (auto err = check_avu_access(ctx, *state, *store, dst_type, dst_name, "write", cond_input, dst_sid);
            !err.ok()) {
            return err;
        }
        return store->copy_avu_metadata(
            safe_string(src_type), safe_string(src_name), safe_string(dst_type), safe_string(dst_name));
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_copy_avu_metadata_op");
    }
}

irods::error db_del_unused_avus_op(irods::plugin_context& ctx) {
    if (!is_privileged_ctx(ctx)) {
        return ERROR(CAT_INSUFFICIENT_PRIVILEGE_LEVEL, "Deleting unused AVUs requires rodsadmin");
    }
    try {
        std::shared_ptr<CatalogStore> store;
        if (auto err = get_catalog_store(ctx, store); !err.ok()) {
            return err;
        }
        return store->delete_unused_avus();
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_del_unused_avus_op");
    }
}

// ============================================================================
// Access Control & Tickets
// ============================================================================

irods::error db_mod_access_control_op(irods::plugin_context& ctx,
                                      int recursive,
                                      const char* access_level,
                                      const char* user_name,
                                      const char* zone_name,
                                      const char* path) {
    if (access_level == nullptr || user_name == nullptr || path == nullptr) {
        return ERROR(CAT_INVALID_ARGUMENT, "Null parameter in db_mod_access_control_op");
    }
    try {
        std::shared_ptr<CatalogStore> store;
        std::shared_ptr<PluginState> state;
        if (auto err = get_catalog_store(ctx, store, &state); !err.ok()) {
            return err;
        }

        std::string level_s = safe_string(access_level);
        if (level_s.starts_with("admin:")) {
            if (ctx.comm() != nullptr && !is_privileged_ctx(ctx)) {
                return ERROR(CAT_INSUFFICIENT_PRIVILEGE_LEVEL,
                             "admin: ACL modification requires rodsadmin privilege");
            }
            level_s.erase(0, 6);
        }

        const std::string path_s = safe_string(path);
        if (ctx.comm() != nullptr && !is_privileged_ctx(ctx)) {
            const std::string caller = resolve_user_from_ctx(ctx, *state);
            if (caller.empty()) {
                return ERROR(CAT_INSUFFICIENT_PRIVILEGE_LEVEL,
                             "Missing client user for ACL modification");
            }
            const std::string caller_zone = resolve_zone_from_ctx(ctx, *store);
            const snowflake_id_t caller_sid = store->resolve_user(caller, caller_zone);
            if (caller_sid == 0) {
                return ERROR(CAT_INSUFFICIENT_PRIVILEGE_LEVEL,
                             "Unknown client user for ACL modification: " + caller);
            }
            snowflake_id_t target_sid = 0;
            EntityType target_type = EntityType::DataObject;
            auto rerr = store->resolve_path(path_s, target_sid, target_type);
            if (!rerr.ok() || target_sid == 0) {
                return rerr.ok() ? ERROR(CAT_UNKNOWN_FILE, "Path not found: " + path_s) : rerr;
            }
            bool allowed = false;
            auto perr = store->check_permission(caller_sid, target_sid, "own", allowed, false);
            if (!perr.ok()) {
                return perr;
            }
            if (!allowed) {
                return ERROR(CAT_NO_ACCESS_PERMISSION,
                             "User does not own target for ACL modification: " + path_s);
            }
        }

        const std::string zone_s = (zone_name != nullptr && *zone_name != '\0')
                                       ? safe_string(zone_name)
                                       : store->get_local_zone_name();
        return store->set_access(safe_string(user_name), zone_s, path_s, level_s, recursive != 0);
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_mod_access_control_op");
    }
}

irods::error db_mod_access_control_resc_op(irods::plugin_context& ctx,
                                           int /*recursive*/,
                                           const char* access_level,
                                           const char* user_name,
                                           const char* zone_name,
                                           const char* resc_name) {
    if (access_level == nullptr || user_name == nullptr || resc_name == nullptr ||
        *resc_name == '\0') {
        return ERROR(CAT_INVALID_ARGUMENT, "Null parameter in db_mod_access_control_resc_op");
    }
    if (ctx.comm() != nullptr && !is_privileged_ctx(ctx)) {
        return ERROR(CAT_INSUFFICIENT_PRIVILEGE_LEVEL,
                     "Resource ACL modification requires rodsadmin privilege");
    }
    try {
        std::shared_ptr<CatalogStore> store;
        if (auto err = get_catalog_store(ctx, store); !err.ok()) {
            return err;
        }
        std::string level_s = safe_string(access_level);
        if (level_s.starts_with("admin:")) {
            level_s.erase(0, 6);
        }
        const std::string zone_s = (zone_name != nullptr && *zone_name != '\0')
                                       ? safe_string(zone_name)
                                       : store->get_local_zone_name();
        return store->set_resource_access(
            safe_string(user_name), zone_s, safe_string(resc_name), level_s);
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_mod_access_control_resc_op");
    }
}

irods::error db_mod_ticket_op(irods::plugin_context& ctx,
                              const char* op_name,
                              const char* ticket_string,
                              const char* arg3,
                              const char* arg4,
                              const char* arg5,
                              const KeyValPair* cond_input) {
    if (op_name == nullptr || *op_name == '\0') {
        return ERROR(SYS_INTERNAL_NULL_INPUT_ERR, "Null op_name in db_mod_ticket_op");
    }

    try {
        std::shared_ptr<CatalogStore> store;
        std::shared_ptr<PluginState> state;
        if (auto err = get_catalog_store(ctx, store, &state); !err.ok()) {
            return err;
        }

        const std::string op_s = safe_string(op_name);
        if (op_s == "session") {
            const std::string addr = (arg3 != nullptr && *arg3 != '\0')
                                         ? safe_string(arg3)
                                         : (ctx.comm() != nullptr ? safe_string(ctx.comm()->clientAddr)
                                                                  : std::string{});
            std::lock_guard<std::mutex> lock(state->mu);
            state->session_ticket = safe_string(ticket_string);
            state->session_client_addr = addr;
            if (ctx.comm() != nullptr) {
                state->session_client_user = safe_string(ctx.comm()->clientUser.userName);
                state->session_client_zone = safe_string(ctx.comm()->clientUser.rodsZone);
            }
            return SUCCESS();
        }

        bool is_admin = false;
        if (cond_input != nullptr &&
            getValByKey(const_cast<KeyValPair*>(cond_input), ADMIN_KW) != nullptr) {
            if (!is_privileged_ctx(ctx)) {
                return ERROR(CAT_INSUFFICIENT_PRIVILEGE_LEVEL, "User is not a rodsadmin");
            }
            is_admin = true;
        } else if (ctx.comm() == nullptr) {
            is_admin = true;
        }

        const std::string client_user = resolve_user_from_ctx(ctx, *state);
        const std::string client_zone = resolve_zone_from_ctx(ctx, *store);

        if (op_s == "create") {
            if (ticket_string == nullptr || *ticket_string == '\0') {
                return ERROR(CAT_TICKET_INVALID, "Ticket string cannot be empty");
            }
            if (parse_u64_strict(ticket_string).has_value()) {
                return ERROR(CAT_TICKET_INVALID, "Ticket string cannot be purely numeric");
            }

            if (client_user.empty()) {
                return ERROR(CAT_INVALID_USER, "Missing calling user for ticket creation");
            }
            const snowflake_id_t user_sid = store->resolve_user(client_user, client_zone);
            if (user_sid == 0) {
                return ERROR(CAT_INVALID_USER,
                             "Invalid calling user for ticket creation: " + client_user);
            }

            std::string target_path = safe_string(arg4);
            snowflake_id_t target_sid = 0;
            EntityType target_type = EntityType::DataObject;
            if (!store->resolve_path(target_path, target_sid, target_type).ok() || target_sid == 0) {
                if (!target_path.empty() && target_path.front() != '/') {
                    const std::string home_path =
                        "/" + client_zone + "/home/" + client_user + "/" + target_path;
                    if (store->resolve_path(home_path, target_sid, target_type).ok() &&
                        target_sid != 0) {
                        target_path = home_path;
                    }
                }
            }
            if (target_sid == 0) {
                return ERROR(CAT_UNKNOWN_FILE, "Ticket target not found: " + target_path);
            }

            const std::string ticket_type = safe_string(arg3);
            if (ctx.comm() != nullptr && !is_privileged_ctx(ctx)) {
                const std::string_view req_perm =
                    (ticket_type == "write") ? "modify_object" : "read_object";
                bool allowed = false;
                auto perr = store->check_permission(user_sid, target_sid, req_perm, allowed, false);
                if (!perr.ok()) {
                    return perr;
                }
                if (!allowed) {
                    return ERROR(CAT_NO_ACCESS_PERMISSION,
                                 "User does not have permission to create ticket on " + target_path);
                }
            }

            uint64_t ticket_id = 0;
            if (auto err = store->get_next_sequence_value("R_ObjectID", ticket_id); !err.ok()) {
                return err;
            }
            return store->create_ticket(ticket_id,
                                        safe_string(ticket_string),
                                        ticket_type,
                                        target_sid,
                                        target_type,
                                        user_sid,
                                        client_user,
                                        target_path);
        }

        if (op_s == "delete") {
            return store->delete_ticket(safe_string(ticket_string), client_user, is_admin);
        }

        if (op_s == "mod") {
            return store->modify_ticket(safe_string(ticket_string),
                                        safe_string(arg3),
                                        safe_string(arg4),
                                        safe_string(arg5),
                                        client_user,
                                        is_admin);
        }

        return ERROR(CAT_INVALID_ARGUMENT, "Unsupported ticket operation: " + op_s);
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_mod_ticket_op");
    }
}

irods::error db_update_ticket_write_byte_count_op(irods::plugin_context& ctx,
                                                  rodsLong_t data_id,
                                                  rodsLong_t bytes) {
    try {
        std::shared_ptr<CatalogStore> store;
        std::shared_ptr<PluginState> state;
        if (auto err = get_catalog_store(ctx, store, &state); !err.ok()) {
            return err;
        }
        std::string ticket;
        {
            std::lock_guard<std::mutex> lock(state->mu);
            ticket = state->session_ticket;
        }
        if (ticket.empty()) {
            return SUCCESS();
        }
        const snowflake_id_t dsid =
            store->make_id(EntityType::DataObject, static_cast<uint64_t>(data_id));
        return store->update_ticket_write_bytes(ticket, dsid, static_cast<int64_t>(bytes));
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_update_ticket_write_byte_count_op");
    }
}

// ============================================================================
// Delay Rules
// ============================================================================

irods::error db_reg_rule_exec_op(irods::plugin_context& ctx, ruleExecSubmitInp_t* info) {
    if (info == nullptr) {
        return ERROR(SYS_INVALID_INPUT_PARAM, "Null ruleExecSubmitInp_t");
    }
    try {
        std::shared_ptr<CatalogStore> store;
        if (auto err = get_catalog_store(ctx, store); !err.ok()) {
            return err;
        }
        rule_exec re;
        re.id = 0;
        re.name = safe_string(info->ruleName);
        re.rei_file_path = safe_string(info->reiFilePath);
        re.user_name = safe_string(info->userName);
        re.address = safe_string(info->exeAddress);
        re.exec_time = safe_string(info->exeTime);
        re.frequency = safe_string(info->exeFrequency);
        re.priority = (info->priority[0] != '\0') ? safe_string(info->priority) : std::string("5");
        re.last_exec_time = safe_string(info->lastExecTime);
        re.status = safe_string(info->exeStatus);
        re.estimate = safe_string(info->estimateExeTime);
        re.notification_addr = safe_string(info->notificationAddr);
        if (const char* ctx_val = getValByKey(&info->condInput, RULE_EXECUTION_CONTEXT_KW);
            ctx_val != nullptr) {
            re.context = ctx_val;
        }

        uint64_t out_id = 0;
        auto err = store->register_rule_execution(re, out_id);
        if (!err.ok()) {
            return err;
        }
        rstrcpy(info->ruleExecId, std::to_string(out_id).c_str(), NAME_LEN);
        return SUCCESS();
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_reg_rule_exec_op");
    }
}

irods::error db_mod_rule_exec_op(irods::plugin_context& ctx,
                                 const char* rule_exec_id,
                                 keyValPair_t* reg_param) {
    if (rule_exec_id == nullptr || *rule_exec_id == '\0' || reg_param == nullptr) {
        return ERROR(CAT_INVALID_ARGUMENT, "Null parameter in db_mod_rule_exec_op");
    }
    try {
        const auto parsed = parse_u64_strict(rule_exec_id);
        if (!parsed) {
            return ERROR(CAT_INVALID_ARGUMENT, "Invalid rule_exec_id");
        }
        std::shared_ptr<CatalogStore> store;
        if (auto err = get_catalog_store(ctx, store); !err.ok()) {
            return err;
        }
        rule_exec re;
        if (auto err = store->get_rule_execution(*parsed, re); !err.ok()) {
            return err;
        }
        for (int i = 0; i < reg_param->len; ++i) {
            const std::string kw = safe_string(reg_param->keyWord[i]);
            const std::string val = safe_string(reg_param->value[i]);
            if (kw == RULE_NAME_KW || kw == "ruleName") re.name = val;
            else if (kw == RULE_REI_FILE_PATH_KW) re.rei_file_path = val;
            else if (kw == RULE_USER_NAME_KW) re.user_name = val;
            else if (kw == RULE_EXE_ADDRESS_KW) re.address = val;
            else if (kw == RULE_EXE_TIME_KW) re.exec_time = val;
            else if (kw == RULE_EXE_FREQUENCY_KW) re.frequency = val;
            else if (kw == RULE_PRIORITY_KW) re.priority = val;
            else if (kw == RULE_LAST_EXE_TIME_KW) re.last_exec_time = val;
            else if (kw == RULE_EXE_STATUS_KW) re.status = val;
            else if (kw == RULE_ESTIMATE_EXE_TIME_KW) re.estimate = val;
            else if (kw == RULE_NOTIFICATION_ADDR_KW) re.notification_addr = val;
            else if (kw == RULE_EXECUTION_CONTEXT_KW) re.context = val;
        }
        uint64_t out_id = re.id;
        return store->register_rule_execution(re, out_id);
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_mod_rule_exec_op");
    }
}

irods::error db_del_rule_exec_op(irods::plugin_context& ctx, const char* rule_exec_id) {
    if (rule_exec_id == nullptr || *rule_exec_id == '\0') {
        return ERROR(CAT_INVALID_ARGUMENT, "Null or empty rule_exec_id");
    }
    try {
        const auto parsed = parse_u64_strict(rule_exec_id);
        if (!parsed) {
            return ERROR(CAT_INVALID_ARGUMENT, "Invalid rule_exec_id: " + safe_string(rule_exec_id));
        }
        std::shared_ptr<CatalogStore> store;
        if (auto err = get_catalog_store(ctx, store); !err.ok()) {
            return err;
        }
        return store->delete_rule_execution(*parsed);
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_del_rule_exec_op");
    }
}

irods::error db_delay_rule_lock_op(irods::plugin_context& ctx,
                                   const char* rule_id,
                                   const char* lock_host,
                                   int lock_host_pid) {
    if (rule_id == nullptr || *rule_id == '\0' || lock_host == nullptr || *lock_host == '\0') {
        return ERROR(CAT_INVALID_ARGUMENT, "Null rule_id or lock_host");
    }
    try {
        const auto parsed = parse_u64_strict(rule_id);
        if (!parsed) {
            return ERROR(CAT_INVALID_ARGUMENT, "Invalid rule_id: " + safe_string(rule_id));
        }
        std::shared_ptr<CatalogStore> store;
        if (auto err = get_catalog_store(ctx, store); !err.ok()) {
            return err;
        }
        return store->lock_rule_execution(*parsed, safe_string(lock_host), lock_host_pid);
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_delay_rule_lock_op");
    }
}

irods::error db_delay_rule_unlock_op(irods::plugin_context& ctx, const char* rule_ids) {
    if (rule_ids == nullptr || *rule_ids == '\0') {
        return ERROR(CAT_INVALID_ARGUMENT, "Null or empty rule_ids");
    }
    try {
        std::shared_ptr<CatalogStore> store;
        if (auto err = get_catalog_store(ctx, store); !err.ok()) {
            return err;
        }

        // Accept either a single numeric ID ("42") or a JSON array (["42", "43"] / [42, 43]).
        if (auto single = parse_u64_strict(rule_ids)) {
            return store->unlock_rule_execution(*single);
        }

        const auto arr = nlohmann::json::parse(rule_ids);
        if (!arr.is_array()) {
            return ERROR(CAT_INVALID_ARGUMENT, "rule_ids must be a rule ID or JSON array");
        }
        for (const auto& item : arr) {
            uint64_t id = 0;
            if (item.is_string()) {
                auto p = parse_u64_strict(item.get_ref<const std::string&>());
                if (!p) return ERROR(CAT_INVALID_ARGUMENT, "Invalid rule ID in array");
                id = *p;
            } else if (item.is_number_unsigned()) {
                id = item.get<uint64_t>();
            } else if (item.is_number_integer() && item.get<int64_t>() > 0) {
                id = static_cast<uint64_t>(item.get<int64_t>());
            } else {
                return ERROR(CAT_INVALID_ARGUMENT, "Invalid rule ID element type");
            }
            if (auto err = store->unlock_rule_execution(id); !err.ok()) {
                return err;
            }
        }
        return SUCCESS();
    } catch (const nlohmann::json::exception& e) {
        return ERROR(CAT_INVALID_ARGUMENT, e.what());
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_delay_rule_unlock_op");
    }
}

irods::error db_get_delay_rule_info_op(irods::plugin_context& ctx,
                                       const char* rule_id,
                                       std::vector<std::string>* out_info) {
    if (rule_id == nullptr || *rule_id == '\0' || out_info == nullptr) {
        return ERROR(SYS_INVALID_INPUT_PARAM, "Null rule_id or out_info");
    }
    try {
        const auto parsed = parse_u64_strict(rule_id);
        if (!parsed) {
            return ERROR(CAT_INVALID_ARGUMENT, "Invalid rule_id: " + safe_string(rule_id));
        }
        std::shared_ptr<CatalogStore> store;
        if (auto err = get_catalog_store(ctx, store); !err.ok()) {
            return err;
        }
        rule_exec re;
        if (auto err = store->get_rule_execution(*parsed, re); !err.ok()) {
            return err;
        }
        out_info->clear();
        out_info->reserve(12);
        out_info->push_back(re.name);
        out_info->push_back(re.rei_file_path);
        out_info->push_back(re.user_name);
        out_info->push_back(re.address);
        out_info->push_back(re.exec_time);
        out_info->push_back(re.frequency);
        out_info->push_back(re.priority);
        out_info->push_back(re.last_exec_time);
        out_info->push_back(re.status);
        out_info->push_back(re.estimate);
        out_info->push_back(re.notification_addr);
        out_info->push_back(re.context);
        return SUCCESS();
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_get_delay_rule_info_op");
    }
}

} // namespace irods::morphekvg_plugin
