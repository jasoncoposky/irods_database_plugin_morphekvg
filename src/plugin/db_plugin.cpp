#include "plugin_internal.hpp"

#include "irods/authenticate.h"
#include "irods/irods_configuration_keywords.hpp"
#include "irods/irods_rs_comm_query.hpp"
#include "irods/irods_server_properties.hpp"
#include "irods/obf.h"
#include "irods/rcMisc.h"
#include "irods/rodsLog.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <functional>
#include <limits>
#include <mutex>
#include <pthread.h>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <strings.h>
#include <unistd.h>
#include <vector>

namespace irods::morphekvg_plugin {

namespace {

using namespace morphe::literals;

std::atomic<uint64_t> g_fork_generation{0};
std::once_flag g_atfork_once;

void atfork_child() {
    // Strictly async-signal-safe: single atomic increment, zero locks, zero heap allocations.
    g_fork_generation.fetch_add(1, std::memory_order_release);
}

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

std::string trim_ws(std::string_view sv) {
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front()))) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back()))) {
        sv.remove_suffix(1);
    }
    return std::string(sv);
}

void add_federated_zone_unique(std::vector<irods::morphekvg_catalog::FederatedZone>& zones,
                               irods::morphekvg_catalog::FederatedZone&& fz) {
    for (const auto& existing : zones) {
        if (existing.cluster_id == fz.cluster_id && existing.endpoint == fz.endpoint) {
            return;
        }
    }
    zones.push_back(std::move(fz));
}

bool parse_endpoints_spec(std::string_view spec,
                          irods::morphekvg_catalog::CatalogConfig& cfg,
                          bool cluster_id_explicitly_set) {
    std::vector<std::string> primary_eps;
    std::vector<irods::morphekvg_catalog::FederatedZone> fed_zones;

    size_t pos = 0;
    while (pos <= spec.size()) {
        const size_t comma = spec.find(',', pos);
        const std::string_view raw_tok =
            (comma == std::string_view::npos) ? spec.substr(pos) : spec.substr(pos, comma - pos);
        const std::string tok = trim_ws(raw_tok);
        if (!tok.empty()) {
            const size_t eq = tok.find('=');
            const size_t scheme = tok.find("://");
            if (eq != std::string::npos && (scheme == std::string::npos || eq < scheme)) {
                const std::string cid_str = trim_ws(std::string_view(tok).substr(0, eq));
                const std::string ep = trim_ws(std::string_view(tok).substr(eq + 1));
                uint32_t cid = 0;
                const auto [ptr, ec] =
                    std::from_chars(cid_str.data(), cid_str.data() + cid_str.size(), cid);
                if (ec == std::errc{} && ptr == cid_str.data() + cid_str.size() &&
                    cid >= 1 && cid <= 65535 && !ep.empty()) {
                    if (!cluster_id_explicitly_set && primary_eps.empty()) {
                        cfg.local_cluster_id = static_cast<uint16_t>(cid);
                        primary_eps.push_back(ep);
                    } else if (cid == cfg.local_cluster_id) {
                        primary_eps.push_back(ep);
                    } else {
                        add_federated_zone_unique(
                            fed_zones,
                            irods::morphekvg_catalog::FederatedZone{
                                "cluster_" + std::to_string(cid),
                                static_cast<uint16_t>(cid),
                                ep,
                            });
                    }
                }
                // Malformed or out-of-range prefix=ep entries are intentionally ignored.
            } else {
                primary_eps.push_back(tok);
            }
        }
        if (comma == std::string_view::npos) {
            break;
        }
        pos = comma + 1;
    }

    bool applied_primary = false;
    if (!primary_eps.empty()) {
        cfg.endpoints = std::move(primary_eps);
        applied_primary = true;
    }
    for (auto& fz : fed_zones) {
        add_federated_zone_unique(cfg.federated_zones, std::move(fz));
    }
    return applied_primary;
}

void parse_context_string(std::string_view ctx_str,
                          irods::morphekvg_catalog::CatalogConfig& cfg,
                          bool& ctx_set_endpoints,
                          bool& ctx_set_zone,
                          bool& ctx_set_cluster,
                          bool& ctx_set_timeout) {
    const std::string trimmed = trim_ws(ctx_str);
    if (trimmed.empty()) {
        return;
    }
    if (trimmed.rfind("tcp://", 0) == 0 || trimmed.rfind("ipc://", 0) == 0) {
        if (parse_endpoints_spec(trimmed, cfg, ctx_set_cluster)) {
            ctx_set_endpoints = true;
        }
        return;
    }
    // Defer endpoints parsing until after cluster_id is parsed so key ordering doesn't matter.
    std::string deferred_endpoints;
    size_t pos = 0;
    while (pos <= trimmed.size()) {
        const size_t sep = trimmed.find(';', pos);
        const std::string_view part =
            (sep == std::string::npos) ? std::string_view(trimmed).substr(pos)
                                       : std::string_view(trimmed).substr(pos, sep - pos);
        const size_t eq = part.find('=');
        if (eq != std::string_view::npos) {
            const std::string key = trim_ws(part.substr(0, eq));
            const std::string val = trim_ws(part.substr(eq + 1));
            if ((key == "endpoint" || key == "endpoints") && !val.empty()) {
                deferred_endpoints = val;
            } else if (key == "zone" && !val.empty()) {
                cfg.local_zone_name = val;
                ctx_set_zone = true;
            } else if (key == "cluster_id" && !val.empty()) {
                uint32_t cid = 0;
                const auto [p, ec] = std::from_chars(val.data(), val.data() + val.size(), cid);
                if (ec == std::errc{} && p == val.data() + val.size() && cid >= 1 && cid <= 65535) {
                    cfg.local_cluster_id = static_cast<uint16_t>(cid);
                    ctx_set_cluster = true;
                }
            } else if (key == "timeout_ms" && !val.empty()) {
                int ms = 0;
                const auto [p, ec] = std::from_chars(val.data(), val.data() + val.size(), ms);
                if (ec == std::errc{} && p == val.data() + val.size() && ms > 0) {
                    cfg.rpc_timeout_ms = ms;
                    ctx_set_timeout = true;
                }
            }
        }
        if (sep == std::string::npos) {
            break;
        }
        pos = sep + 1;
    }
    if (!deferred_endpoints.empty()) {
        if (parse_endpoints_spec(deferred_endpoints, cfg, ctx_set_cluster)) {
            ctx_set_endpoints = true;
        }
    }
}

