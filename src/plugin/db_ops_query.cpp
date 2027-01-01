#include "plugin_internal.hpp"

#include "irods/authenticate.h"
#include "irods/genquery2_dendron_dialect.hpp"
#include "irods/obf.h"
#include "irods/rcMisc.h"
#include "irods/rodsLog.h"

#include <nlohmann/json.hpp>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <strings.h>
#include <vector>

namespace irods::morphekvg_plugin {

using namespace irods::morphekvg_catalog;
namespace gq2 = irods::experimental::genquery2;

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

} // namespace

// ============================================================================
// Canonical Phase 2/3 Dendron AST Execution Op
// ============================================================================

irods::error db_execute_dendron_ast_op(irods::plugin_context& ctx,
                                       const dendron::AstModule* ast,
                                       const gq2::options* opts,
                                       morphe::Buffer* output) {
    if (ast == nullptr) {
        return ERROR(SYS_INTERNAL_NULL_INPUT_ERR, "Null Dendron AST pointer");
    }

    try {
        const auto val = gq2::validate_irods_ast(*ast);
        if (!val.ok()) {
            const std::string msg = !val.diagnostics().empty()
                                        ? val.diagnostics().front().message
                                        : std::string("Invalid Dendron AST");
            return ERROR(SYS_INVALID_INPUT_PARAM, msg);
        }

        const auto kind = gq2::classify_dendron_ast(*ast);
        if (kind == gq2::dendron_statement_kind::unknown) {
            return ERROR(SYS_INVALID_INPUT_PARAM, "Unknown Dendron AST statement kind");
        }

        // Fail-closed security gate: all DML & batch mutations require admin_mode == true.
        if (kind != gq2::dendron_statement_kind::select) {
            if (opts == nullptr || !opts->admin_mode) {
                return ERROR(CAT_INSUFFICIENT_PRIVILEGE_LEVEL,
                             "DML operations require admin_mode");
            }
        }

        std::shared_ptr<CatalogStore> store;
        std::shared_ptr<PluginState> state;
        if (auto err = get_catalog_store(ctx, store, &state); !err.ok()) {
            return err;
        }

        if (kind == gq2::dendron_statement_kind::select) {
            if (output == nullptr) {
                return ERROR(SYS_INTERNAL_NULL_INPUT_ERR,
                             "Null output morphe::Buffer pointer for SELECT");
            }

            gq2::options eff_opts = (opts != nullptr) ? *opts : gq2::options{};
            std::string owned_user_name;
            std::string owned_user_zone;
            if (ctx.comm() != nullptr && ctx.comm()->clientUser.userName[0] != '\0') {
                // Prevent non-admin callers from spoofing opts->user_name / opts->user_zone.
                const bool pin_non_admin = (!is_privileged_ctx(ctx) && !eff_opts.admin_mode);
                if (pin_non_admin || eff_opts.user_name.empty()) {
                    owned_user_name = safe_string(ctx.comm()->clientUser.userName);
                    eff_opts.user_name = owned_user_name;
                }
                if (pin_non_admin) {
                    owned_user_zone = (ctx.comm()->clientUser.rodsZone[0] != '\0')
                                          ? safe_string(ctx.comm()->clientUser.rodsZone)
                                          : store->get_local_zone_name();
                    eff_opts.user_zone = owned_user_zone;
                } else if (eff_opts.user_zone.empty() &&
                           ctx.comm()->clientUser.rodsZone[0] != '\0') {
                    owned_user_zone = safe_string(ctx.comm()->clientUser.rodsZone);
                    eff_opts.user_zone = owned_user_zone;
                }
            }

            std::string active_ticket;
            std::string client_addr;
            std::string session_user;
            {
                std::lock_guard<std::mutex> lock(state->mu);
                active_ticket = !state->session_ticket.empty()
                                    ? state->session_ticket
                                    : std::string(eff_opts.session_ticket);
                client_addr = state->session_client_addr;
                session_user = state->session_client_user;
            }
            if (client_addr.empty() && ctx.comm() != nullptr && ctx.comm()->clientAddr[0] != '\0') {
                client_addr = safe_string(ctx.comm()->clientAddr);
            }
            if (!active_ticket.empty()) {
                const std::string tuser =
                    !eff_opts.user_name.empty() ? std::string(eff_opts.user_name) : session_user;
                auto terr = store->validate_ticket(active_ticket, tuser, client_addr);
                if (!terr.ok()) {
                    return terr;
                }
                // Scoped ticket authorization: pass validated session_ticket into ACL post-filter,
                // NEVER escalate eff_opts.admin_mode!
                eff_opts.session_ticket = active_ticket;
                if (eff_opts.user_name.empty() && !session_user.empty()) {
                    owned_user_name = session_user;
                    eff_opts.user_name = owned_user_name;
                }
            }

            return store->execute_dendron_query(*ast, &eff_opts, *output, {}, client_addr);
        }

        if (kind == gq2::dendron_statement_kind::dml_batch) {
            return store->execute_dendron_dml_batch(*ast);
        }

        // Single DML statement (insert / update / remove)
        morphe::Buffer scratch;
        morphe::Buffer& out_ref = (output != nullptr) ? *output : scratch;
        return store->execute_dendron_dml(*ast, out_ref);
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_execute_dendron_ast_op");
    }
}