void apply_server_config_fallback(irods::morphekvg_catalog::CatalogConfig& cfg,
                                  bool skip_endpoints,
                                  bool skip_zone,
                                  bool skip_cluster,
                                  bool skip_timeout) {
    try {
        const auto prop_map = irods::server_properties::instance().map();
        const auto& j = prop_map.get_json();
        if (!j.is_object()) {
            return;
        }
        if (!skip_zone && j.contains("zone_name") && j.at("zone_name").is_string() &&
            !j.at("zone_name").get_ref<const std::string&>().empty()) {
            cfg.local_zone_name = j.at("zone_name").get<std::string>();
        }
        if (j.contains("zone_user") && j.at("zone_user").is_string() &&
            !j.at("zone_user").get_ref<const std::string&>().empty()) {
            cfg.admin_user = j.at("zone_user").get<std::string>();
        }
        if (j.contains("default_resource_name") && j.at("default_resource_name").is_string() &&
            !j.at("default_resource_name").get_ref<const std::string&>().empty()) {
            cfg.default_resource = j.at("default_resource_name").get<std::string>();
        }
        if (j.contains("default_resource_directory") &&
            j.at("default_resource_directory").is_string()) {
            cfg.default_resource_vault = j.at("default_resource_directory").get<std::string>();
        }

        if (!j.contains("plugin_configuration") || !j.at("plugin_configuration").is_object()) {
            return;
        }
        const auto& pc = j.at("plugin_configuration");
        if (!pc.contains("database") || !pc.at("database").is_object()) {
            return;
        }
        const auto& db_cfg = pc.at("database");

        auto extract_spec = [](const nlohmann::json& obj) -> const nlohmann::json* {
            if (obj.contains("plugin_specific_configuration") &&
                obj.at("plugin_specific_configuration").is_object()) {
                return &obj.at("plugin_specific_configuration");
            }
            return &obj;
        };

        const nlohmann::json* spec = nullptr;
        if (db_cfg.contains("morphekvg") && db_cfg.at("morphekvg").is_object()) {
            spec = extract_spec(db_cfg.at("morphekvg"));
        } else if (db_cfg.contains("l3kvg") && db_cfg.at("l3kvg").is_object()) {
            spec = extract_spec(db_cfg.at("l3kvg"));
        } else if (db_cfg.contains("plugin_specific_configuration") &&
                   db_cfg.at("plugin_specific_configuration").is_object()) {
            spec = &db_cfg.at("plugin_specific_configuration");
        }

        if (spec == nullptr) {
            return;
        }

        bool cluster_explicit = skip_cluster;
        if (!skip_cluster && spec->contains("cluster_id") &&
            spec->at("cluster_id").is_number_integer()) {
            const int64_t cid = spec->at("cluster_id").get<int64_t>();
            if (cid >= 1 && cid <= 65535) {
                cfg.local_cluster_id = static_cast<uint16_t>(cid);
                cluster_explicit = true;
            }
        }
        if (!skip_timeout && spec->contains("rpc_timeout_ms") &&
            spec->at("rpc_timeout_ms").is_number_integer()) {
            const int64_t ms = spec->at("rpc_timeout_ms").get<int64_t>();
            if (ms > 0 && ms <= std::numeric_limits<int>::max()) {
                cfg.rpc_timeout_ms = static_cast<int>(ms);
            }
        }
        if (!skip_endpoints) {
            if (spec->contains("endpoints") && spec->at("endpoints").is_array()) {
                std::vector<std::string> eps;
                for (const auto& item : spec->at("endpoints")) {
                    if (item.is_string()) {
                        const std::string ep = trim_ws(item.get_ref<const std::string&>());
                        if (!ep.empty()) {
                            eps.push_back(ep);
                        }
                    }
                }
                if (!eps.empty()) {
                    cfg.endpoints = std::move(eps);
                }
            } else if (spec->contains("endpoints") && spec->at("endpoints").is_string()) {
                parse_endpoints_spec(
                    spec->at("endpoints").get_ref<const std::string&>(), cfg, cluster_explicit);
            } else if (spec->contains("endpoint") && spec->at("endpoint").is_string()) {
                parse_endpoints_spec(
                    spec->at("endpoint").get_ref<const std::string&>(), cfg, cluster_explicit);
            } else if (spec->contains("zmq_endpoint") && spec->at("zmq_endpoint").is_string()) {
                parse_endpoints_spec(
                    spec->at("zmq_endpoint").get_ref<const std::string&>(), cfg, cluster_explicit);
            }
        }
        if (spec->contains("federation") && spec->at("federation").is_array()) {
            for (const auto& f : spec->at("federation")) {
                if (!f.is_object()) continue;
                if (!f.contains("endpoint") || !f.at("endpoint").is_string()) continue;
                const std::string ep = trim_ws(f.at("endpoint").get_ref<const std::string&>());
                if (ep.empty()) continue;
                if (!f.contains("id") || !f.at("id").is_number_integer()) continue;
                const int64_t cid = f.at("id").get<int64_t>();
                if (cid < 1 || cid > 65535) continue;

                std::string fname = "cluster_" + std::to_string(cid);
                if (f.contains("name") && f.at("name").is_string() &&
                    !f.at("name").get_ref<const std::string&>().empty()) {
                    fname = f.at("name").get<std::string>();
                }
                add_federated_zone_unique(
                    cfg.federated_zones,
                    irods::morphekvg_catalog::FederatedZone{
                        std::move(fname),
                        static_cast<uint16_t>(cid),
                        ep,
                    });
            }
        }
    } catch (...) {
        // Standalone test environments may not initialize server_properties; ignore safely.
    }
}

} // namespace

// ============================================================================
// Fork-Safety & Config Loader
// ============================================================================

void ensure_atfork_registered() {
    std::call_once(g_atfork_once, []() {
        (void)::pthread_atfork(nullptr, nullptr, atfork_child);
    });
}