// ============================================================================
// GenQuery2 Buffer & JSON String Ops (Lowered Directly to Dendron AST)
// ============================================================================

irods::error db_execute_genquery2_buffer_op(irods::plugin_context& ctx,
                                            const gq2::statement* stmt,
                                            const gq2::options* opts,
                                            morphe::Buffer* output) {
    if (stmt == nullptr || output == nullptr) {
        return ERROR(SYS_INTERNAL_NULL_INPUT_ERR, "Null GenQuery2 statement or output pointer");
    }

    try {
        const auto ast_res = gq2::to_dendron_ast(*stmt);
        if (!ast_res.ok()) {
            const std::string msg =
                !ast_res.diagnostics().empty()
                    ? ast_res.diagnostics().front().message
                    : std::string("Failed to lower GenQuery2 statement to Dendron AST");
            return ERROR(SYS_INVALID_INPUT_PARAM, msg);
        }
        return db_execute_dendron_ast_op(ctx, &ast_res.value(), opts, output);
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_execute_genquery2_buffer_op");
    }
}

irods::error db_execute_genquery2_op(irods::plugin_context& ctx,
                                     const gq2::statement* stmt,
                                     const gq2::options* opts,
                                     char** output) {
    if (stmt == nullptr || output == nullptr) {
        return ERROR(SYS_INTERNAL_NULL_INPUT_ERR, "Null GenQuery2 statement or output pointer");
    }
    *output = nullptr;

    try {
        morphe::Buffer buf;
        auto err = db_execute_genquery2_buffer_op(ctx, stmt, opts, &buf);
        if (!err.ok()) {
            return err;
        }

        std::string json_str;
        err = serialize_flat_rows_to_json(buf.view(), json_str);
        if (!err.ok()) {
            return err;
        }

        char* dup = ::strdup(json_str.c_str());
        if (dup == nullptr) {
            return ERROR(SYS_MALLOC_ERR, "Failed to allocate GenQuery2 JSON output string");
        }
        *output = dup;
        return SUCCESS();
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_execute_genquery2_op");
    }
}

// ============================================================================
// Specific Query Execution
// ============================================================================

irods::error db_specific_query_op(irods::plugin_context& ctx,
                                  specificQueryInp_t* spec_query_inp,
                                  genQueryOut_t* result) {
    if (spec_query_inp == nullptr || result == nullptr) {
        return ERROR(CAT_INVALID_ARGUMENT, "Null specificQueryInp_t or genQueryOut_t");
    }

    try {
        std::shared_ptr<CatalogStore> store;
        if (auto err = get_catalog_store(ctx, store); !err.ok()) {
            return err;
        }

        const std::string sql_str = safe_string(spec_query_inp->sql);
        const bool is_show_coll_acls =
            (sql_str == "ShowCollAcls" ||
             sql_str.find("ShowCollAcls") != std::string::npos ||
             (sql_str.find("R_COLL_MAIN") != std::string::npos &&
              sql_str.find("R_OBJT_ACCESS") != std::string::npos &&
              sql_str.find("access_type") != std::string::npos));

        if (is_show_coll_acls) {
            const std::string coll_name = safe_string(spec_query_inp->args[0]);
            if (coll_name.empty()) {
                return ERROR(CAT_INVALID_ARGUMENT, "Missing collection argument for ShowCollAcls");
            }

            std::vector<AclEntry> acls;
            auto err = store->get_collection_acls(coll_name, acls);
            if (!err.ok()) {
                return err;
            }

            result->rowCnt = static_cast<int>(acls.size());
            result->attriCnt = 4;
            result->continueInx = 0;
            result->totalRowCount = static_cast<int>(acls.size());

            constexpr int kColLen = 2700;
            const size_t alloc_rows = acls.empty() ? 1u : acls.size();
            for (int i = 0; i < 4; ++i) {
                result->sqlResult[i].attriInx = i;
                result->sqlResult[i].len = kColLen;
                result->sqlResult[i].value =
                    static_cast<char*>(std::calloc(alloc_rows, static_cast<size_t>(kColLen)));
                if (result->sqlResult[i].value == nullptr) {
                    for (int j = 0; j < i; ++j) {
                        std::free(result->sqlResult[j].value);
                        result->sqlResult[j].value = nullptr;
                    }
                    return ERROR(SYS_MALLOC_ERR, "Failed to allocate specific query result buffers");
                }
            }

            for (size_t r = 0; r < acls.size(); ++r) {
                const auto& entry = acls[r];
                std::strncpy(&result->sqlResult[0].value[r * kColLen],
                             entry.user_name.c_str(),
                             kColLen - 1);
                std::strncpy(&result->sqlResult[1].value[r * kColLen],
                             entry.zone_name.c_str(),
                             kColLen - 1);
                std::strncpy(&result->sqlResult[2].value[r * kColLen],
                             entry.access_name.c_str(),
                             kColLen - 1);
                std::strncpy(&result->sqlResult[3].value[r * kColLen],
                             entry.user_type.c_str(),
                             kColLen - 1);
            }
            return SUCCESS();
        }

        bool has_query = false;
        auto err = store->has_specific_query(sql_str, has_query);
        if (!err.ok()) {
            return err;
        }
        if (!has_query) {
            return ERROR(CAT_UNKNOWN_SPECIFIC_QUERY, "Unknown specific query: " + sql_str);
        }

        result->rowCnt = 0;
        result->attriCnt = 0;
        result->continueInx = 0;
        result->totalRowCount = 0;
        return ERROR(CAT_NO_ROWS_FOUND, "CAT_NO_ROWS_FOUND");
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_specific_query_op");
    }
}

// ============================================================================
// Authentication & Credential Verification
// ============================================================================