irods::morphekvg_catalog::CatalogConfig load_catalog_config(const std::string& context_str) {
    irods::morphekvg_catalog::CatalogConfig cfg;
    cfg.endpoints = {"tcp://127.0.0.1:5555"};
    cfg.local_cluster_id = 1;
    cfg.local_zone_name = "tempZone";
    cfg.admin_user = "rods";
    cfg.default_resource = "demoResc";
    cfg.rpc_timeout_ms = 30000;

    bool set_endpoints = false;
    bool set_zone = false;
    bool set_cluster = false;
    bool set_timeout = false;

    // 1. Context string overrides (precedence: env > context_str > server_config.json > default)
    parse_context_string(context_str, cfg, set_endpoints, set_zone, set_cluster, set_timeout);

    // 2. Environment variable overrides (highest precedence)
    if (const char* cid_env = std::getenv("IRODS_MORPHEKVG_CLUSTER_ID");
        cid_env != nullptr && *cid_env != '\0') {
        uint32_t cid = 0;
        const std::string_view sv(cid_env);
        const auto [p, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), cid);
        if (ec == std::errc{} && p == sv.data() + sv.size() && cid >= 1 && cid <= 65535) {
            cfg.local_cluster_id = static_cast<uint16_t>(cid);
            set_cluster = true;
        }
    }

    if (const char* zone_env = std::getenv("IRODS_MORPHEKVG_ZONE");
        zone_env != nullptr && *zone_env != '\0') {
        cfg.local_zone_name = zone_env;
        set_zone = true;
    }

    if (const char* timeout_env = std::getenv("IRODS_MORPHEKVG_TIMEOUT_MS");
        timeout_env != nullptr && *timeout_env != '\0') {
        int ms = 0;
        const std::string_view sv(timeout_env);
        const auto [p, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), ms);
        if (ec == std::errc{} && p == sv.data() + sv.size() && ms > 0) {
            cfg.rpc_timeout_ms = ms;
            set_timeout = true;
        }
    }

    if (const char* eps_env = std::getenv("IRODS_MORPHEKVG_ENDPOINTS");
        eps_env != nullptr && *eps_env != '\0') {
        if (parse_endpoints_spec(eps_env, cfg, set_cluster)) {
            set_endpoints = true;
        }
    }

    // 3. Fallback to server_config.json only for fields not specified by env or context_str
    apply_server_config_fallback(cfg, set_endpoints, set_zone, set_cluster, set_timeout);

    return cfg;
}

irods::error ensure_connected(
    PluginState& state,
    std::shared_ptr<irods::morphekvg_catalog::CatalogStore>* out_store) {
    const pid_t cur_pid = ::getpid();
    const uint64_t cur_gen = g_fork_generation.load(std::memory_order_acquire);

    std::shared_ptr<irods::morphekvg_catalog::CatalogStore> candidate;
    {
        std::lock_guard<std::mutex> lock(state.mu);
        const bool forked = (state.last_pid != 0 && state.last_pid != cur_pid) ||
                            (state.seen_fork_gen != cur_gen);
        if (forked) {
            if (state.store) {
                state.store->reset_after_fork();
            }
            state.connected = false;
            state.last_pid = cur_pid;
            state.seen_fork_gen = cur_gen;
            state.session_ticket.clear();
            state.session_client_addr.clear();
            state.session_client_user.clear();
            state.session_client_zone.clear();
            state.prev_chal_sig.clear();
        } else if (state.last_pid == 0) {
            state.last_pid = cur_pid;
            state.seen_fork_gen = cur_gen;
        }

        if (state.store && state.connected) {
            if (out_store != nullptr) {
                *out_store = state.store;
            }
            return SUCCESS();
        }

        if (!state.store) {
            state.config = load_catalog_config(state.context_string);
            state.store = std::make_shared<irods::morphekvg_catalog::CatalogStore>(state.config);
        }
        candidate = state.store;
    }

    // Perform network RPC connect() outside state.mu to avoid blocking concurrent threads.
    try {
        auto err = candidate->connect();
        if (!err.ok()) {
            std::lock_guard<std::mutex> lock(state.mu);
            if (state.store == candidate) {
                state.connected = false;
            }
            return ERROR(SYS_LIBRARY_ERROR,
                         "Failed to connect MorpheKVG CatalogStore: " + err.result());
        }
        {
            std::lock_guard<std::mutex> lock(state.mu);
            if (state.store == candidate) {
                state.connected = true;
                state.last_pid = cur_pid;
                state.seen_fork_gen = cur_gen;
            }
        }
        if (out_store != nullptr) {
            *out_store = std::move(candidate);
        }
        return SUCCESS();
    } catch (const irods::exception& e) {
        std::lock_guard<std::mutex> lock(state.mu);
        if (state.store == candidate) {
            state.connected = false;
        }
        return ERROR(e.code(), e.what());
    } catch (const std::exception& e) {
        std::lock_guard<std::mutex> lock(state.mu);
        if (state.store == candidate) {
            state.connected = false;
        }
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    } catch (...) {
        std::lock_guard<std::mutex> lock(state.mu);
        if (state.store == candidate) {
            state.connected = false;
        }
        return ERROR(SYS_LIBRARY_ERROR, "Unknown error connecting MorpheKVG CatalogStore");
    }
}

irods::error get_plugin_state(irods::plugin_context& ctx,
                              std::shared_ptr<PluginState>& out_state) {
    auto err = ctx.prop_map().get<std::shared_ptr<PluginState>>(kPluginStateProp, out_state);
    if (!err.ok() || !out_state) {
        return ERROR(SYS_LIBRARY_ERROR, "MorpheKVG plugin state not initialized");
    }
    return SUCCESS();
}

irods::error get_catalog_store(irods::plugin_context& ctx,
                               std::shared_ptr<irods::morphekvg_catalog::CatalogStore>& out_store,
                               std::shared_ptr<PluginState>* out_state) {
    out_store.reset();
    std::shared_ptr<PluginState> state;
    auto err = get_plugin_state(ctx, state);
    if (!err.ok()) {
        return err;
    }
    err = ensure_connected(*state, &out_store);
    if (!err.ok()) {
        return err;
    }
    if (!out_store) {
        return ERROR(SYS_LIBRARY_ERROR, "MorpheKVG CatalogStore unavailable");
    }
    if (out_state != nullptr) {
        *out_state = std::move(state);
    }
    return SUCCESS();
}

// ============================================================================
// Shared Utilities
// ============================================================================

std::string safe_string(const char* s) {
    if (s == nullptr) {
        return {};
    }
    return std::string(s);
}