irods::error db_check_auth_op(irods::plugin_context& ctx,
                              const char* /*scheme*/,
                              const char* challenge,
                              const char* response,
                              const char* user_name_in,
                              int* user_priv_level,
                              int* client_priv_level) {
    if (challenge == nullptr || response == nullptr || user_name_in == nullptr ||
        user_priv_level == nullptr || client_priv_level == nullptr) {
        return ERROR(CAT_INVALID_ARGUMENT, "Null parameter in db_check_auth_op");
    }

    *user_priv_level = NO_USER_AUTH;
    *client_priv_level = NO_USER_AUTH;

    try {
        std::shared_ptr<CatalogStore> store;
        std::shared_ptr<PluginState> state;
        if (auto err = get_catalog_store(ctx, store, &state); !err.ok()) {
            return err;
        }

        int hash_type = HASH_TYPE_MD5;
        std::string user_str(user_name_in);
        if (const auto pos_sha = user_str.find(SHA1_FLAG_STRING); pos_sha != std::string::npos) {
            user_str = user_str.substr(0, pos_sha);
            hash_type = HASH_TYPE_SHA1;
        }

        char md5_buf[CHALLENGE_LEN + MAX_PASSWORD_LEN + 2]{};
        ScrubBuffer scrub_md5{md5_buf, sizeof(md5_buf)};
        std::strncpy(md5_buf, challenge, CHALLENGE_LEN);

        char chal_sig[64]{};
        std::snprintf(chal_sig,
                      sizeof(chal_sig),
                      "%2.2x%2.2x%2.2x%2.2x%2.2x%2.2x%2.2x%2.2x%2.2x%2.2x%2.2x%2.2x%2.2x%2.2x%2.2x%2.2x",
                      static_cast<unsigned char>(md5_buf[0]),
                      static_cast<unsigned char>(md5_buf[1]),
                      static_cast<unsigned char>(md5_buf[2]),
                      static_cast<unsigned char>(md5_buf[3]),
                      static_cast<unsigned char>(md5_buf[4]),
                      static_cast<unsigned char>(md5_buf[5]),
                      static_cast<unsigned char>(md5_buf[6]),
                      static_cast<unsigned char>(md5_buf[7]),
                      static_cast<unsigned char>(md5_buf[8]),
                      static_cast<unsigned char>(md5_buf[9]),
                      static_cast<unsigned char>(md5_buf[10]),
                      static_cast<unsigned char>(md5_buf[11]),
                      static_cast<unsigned char>(md5_buf[12]),
                      static_cast<unsigned char>(md5_buf[13]),
                      static_cast<unsigned char>(md5_buf[14]),
                      static_cast<unsigned char>(md5_buf[15]));
        {
            std::lock_guard<std::mutex> lock(state->mu);
            state->prev_chal_sig = chal_sig;
        }

        std::string user_name = user_str;
        std::string zone_name;
        if (const auto pos = user_str.find('#'); pos != std::string::npos) {
            user_name = user_str.substr(0, pos);
            zone_name = user_str.substr(pos + 1);
        } else {
            zone_name = store->get_local_zone_name();
        }

        const bool is_anonymous = (user_name == ANONYMOUS_USER);

        std::string stored_pw;
        ScrubString scrub_stored{stored_pw};
        int priv = 0;
        auto pw_err = store->get_user_password_and_priv(user_name, zone_name, stored_pw, priv);
        if (!pw_err.ok()) {
            return ERROR(CAT_INVALID_AUTHENTICATION, "User not found or password lookup failed");
        }

        if (!is_anonymous) {
            if (::strnlen(response, RESPONSE_LEN) != static_cast<size_t>(RESPONSE_LEN)) {
                return ERROR(CAT_INVALID_AUTHENTICATION, "Authentication failed");
            }

            ::explicit_bzero(md5_buf, sizeof(md5_buf));
            std::strncpy(md5_buf, challenge, CHALLENGE_LEN);
            std::strncpy(md5_buf + CHALLENGE_LEN, stored_pw.c_str(), MAX_PASSWORD_LEN);

            char digest[RESPONSE_LEN + 2]{};
            ScrubBuffer scrub_digest{digest, sizeof(digest)};
            obfMakeOneWayHash(hash_type,
                              reinterpret_cast<unsigned char*>(md5_buf),
                              CHALLENGE_LEN + MAX_PASSWORD_LEN,
                              reinterpret_cast<unsigned char*>(digest));

            for (int i = 0; i < RESPONSE_LEN; ++i) {
                if (digest[i] == '\0') {
                    digest[i]++;
                }
            }

            unsigned char diff = 0;
            for (int i = 0; i < RESPONSE_LEN; ++i) {
                diff |= static_cast<unsigned char>(response[i]) ^
                        static_cast<unsigned char>(digest[i]);
            }
            if (diff != 0) {
                return ERROR(CAT_INVALID_AUTHENTICATION, "Authentication failed");
            }
        }

        int client_priv = priv;
        if (ctx.comm() != nullptr && ctx.comm()->clientUser.userName[0] != '\0') {
            const std::string client_user = safe_string(ctx.comm()->clientUser.userName);
            const std::string client_zone =
                (ctx.comm()->clientUser.rodsZone[0] != '\0')
                    ? safe_string(ctx.comm()->clientUser.rodsZone)
                    : store->get_local_zone_name();
            if (client_user != user_name || client_zone != zone_name) {
                int looked_up_priv = NO_USER_AUTH;
                auto cerr = store->check_auth(client_user, client_zone, looked_up_priv);
                if (!cerr.ok()) {
                    return ERROR(CAT_INVALID_USER,
                                 "Client user lookup failed during proxy authentication");
                }
                client_priv = looked_up_priv;
            }
        }

        *user_priv_level = priv;
        *client_priv_level = client_priv;
        return SUCCESS();
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_check_auth_op");
    }
}

irods::error db_check_auth_credentials_op(irods::plugin_context& ctx,
                                          const char* username,
                                          const char* zone,
                                          const char* password,
                                          int* out_correct) {
    if (username == nullptr || zone == nullptr || password == nullptr || out_correct == nullptr) {
        return ERROR(SYS_INVALID_INPUT_PARAM, "Null parameter in db_check_auth_credentials_op");
    }
    *out_correct = -1;

    try {
        std::shared_ptr<CatalogStore> store;
        std::shared_ptr<PluginState> state;
        if (auto err = get_catalog_store(ctx, store, &state); !err.ok()) {
            return err;
        }

        std::string chal_sig;
        {
            std::lock_guard<std::mutex> lock(state->mu);
            chal_sig = state->prev_chal_sig;
        }

        std::string candidate_pw;
        ScrubString scrub_cand{candidate_pw};
        if (!chal_sig.empty()) {
            char decoded[MAX_PASSWORD_LEN + 32]{};
            ScrubBuffer scrub_dec{decoded, sizeof(decoded)};
            const int ec = decode_obfuscated_password(
                ctx, *state, *store, password, decoded, sizeof(decoded));
            if (ec < 0) {
                return ERROR(ec, "Password decode error");
            }
            candidate_pw = decoded;
        } else {
            candidate_pw = safe_string(password);
        }

        bool correct = false;
        auto err = store->check_auth_credentials(
            safe_string(username), safe_string(zone), candidate_pw, correct);
        *out_correct = correct ? 1 : 0;
        return err;
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_check_auth_credentials_op");
    }
}

irods::error db_check_password_op(irods::plugin_context& ctx,
                                  const char* json_input,
                                  int* out_valid) {
    if (json_input == nullptr || out_valid == nullptr) {
        return ERROR(SYS_INVALID_INPUT_PARAM, "Null parameter in db_check_password_op");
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
        std::string pw = j.at("password").get<std::string>();
        ScrubString scrub_pw{pw};

        bool correct = false;
        auto err = store->check_auth_credentials(uname, zname, pw, correct);
        if (!err.ok()) {
            return err;
        }
        *out_valid = correct ? 1 : 0;
        return SUCCESS();
    } catch (const nlohmann::json::exception& e) {
        return ERROR(CAT_INVALID_ARGUMENT, e.what());
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_check_password_op");
    }
}

// ============================================================================
// Object Access & Resource Hierarchy Lookups
// ============================================================================

irods::error db_check_and_get_object_id_op(irods::plugin_context& ctx,
                                           const char* type,
                                           const char* name,
                                           const char* access) {
    if (type == nullptr || *type == '\0' || name == nullptr || *name == '\0') {
        return ERROR(CAT_INVALID_ARGUMENT, "Type and name are required");
    }

    try {
        std::shared_ptr<CatalogStore> store;
        std::shared_ptr<PluginState> state;
        if (auto err = get_catalog_store(ctx, store, &state); !err.ok()) {
            return err;
        }

        const std::string type_s = safe_string(type);
        const std::string name_s = safe_string(name);
        const std::string req_level =
            (access != nullptr && *access != '\0') ? safe_string(access) : std::string("read_object");

        const snowflake_id_t target_sid = store->resolve_target_entity_sid(type_s, name_s);
        if (target_sid == 0) {
            if (type_s == "-d" || type_s == "-D" || type_s == "data" || type_s == "DataObject") {
                return ERROR(CAT_UNKNOWN_FILE, "Data object not found: " + name_s);
            }
            if (type_s == "-c" || type_s == "-C" || type_s == "coll" || type_s == "Collection") {
                return ERROR(CAT_UNKNOWN_COLLECTION, "Collection not found: " + name_s);
            }
            if (type_s == "-r" || type_s == "-R" || type_s == "resc" || type_s == "Resource") {
                return ERROR(CAT_INVALID_RESOURCE, "Resource not found: " + name_s);
            }
            if (type_s == "-u" || type_s == "-U" || type_s == "user" || type_s == "User") {
                return ERROR(CAT_INVALID_USER, "User not found: " + name_s);
            }
            return ERROR(CAT_INVALID_ARGUMENT, "Unsupported object type: " + type_s);
        }

        if (ctx.comm() == nullptr) {
            return SUCCESS();
        }

        if (type_s == "-r" || type_s == "-R" || type_s == "resc" || type_s == "Resource" ||
            type_s == "-u" || type_s == "-U" || type_s == "user" || type_s == "User") {
            return is_privileged_ctx(ctx)
                       ? SUCCESS()
                       : ERROR(CAT_INSUFFICIENT_PRIVILEGE_LEVEL, "Insufficient privilege");
        }

        const std::string user_name = resolve_user_from_ctx(ctx, *state);
        const std::string user_zone = resolve_zone_from_ctx(ctx, *store);
        const snowflake_id_t user_sid = store->resolve_user(user_name, user_zone);
        if (user_sid == 0) {
            return ERROR(CAT_INVALID_USER, "Invalid user: " + user_name);
        }

        bool allowed = false;
        auto err = store->check_permission(user_sid, target_sid, req_level, allowed, false);
        if (!err.ok()) {
            return err;
        }
        return allowed ? SUCCESS()
                       : ERROR(CAT_NO_ACCESS_PERMISSION, "Access denied for user " + user_name);
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_check_and_get_object_id_op");
    }
}