std::string normalize_timestamp(std::string_view ts) {
    if (ts.empty() || ts == "set time to now" || ts == "now") {
        char buf[32]{};
        std::snprintf(buf, sizeof(buf), "%011lld", static_cast<long long>(std::time(nullptr)));
        return std::string(buf);
    }
    long long val = 0;
    const auto [ptr, ec] = std::from_chars(ts.data(), ts.data() + ts.size(), val);
    if (ec == std::errc{} && ptr == ts.data() + ts.size() && val >= 0) {
        char buf[32]{};
        std::snprintf(buf, sizeof(buf), "%011lld", val);
        return std::string(buf);
    }
    return std::string(ts);
}

std::string escape_json_string(std::string_view sv) {
    std::string out;
    out.reserve(sv.size() + 2);
    out.push_back('"');
    for (unsigned char c : sv) {
        switch (c) {
            case '"':  out.append("\\\""); break;
            case '\\': out.append("\\\\"); break;
            case '\b': out.append("\\b"); break;
            case '\f': out.append("\\f"); break;
            case '\n': out.append("\\n"); break;
            case '\r': out.append("\\r"); break;
            case '\t': out.append("\\t"); break;
            default:
                if (c < 0x20) {
                    char hex[8]{};
                    std::snprintf(hex, sizeof(hex), "\\u%04x", static_cast<unsigned int>(c));
                    out.append(hex);
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    out.push_back('"');
    return out;
}

irods::error serialize_flat_rows_to_json(morphe::BufferView bv, std::string& out_json) {
    out_json.clear();
    if (bv.size() < morphe::config::node_size) {
        out_json = "[]";
        return SUCCESS();
    }

    morphe::PackedNodeLayout root{};
    std::memcpy(&root, bv.data(), sizeof(root));
    const morphe::NodeView root_nv(&root);

    std::optional<size_t> rows_arr_ofs;
    if (root_nv.type() == morphe::Type::Object) {
        rows_arr_ofs = bv.try_get_arr(0, "rows"_hk);
    } else if (root_nv.type() == morphe::Type::Array) {
        rows_arr_ofs = 0;
    } else {
        return ERROR(SYS_LIBRARY_ERROR, "Unexpected root node type in query result buffer");
    }

    if (!rows_arr_ofs) {
        out_json = "[]";
        return SUCCESS();
    }

    const uint32_t nrows = bv.arr_size(*rows_arr_ofs);
    const size_t max_possible_rows = bv.size() / morphe::config::node_size;
    if (nrows > max_possible_rows) {
        return ERROR(SYS_LIBRARY_ERROR, "Malformed query buffer: row count exceeds buffer bounds");
    }

    out_json.reserve(static_cast<size_t>(nrows) * 32 + 2);
    out_json.push_back('[');

    for (uint32_t r = 0; r < nrows; ++r) {
        if (r > 0) {
            out_json.push_back(',');
        }
        const auto row_ofs = bv.arr_try_get_arr(*rows_arr_ofs, r);
        if (!row_ofs) {
            out_json.append("[]");
            continue;
        }
        const uint32_t ncols = bv.arr_size(*row_ofs);
        if (ncols > bv.size()) {
            return ERROR(SYS_LIBRARY_ERROR, "Malformed query buffer: column count exceeds buffer bounds");
        }
        out_json.push_back('[');
        for (uint32_t c = 0; c < ncols; ++c) {
            if (c > 0) {
                out_json.push_back(',');
            }
            const morphe::Type cell_type = bv.arr_get_type(*row_ofs, c);
            switch (cell_type) {
                case morphe::Type::String: {
                    auto sv = bv.arr_try_get_str(*row_ofs, c);
                    out_json.append(escape_json_string(sv ? *sv : std::string_view{}));
                    break;
                }
                case morphe::Type::Int64: {
                    auto iv = bv.arr_try_get_i64(*row_ofs, c);
                    out_json.append(escape_json_string(std::to_string(iv.value_or(0))));
                    break;
                }
                case morphe::Type::Float64: {
                    const double dv = bv.arr_try_get_f64(*row_ofs, c).value_or(0.0);
                    char nbuf[64]{};
                    const auto [p, ec] = std::to_chars(nbuf, nbuf + sizeof(nbuf), dv);
                    if (ec == std::errc{}) {
                        out_json.append(escape_json_string(
                            std::string_view(nbuf, static_cast<size_t>(p - nbuf))));
                    } else {
                        out_json.append(escape_json_string(std::to_string(dv)));
                    }
                    break;
                }
                case morphe::Type::Bool: {
                    const bool b = bv.arr_try_get_bool(*row_ofs, c).value_or(false);
                    out_json.append(b ? "\"true\"" : "\"false\"");
                    break;
                }
                default:
                    out_json.append("\"\"");
                    break;
            }
        }
        out_json.push_back(']');
    }

    out_json.push_back(']');
    return SUCCESS();
}

std::string resolve_zone_from_ctx(irods::plugin_context& ctx,
                                  const irods::morphekvg_catalog::CatalogStore& store) {
    if (ctx.comm() != nullptr && ctx.comm()->clientUser.rodsZone[0] != '\0') {
        return safe_string(ctx.comm()->clientUser.rodsZone);
    }
    return store.get_local_zone_name();
}

std::string resolve_user_from_ctx(irods::plugin_context& ctx, const PluginState& state) {
    if (ctx.comm() != nullptr) {
        return safe_string(ctx.comm()->clientUser.userName);
    }
    return state.config.admin_user.empty() ? std::string("rods") : state.config.admin_user;
}

bool is_privileged_ctx(irods::plugin_context& ctx) noexcept {
    if (ctx.comm() == nullptr) {
        return true;
    }
    return irods::is_privileged_client(*ctx.comm()) && irods::is_privileged_proxy(*ctx.comm());
}

int decode_obfuscated_password(irods::plugin_context& ctx,
                               PluginState& state,
                               irods::morphekvg_catalog::CatalogStore& store,
                               const char* encoded,
                               char* out_buf,
                               std::size_t out_cap) {
    if (encoded == nullptr || out_buf == nullptr || out_cap == 0) {
        return CAT_INVALID_ARGUMENT;
    }
    // Bound encoded length BEFORE obfDecodeByKeyV2 to guarantee zero stack overflow.
    if (::strnlen(encoded, MAX_PASSWORD_LEN + 1) >= static_cast<size_t>(MAX_PASSWORD_LEN)) {
        return CAT_PASSWORD_ENCODING_ERROR;
    }

    const std::string caller_user = resolve_user_from_ctx(ctx, state);
    if (caller_user.empty()) {
        return CAT_INVALID_AUTHENTICATION;
    }
    const std::string caller_zone = resolve_zone_from_ctx(ctx, store);

    std::string stored_caller_pw;
    ScrubString scrub_stored{stored_caller_pw};
    int priv = 0;
    auto err = store.get_user_password_and_priv(caller_user, caller_zone, stored_caller_pw, priv);
    if (!err.ok()) {
        return CAT_INVALID_AUTHENTICATION;
    }

    char password[MAX_PASSWORD_LEN + 2]{};
    char decoded[MAX_PASSWORD_LEN + 32]{};
    ScrubBuffer scrub_pw{password, sizeof(password)};
    ScrubBuffer scrub_dec{decoded, sizeof(decoded)};
    std::strncpy(password, stored_caller_pw.c_str(), MAX_PASSWORD_LEN);

    std::string chal_sig;
    {
        std::lock_guard<std::mutex> lock(state.mu);
        chal_sig = state.prev_chal_sig;
    }

    obfDecodeByKeyV2(const_cast<char*>(encoded),
                     password,
                     const_cast<char*>(chal_sig.c_str()),
                     decoded);

    const size_t len1 = ::strnlen(decoded, sizeof(decoded));
    if (len1 >= sizeof(decoded)) {
        return CAT_PASSWORD_ENCODING_ERROR;
    }
    static constexpr char kRandPad[] = "1gCBizHWbwIYyWLo";
    if (char* pad = std::strstr(decoded, kRandPad); pad != nullptr) {
        *pad = '\0';
    }
    const size_t len2 = std::strlen(decoded);
    if (len2 > static_cast<size_t>(MAX_PASSWORD_LEN - 5) && len2 == len1) {
        return CAT_PASSWORD_ENCODING_ERROR;
    }

    std::strncpy(out_buf, decoded, out_cap - 1);
    out_buf[out_cap - 1] = '\0';
    return 0;
}

// ============================================================================
// Database Plugin Class
// ============================================================================

class morphekvg_database_plugin : public irods::database {
public:
    morphekvg_database_plugin(const std::string& inst_name, const std::string& ctx_str)
        : irods::database(inst_name, ctx_str) {
        ensure_atfork_registered();
        state_ = std::make_shared<PluginState>();
        state_->instance_name = inst_name;
        state_->context_string = ctx_str;
        state_->config = load_catalog_config(ctx_str);
        state_->last_pid = ::getpid();
        state_->seen_fork_gen = g_fork_generation.load(std::memory_order_acquire);

        (void)properties_.set<std::shared_ptr<PluginState>>(kPluginStateProp, state_);
        set_start_operation(db_maintenance_start_op);
        set_stop_operation(db_maintenance_stop_op);

        register_all_operations();
    }

    morphekvg_database_plugin(const morphekvg_database_plugin&) = delete;
    morphekvg_database_plugin& operator=(const morphekvg_database_plugin&) = delete;
    morphekvg_database_plugin(morphekvg_database_plugin&&) = delete;
    morphekvg_database_plugin& operator=(morphekvg_database_plugin&&) = delete;

    ~morphekvg_database_plugin() override {
        if (state_) {
            std::shared_ptr<irods::morphekvg_catalog::CatalogStore> old_store;
            {
                std::lock_guard<std::mutex> lock(state_->mu);
                old_store = std::move(state_->store);
                state_->connected = false;
            }
            if (old_store) {
                old_store->disconnect();
            }
        }
    }

private:
    void register_all_operations() {
        using namespace irods;

        // --------------------------------------------------------------------
        // Canonical Phase 2/3 Dendron AST & GenQuery2 & Atomic DML Ops
        // --------------------------------------------------------------------
        add_operation<const dendron::AstModule*,
                      const irods::experimental::genquery2::options*,
                      morphe::Buffer*>(
            DATABASE_OP_EXECUTE_DENDRON_AST,
            std::function<error(plugin_context&,
                                const dendron::AstModule*,
                                const irods::experimental::genquery2::options*,
                                morphe::Buffer*)>(db_execute_dendron_ast_op));

        add_operation<const irods::experimental::genquery2::statement*,
                      const irods::experimental::genquery2::options*,
                      morphe::Buffer*>(
            DATABASE_OP_EXECUTE_GENQUERY2_BUFFER,
            std::function<error(plugin_context&,
                                const irods::experimental::genquery2::statement*,
                                const irods::experimental::genquery2::options*,
                                morphe::Buffer*)>(db_execute_genquery2_buffer_op));

        add_operation<const irods::experimental::genquery2::statement*,
                      const irods::experimental::genquery2::options*,
                      char**>(
            DATABASE_OP_EXECUTE_GENQUERY2,
            std::function<error(plugin_context&,
                                const irods::experimental::genquery2::statement*,
                                const irods::experimental::genquery2::options*,
                                char**)>(db_execute_genquery2_op));

        // Contract note: In iRODS 6, `chl_atomic_apply_operations` lowers DML batches to a
        // Dendron AST and routes through `DATABASE_OP_EXECUTE_DENDRON_AST` (with admin_mode).
        // `DATABASE_OP_ATOMIC_APPLY` is retained for direct `const std::vector<dml::operation_type>*`
        // callers/tests and enforces `is_privileged_ctx(ctx)` whenever a client RsComm is present.
        add_operation<const std::vector<irods::experimental::dml::operation_type>*>(
            DATABASE_OP_ATOMIC_APPLY,
            std::function<error(plugin_context&,
                                const std::vector<irods::experimental::dml::operation_type>*)>(
                db_atomic_apply_op));

        // --------------------------------------------------------------------
        // Lifecycle, Transactions, Grid Config, Tokens, Quotas, Zones
        // --------------------------------------------------------------------
        add_operation(DATABASE_OP_START, std::function<error(plugin_context&)>(db_start_op));
        add_operation(DATABASE_OP_STOP, std::function<error(plugin_context&)>(db_stop_op));
        add_operation<const char*>(
            DATABASE_OP_DEBUG,
            std::function<error(plugin_context&, const char*)>(db_debug_op));
        add_operation(DATABASE_OP_OPEN, std::function<error(plugin_context&)>(db_open_op));
        add_operation(DATABASE_OP_CLOSE, std::function<error(plugin_context&)>(db_close_op));
        add_operation(DATABASE_OP_COMMIT, std::function<error(plugin_context&)>(db_commit_op));
        add_operation(DATABASE_OP_ROLLBACK, std::function<error(plugin_context&)>(db_rollback_op));
        add_operation<std::string*>(
            DATABASE_OP_GET_LOCAL_ZONE,
            std::function<error(plugin_context&, std::string*)>(db_get_local_zone_op));
        add_operation<int*>(
            DATABASE_OP_GET_CATALOG_VERSION,
            std::function<error(plugin_context&, int*)>(db_get_catalog_version_op));
        add_operation(DATABASE_OP_INITIALIZE_CATALOG,
                      std::function<error(plugin_context&)>(db_initialize_catalog_op));

        add_operation<const char*, const char*, const char*>(
            DATABASE_OP_SET_GRID_CONFIGURATION_VALUE,
            std::function<error(plugin_context&, const char*, const char*, const char*)>(
                db_set_grid_configuration_value_op));
        add_operation<const char*, const char*, char*, std::size_t>(
            DATABASE_OP_GET_GRID_CONFIGURATION_VALUE,
            std::function<error(plugin_context&, const char*, const char*, char*, std::size_t)>(
                db_get_grid_configuration_value_op));

        add_operation<const char*, const char*, const char*, const char*, const char*,
                      const char*, const char*, const char*, const char*>(
            DATABASE_OP_REG_SERVER_LOAD,
            std::function<error(plugin_context&, const char*, const char*, const char*,
                                const char*, const char*, const char*, const char*,
                                const char*, const char*)>(db_reg_server_load_op));
        add_operation<const char*>(
            DATABASE_OP_PURGE_SERVER_LOAD,
            std::function<error(plugin_context&, const char*)>(db_purge_server_load_op));
        add_operation<const char*, const char*>(
            DATABASE_OP_REG_SERVER_LOAD_DIGEST,
            std::function<error(plugin_context&, const char*, const char*)>(
                db_reg_server_load_digest_op));
        add_operation<const char*>(
            DATABASE_OP_PURGE_SERVER_LOAD_DIGEST,
            std::function<error(plugin_context&, const char*)>(db_purge_server_load_digest_op));

        add_operation<const char*, const char*, const char*, const char*, const char*, const char*>(
            DATABASE_OP_REG_TOKEN,
            std::function<error(plugin_context&, const char*, const char*, const char*,
                                const char*, const char*, const char*)>(db_reg_token_op));
        add_operation<const char*, const char*>(
            DATABASE_OP_DEL_TOKEN,
            std::function<error(plugin_context&, const char*, const char*)>(db_del_token_op));

        add_operation<const char*, const char*, const char*, const char*>(
            DATABASE_OP_SET_QUOTA,
            std::function<error(plugin_context&, const char*, const char*, const char*, const char*)>(
                db_set_quota_op));
        add_operation<const char*, const char*, rodsLong_t*, int*>(
            DATABASE_OP_CHECK_QUOTA,
            std::function<error(plugin_context&, const char*, const char*, rodsLong_t*, int*)>(
                db_check_quota_op));
        add_operation(DATABASE_OP_CALC_USAGE_AND_QUOTA,
                      std::function<error(plugin_context&)>(db_calc_usage_and_quota_op));

        add_operation<const char*, const char*, const char*>(
            DATABASE_OP_SET_LOGICAL_QUOTA,
            std::function<error(plugin_context&, const char*, const char*, const char*)>(
                db_set_logical_quota_op));
        add_operation<const char*, irods::logical_quotas::quota_vector*>(
            DATABASE_OP_CHECK_LOGICAL_QUOTA,
            std::function<error(plugin_context&, const char*, irods::logical_quotas::quota_vector*)>(
                db_check_logical_quota_op));
        add_operation<const char*>(
            DATABASE_OP_CALC_LOGICAL_USAGE_AND_QUOTA,
            std::function<error(plugin_context&, const char*)>(
                db_calc_logical_usage_and_quota_op));

        add_operation<const char*, const char*, const char*, const char*>(
            DATABASE_OP_REG_ZONE,
            std::function<error(plugin_context&, const char*, const char*, const char*, const char*)>(
                db_reg_zone_op));
        add_operation<const char*, const char*, const char*>(
            DATABASE_OP_MOD_ZONE,
            std::function<error(plugin_context&, const char*, const char*, const char*)>(
                db_mod_zone_op));
        add_operation<const char*, const char*, const char*>(
            DATABASE_OP_MOD_ZONE_COLL_ACL,
            std::function<error(plugin_context&, const char*, const char*, const char*)>(
                db_mod_zone_coll_acl_op));
        add_operation<const char*>(
            DATABASE_OP_DEL_ZONE,
            std::function<error(plugin_context&, const char*)>(db_del_zone_op));
        add_operation<const char*, const char*>(
            DATABASE_OP_RENAME_LOCAL_ZONE,
            std::function<error(plugin_context&, const char*, const char*)>(
                db_rename_local_zone_op));

        add_operation<const char*, const char*>(
            DATABASE_OP_ADD_SPECIFIC_QUERY,
            std::function<error(plugin_context&, const char*, const char*)>(
                db_add_specific_query_op));
        add_operation<const char*>(
            DATABASE_OP_DEL_SPECIFIC_QUERY,
            std::function<error(plugin_context&, const char*)>(db_del_specific_query_op));

        // --------------------------------------------------------------------
        // Specific Query, Auth & Access Reads
        // --------------------------------------------------------------------
        add_operation<specificQueryInp_t*, genQueryOut_t*>(
            DATABASE_OP_SPECIFIC_QUERY,
            std::function<error(plugin_context&, specificQueryInp_t*, genQueryOut_t*)>(
                db_specific_query_op));

        add_operation<const char*, const char*, const char*, const char*, int*, int*>(
            DATABASE_OP_CHECK_AUTH,
            std::function<error(plugin_context&, const char*, const char*, const char*,
                                const char*, int*, int*)>(db_check_auth_op));
        add_operation<const char*, const char*, const char*, int*>(
            DATABASE_OP_CHECK_AUTH_CREDENTIALS,
            std::function<error(plugin_context&, const char*, const char*, const char*, int*)>(
                db_check_auth_credentials_op));
        add_operation<const char*, int*>(
            DATABASE_OP_CHECK_PASSWORD,
            std::function<error(plugin_context&, const char*, int*)>(db_check_password_op));

        add_operation<const char*, const char*, const char*>(
            DATABASE_OP_CHECK_AND_GET_OBJ_ID,
            std::function<error(plugin_context&, const char*, const char*, const char*)>(
                db_check_and_get_object_id_op));
        add_operation<rodsLong_t>(
            DATABASE_OP_CHECK_PERMISSION_TO_MODIFY_DATA_OBJECT,
            std::function<error(plugin_context&, rodsLong_t)>(
                db_check_permission_to_modify_data_object_op));
        add_operation<rodsLong_t, const char*>(
            DATABASE_OP_CHECK_DATA_OBJECT_ACCESS,
            std::function<error(plugin_context&, rodsLong_t, const char*)>(
                db_check_data_object_access_op));
        add_operation<const std::string*, const std::string*, std::string*>(
            DATABASE_OP_GET_HIERARCHY_FOR_RESC,
            std::function<error(plugin_context&, const std::string*, const std::string*,
                                std::string*)>(db_get_hierarchy_for_resc_op));

        // --------------------------------------------------------------------
        // Data Objects & Replicas
        // --------------------------------------------------------------------
        add_operation<dataObjInfo_t*>(
            DATABASE_OP_REG_DATA_OBJ,
            std::function<error(plugin_context&, dataObjInfo_t*)>(db_reg_data_obj_op));
        add_operation<dataObjInfo_t*, keyValPair_t*>(
            DATABASE_OP_MOD_DATA_OBJ_META,
            std::function<error(plugin_context&, dataObjInfo_t*, keyValPair_t*)>(
                db_mod_data_obj_meta_op));
        add_operation<rodsLong_t, const char*>(
            DATABASE_OP_RENAME_OBJECT,
            std::function<error(plugin_context&, rodsLong_t, const char*)>(db_rename_object_op));
        add_operation<rodsLong_t, rodsLong_t>(
            DATABASE_OP_MOVE_OBJECT,
            std::function<error(plugin_context&, rodsLong_t, rodsLong_t)>(db_move_object_op));
        add_operation<dataObjInfo_t*, dataObjInfo_t*, keyValPair_t*>(
            DATABASE_OP_REG_REPLICA,
            std::function<error(plugin_context&, dataObjInfo_t*, dataObjInfo_t*, keyValPair_t*)>(
                db_reg_replica_op));
        add_operation<dataObjInfo_t*, keyValPair_t*>(
            DATABASE_OP_UNREG_REPLICA,
            std::function<error(plugin_context&, dataObjInfo_t*, keyValPair_t*)>(
                db_unreg_replica_op));
        add_operation<const char*>(
            DATABASE_OP_DATA_OBJECT_FINALIZE,
            std::function<error(plugin_context&, const char*)>(db_data_object_finalize_op));
        add_operation<const char*, char**>(
            DATABASE_OP_UPDATE_REPLICA_ACCESS_TIME,
            std::function<error(plugin_context&, const char*, char**)>(
                db_update_replica_access_time_op));

        // --------------------------------------------------------------------
        // Collections
        // --------------------------------------------------------------------
        add_operation<collInfo_t*>(
            DATABASE_OP_REG_COLL,
            std::function<error(plugin_context&, collInfo_t*)>(db_reg_coll_op));
        add_operation<collInfo_t*>(
            DATABASE_OP_REG_COLL_BY_ADMIN,
            std::function<error(plugin_context&, collInfo_t*)>(db_reg_coll_by_admin_op));
        add_operation<collInfo_t*>(
            DATABASE_OP_MOD_COLL,
            std::function<error(plugin_context&, collInfo_t*)>(db_mod_coll_op));
        add_operation<collInfo_t*>(
            DATABASE_OP_DEL_COLL,
            std::function<error(plugin_context&, collInfo_t*)>(db_del_coll_op));
        add_operation<collInfo_t*>(
            DATABASE_OP_DEL_COLL_BY_ADMIN,
            std::function<error(plugin_context&, collInfo_t*)>(db_del_coll_by_admin_op));
        add_operation<const char*, const char*>(
            DATABASE_OP_RENAME_COLL,
            std::function<error(plugin_context&, const char*, const char*)>(db_rename_coll_op));

        // --------------------------------------------------------------------
        // Resources
        // --------------------------------------------------------------------
        add_operation<std::map<std::string, std::string>*>(
            DATABASE_OP_REG_RESC,
            std::function<error(plugin_context&, std::map<std::string, std::string>*)>(
                db_reg_resc_op));
        add_operation<const char*, const char*, const char*>(
            DATABASE_OP_MOD_RESC,
            std::function<error(plugin_context&, const char*, const char*, const char*)>(
                db_mod_resc_op));
        add_operation<const char*, int>(
            DATABASE_OP_DEL_RESC,
            std::function<error(plugin_context&, const char*, int)>(db_del_resc_op));
        add_operation<std::map<std::string, std::string>*>(
            DATABASE_OP_ADD_CHILD_RESC,
            std::function<error(plugin_context&, std::map<std::string, std::string>*)>(
                db_add_child_resc_op));
        add_operation<std::map<std::string, std::string>*>(
            DATABASE_OP_DEL_CHILD_RESC,
            std::function<error(plugin_context&, std::map<std::string, std::string>*)>(
                db_del_child_resc_op));
        add_operation<const std::string*, int>(
            DATABASE_OP_UPDATE_RESC_OBJ_COUNT,
            std::function<error(plugin_context&, const std::string*, int)>(
                db_update_resc_obj_count_op));

        // --------------------------------------------------------------------
        // Users, Groups, Passwords & Session Tokens
        // --------------------------------------------------------------------
        add_operation<userInfo_t*>(
            DATABASE_OP_REG_USER_RE,
            std::function<error(plugin_context&, userInfo_t*)>(db_reg_user_re_op));
        add_operation<userInfo_t*>(
            DATABASE_OP_DEL_USER_RE,
            std::function<error(plugin_context&, userInfo_t*)>(db_del_user_re_op));
        add_operation<const char*, const char*, const char*>(
            DATABASE_OP_MOD_USER,
            std::function<error(plugin_context&, const char*, const char*, const char*)>(
                db_mod_user_op));
        add_operation<const char*, const char*, const char*, const char*>(
            DATABASE_OP_MOD_GROUP,
            std::function<error(plugin_context&, const char*, const char*, const char*, const char*)>(
                db_mod_group_op));
        add_operation<const char*, int, const char*, char**, std::size_t>(
            DATABASE_OP_UPDATE_PAM_PASSWORD,
            std::function<error(plugin_context&, const char*, int, const char*, char**, std::size_t)>(
                db_update_pam_password_op));
        add_operation<char*, const char*>(
            DATABASE_OP_MAKE_TEMP_PW,
            std::function<error(plugin_context&, char*, const char*)>(db_make_temp_pw_op));
        add_operation<int, char*>(
            DATABASE_OP_MAKE_LIMITED_PW,
            std::function<error(plugin_context&, int, char*)>(db_make_limited_pw_op));
        add_operation<const char*, char**>(
            DATABASE_OP_MAKE_SESSION_TOKEN,
            std::function<error(plugin_context&, const char*, char**)>(db_make_session_token_op));
        add_operation<const char*, int*>(
            DATABASE_OP_CHECK_SESSION_TOKEN,
            std::function<error(plugin_context&, const char*, int*)>(db_check_session_token_op));
        add_operation<const char*>(
            DATABASE_OP_REMOVE_SESSION_TOKENS,
            std::function<error(plugin_context&, const char*)>(db_remove_session_tokens_op));
        add_operation<const char*>(
            DATABASE_OP_REMOVE_PASSWORD,
            std::function<error(plugin_context&, const char*)>(db_remove_password_op));

        // --------------------------------------------------------------------
        // Metadata (AVUs), ACLs, Tickets & Delay Rules
        // --------------------------------------------------------------------
        add_operation<const char*, const char*, const char*, const char*, const char*,
                      const KeyValPair*>(
            DATABASE_OP_SET_AVU_METADATA,
            std::function<error(plugin_context&, const char*, const char*, const char*,
                                const char*, const char*, const KeyValPair*)>(
                db_set_avu_metadata_op));
        add_operation<const char*, const char*, const char*, const char*, const char*,
                      const KeyValPair*>(
            DATABASE_OP_ADD_AVU_METADATA,
            std::function<error(plugin_context&, const char*, const char*, const char*,
                                const char*, const char*, const KeyValPair*)>(
                db_add_avu_metadata_op));
        add_operation<int, const char*, const char*, const char*, const char*, const char*, int,
                      const KeyValPair*>(
            DATABASE_OP_DEL_AVU_METADATA,
            std::function<error(plugin_context&, int, const char*, const char*, const char*,
                                const char*, const char*, int, const KeyValPair*)>(
                db_del_avu_metadata_op));
        add_operation<const char*, const char*, const char*, const char*, const char*, const char*,
                      const char*, const char*, const KeyValPair*>(
            DATABASE_OP_MOD_AVU_METADATA,
            std::function<error(plugin_context&, const char*, const char*, const char*,
                                const char*, const char*, const char*, const char*, const char*,
                                const KeyValPair*)>(db_mod_avu_metadata_op));
        add_operation<const char*, const char*, const char*, const char*, const KeyValPair*>(
            DATABASE_OP_COPY_AVU_METADATA,
            std::function<error(plugin_context&, const char*, const char*, const char*,
                                const char*, const KeyValPair*)>(db_copy_avu_metadata_op));
        add_operation(DATABASE_OP_DEL_UNUSED_AVUS,
                      std::function<error(plugin_context&)>(db_del_unused_avus_op));

        add_operation<int, const char*, const char*, const char*, const char*>(
            DATABASE_OP_MOD_ACCESS_CONTROL,
            std::function<error(plugin_context&, int, const char*, const char*, const char*,
                                const char*)>(db_mod_access_control_op));
        add_operation<int, const char*, const char*, const char*, const char*>(
            DATABASE_OP_MOD_ACCESS_CONTROL_RESC,
            std::function<error(plugin_context&, int, const char*, const char*, const char*,
                                const char*)>(db_mod_access_control_resc_op));

        add_operation<const char*, const char*, const char*, const char*, const char*,
                      const KeyValPair*>(
            DATABASE_OP_MOD_TICKET,
            std::function<error(plugin_context&, const char*, const char*, const char*,
                                const char*, const char*, const KeyValPair*)>(db_mod_ticket_op));
        add_operation<rodsLong_t, rodsLong_t>(
            DATABASE_OP_UPDATE_TICKET_WRITE_BYTE_COUNT,
            std::function<error(plugin_context&, rodsLong_t, rodsLong_t)>(
                db_update_ticket_write_byte_count_op));

        add_operation<ruleExecSubmitInp_t*>(
            DATABASE_OP_REG_RULE_EXEC,
            std::function<error(plugin_context&, ruleExecSubmitInp_t*)>(db_reg_rule_exec_op));
        add_operation<const char*, keyValPair_t*>(
            DATABASE_OP_MOD_RULE_EXEC,
            std::function<error(plugin_context&, const char*, keyValPair_t*)>(db_mod_rule_exec_op));
        add_operation<const char*>(
            DATABASE_OP_DEL_RULE_EXEC,
            std::function<error(plugin_context&, const char*)>(db_del_rule_exec_op));
        add_operation<const char*, const char*, int>(
            DATABASE_OP_DELAY_RULE_LOCK,
            std::function<error(plugin_context&, const char*, const char*, int)>(
                db_delay_rule_lock_op));
        add_operation<const char*>(
            DATABASE_OP_DELAY_RULE_UNLOCK,
            std::function<error(plugin_context&, const char*)>(db_delay_rule_unlock_op));
        add_operation<const char*, std::vector<std::string>*>(
            DATABASE_OP_GET_DELAY_RULE_INFO,
            std::function<error(plugin_context&, const char*, std::vector<std::string>*)>(
                db_get_delay_rule_info_op));
    }

    std::shared_ptr<PluginState> state_;
};

} // namespace irods::morphekvg_plugin

extern "C" irods::database* plugin_factory(const std::string& _inst_name,
                                           const std::string& _context) {
    try {
        return new irods::morphekvg_plugin::morphekvg_database_plugin(_inst_name, _context);
    } catch (...) {
        return nullptr;
    }
}