irods::error db_check_data_object_access_op(irods::plugin_context& ctx,
                                            rodsLong_t data_id,
                                            const char* access_perm) {
    if (data_id <= 0) {
        return ERROR(CAT_INVALID_ARGUMENT, "Invalid data_id");
    }

    try {
        std::shared_ptr<CatalogStore> store;
        std::shared_ptr<PluginState> state;
        if (auto err = get_catalog_store(ctx, store, &state); !err.ok()) {
            return err;
        }

        const std::string perm_str = (access_perm != nullptr && *access_perm != '\0')
                                         ? safe_string(access_perm)
                                         : std::string("read_object");
        const std::string user_name = resolve_user_from_ctx(ctx, *state);
        const std::string user_zone = resolve_zone_from_ctx(ctx, *store);
        const snowflake_id_t dsid =
            store->make_id(EntityType::DataObject, static_cast<uint64_t>(data_id));

        std::string ticket;
        std::string caddr;
        std::string cuser;
        {
            std::lock_guard<std::mutex> lock(state->mu);
            ticket = state->session_ticket;
            caddr = state->session_client_addr;
            cuser = !user_name.empty() ? user_name : state->session_client_user;
        }

        if (!ticket.empty()) {
            const std::string_view ticket_access =
                (perm_str.rfind("read", 0) == 0) ? "read" : "write";
            return store->check_ticket_access(ticket, dsid, ticket_access, cuser, caddr);
        }

        const snowflake_id_t usid = store->resolve_user(user_name, user_zone);
        if (usid == 0) {
            return ERROR(CAT_NO_ACCESS_PERMISSION, "Unknown user");
        }

        bool allowed = false;
        auto err = store->check_permission(usid, dsid, perm_str, allowed, false);
        if (!err.ok()) {
            return err;
        }
        return allowed ? SUCCESS()
                       : ERROR(CAT_NO_ACCESS_PERMISSION,
                               "User does not have permission to access data object");
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_check_data_object_access_op");
    }
}

irods::error db_check_permission_to_modify_data_object_op(irods::plugin_context& ctx,
                                                          rodsLong_t data_id) {
    if (ctx.comm() != nullptr) {
        return db_check_data_object_access_op(ctx, data_id, "modify_metadata");
    }
    if (data_id <= 0) {
        return ERROR(CAT_INVALID_ARGUMENT, "Invalid data_id");
    }

    try {
        std::shared_ptr<CatalogStore> store;
        std::shared_ptr<PluginState> state;
        if (auto err = get_catalog_store(ctx, store, &state); !err.ok()) {
            return err;
        }
        const std::string user_name = resolve_user_from_ctx(ctx, *state);
        const std::string user_zone = resolve_zone_from_ctx(ctx, *store);
        const snowflake_id_t usid = store->resolve_user(user_name, user_zone);
        const snowflake_id_t dsid =
            store->make_id(EntityType::DataObject, static_cast<uint64_t>(data_id));
        if (usid == 0) {
            return ERROR(CAT_NO_ACCESS_PERMISSION, "Unknown user");
        }
        bool allowed = false;
        auto err = store->check_permission_to_modify_data_object(usid, dsid, allowed);
        if (!err.ok()) {
            return err;
        }
        return allowed ? SUCCESS()
                       : ERROR(CAT_NO_ACCESS_PERMISSION,
                               "User does not have permission to modify data object");
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR,
                     "Unknown error in db_check_permission_to_modify_data_object_op");
    }
}

irods::error db_get_hierarchy_for_resc_op(irods::plugin_context& ctx,
                                          const std::string* resc_name,
                                          const std::string* /*zone_name*/,
                                          std::string* out_hierarchy) {
    if (resc_name == nullptr || out_hierarchy == nullptr) {
        return ERROR(SYS_INVALID_INPUT_PARAM, "Null parameter in db_get_hierarchy_for_resc_op");
    }

    try {
        std::shared_ptr<CatalogStore> store;
        if (auto err = get_catalog_store(ctx, store); !err.ok()) {
            return err;
        }
        return store->get_hierarchy_for_resource(*resc_name, *out_hierarchy);
    } catch (const irods::exception& e) {
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error in db_get_hierarchy_for_resc_op");
    }
}

} // namespace irods::morphekvg_plugin
