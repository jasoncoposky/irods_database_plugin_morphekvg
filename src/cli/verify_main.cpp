#include "irods/morphekvg/dendron_query_compiler.hpp"
#include "irods/morphekvg/telos_kernels.hpp"

#include "irods/genquery2_dendron_dialect.hpp"
#include "irods/private/genquery2_driver.hpp"
#include "irods/private/genquery2_sql.hpp"

#include <morphekvg/remote_client.hpp>
#include <nlohmann/json.hpp>

#include <cctype>
#include <charconv>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <limits>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace {

using irods::morphekvg_catalog::compiler::CompiledQuery;
using irods::morphekvg_catalog::compiler::DendronQueryCompiler;
using irods::morphekvg_catalog::compiler::SeedPlan;
namespace gq2 = irods::experimental::genquery2;

std::string trim_ws(std::string_view sv) {
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front()))) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back()))) {
        sv.remove_suffix(1);
    }
    return std::string(sv);
}

std::string dump_json_safe(const nlohmann::json& j) {
    return j.dump(2, ' ', false, nlohmann::json::error_handler_t::replace);
}

bool has_valid_endpoint_scheme(std::string_view ep) noexcept {
    auto has_bad_char = [](std::string_view sv) noexcept {
        for (unsigned char c : sv) {
            if (c <= 0x20u || c == 0x7fu) {
                return true;
            }
        }
        return false;
    };

    if (ep.rfind("tcp://", 0) == 0) {
        const std::string_view rest = ep.substr(6);
        if (rest.empty() || has_bad_char(rest)) {
            return false;
        }
        std::string_view host;
        std::string_view port_sv;
        if (rest.front() == '[') {
            const size_t rb = rest.find(']');
            if (rb == std::string_view::npos || rb <= 1 || rb + 2 >= rest.size() ||
                rest[rb + 1] != ':') {
                return false;
            }
            host = rest.substr(1, rb - 1);
            port_sv = rest.substr(rb + 2);
        } else {
            const size_t colon = rest.find(':');
            if (colon == std::string_view::npos || colon == 0 || colon + 1 >= rest.size()) {
                return false;
            }
            host = rest.substr(0, colon);
            port_sv = rest.substr(colon + 1);
            if (port_sv.find(':') != std::string_view::npos) {
                return false;
            }
        }
        if (host.empty() || port_sv.empty() || port_sv.size() > 5) {
            return false;
        }
        for (char c : port_sv) {
            if (c < '0' || c > '9') {
                return false;
            }
        }
        int64_t port = 0;
        const auto [ptr, ec] =
            std::from_chars(port_sv.data(), port_sv.data() + port_sv.size(), port);
        return ec == std::errc{} && ptr == port_sv.data() + port_sv.size() &&
               port >= 1 && port <= 65535;
    }
    if (ep.rfind("ipc://", 0) == 0) {
        const std::string_view rest = ep.substr(6);
        return !rest.empty() && !has_bad_char(rest);
    }
    return false;
}

const char* seed_kind_to_string(SeedPlan::Kind kind) noexcept {
    switch (kind) {
        case SeedPlan::Kind::ExplicitNodes:     return "ExplicitNodes";
        case SeedPlan::Kind::ExactKey:          return "ExactKey";
        case SeedPlan::Kind::ExactComposite:    return "ExactComposite";
        case SeedPlan::Kind::SubtreePrefix:     return "SubtreePrefix";
        case SeedPlan::Kind::PropertyIndexScan: return "PropertyIndexScan";
        case SeedPlan::Kind::KvPrefix:          return "KvPrefix";
    }
    return "Unknown";
}

void print_usage(std::ostream& os) {
    os << "Usage:\n"
       << "  irods-morphekvg-verify validate-config <config.json>\n"
       << "  irods-morphekvg-verify compile-query <genquery2_sql>\n"
       << "  irods-morphekvg-verify check-unsat <genquery2_sql>\n"
       << "  irods-morphekvg-verify health <tcp://host:port> [cluster_id]\n";
}

int cmd_validate_config(const std::string& path) {
    nlohmann::json out;
    std::vector<std::string> errors;
    std::vector<std::string> endpoints;
    int64_t cluster_id = 1;
    int64_t timeout_ms = 30000;
    size_t federated_count = 0;

    std::ifstream ifs(path);
    if (!ifs.is_open()) {
        out["ok"] = false;
        out["errors"] = nlohmann::json::array({"Failed to open config file: " + path});
        std::cout << dump_json_safe(out) << '\n';
        return 1;
    }

    nlohmann::json root;
    try {
        ifs >> root;
    } catch (const std::exception& e) {
        out["ok"] = false;
        out["errors"] = nlohmann::json::array({std::string("JSON parse error: ") + e.what()});
        std::cout << dump_json_safe(out) << '\n';
        return 1;
    }

    if (!root.is_object()) {
        out["ok"] = false;
        out["errors"] = nlohmann::json::array({"Root JSON value must be an object"});
        std::cout << dump_json_safe(out) << '\n';
        return 1;
    }

    auto unwrap_specific = [](const nlohmann::json& obj) -> const nlohmann::json* {
        if (obj.contains("plugin_specific_configuration") &&
            obj.at("plugin_specific_configuration").is_object()) {
            return &obj.at("plugin_specific_configuration");
        }
        return &obj;
    };

    const nlohmann::json* spec = nullptr;
    if (root.contains("plugin_configuration")) {
        if (!root.at("plugin_configuration").is_object()) {
            errors.push_back("plugin_configuration must be a JSON object");
        } else {
            const auto& pc = root.at("plugin_configuration");
            if (!pc.contains("database") || !pc.at("database").is_object()) {
                errors.push_back("Missing object plugin_configuration.database");
            } else {
                const auto& db = pc.at("database");
                if (db.contains("morphekvg") && db.at("morphekvg").is_object()) {
                    spec = unwrap_specific(db.at("morphekvg"));
                } else if (db.contains("l3kvg") && db.at("l3kvg").is_object()) {
                    spec = unwrap_specific(db.at("l3kvg"));
                } else if (db.contains("plugin_specific_configuration") &&
                           db.at("plugin_specific_configuration").is_object()) {
                    spec = &db.at("plugin_specific_configuration");
                } else {
                    errors.push_back("Missing morphekvg/l3kvg database plugin stanza");
                }
            }
        }
    } else if (root.contains("morphekvg") && root.at("morphekvg").is_object()) {
        spec = unwrap_specific(root.at("morphekvg"));
    } else if (root.contains("l3kvg") && root.at("l3kvg").is_object()) {
        spec = unwrap_specific(root.at("l3kvg"));
    } else {
        spec = unwrap_specific(root);
    }

    auto parse_endpoint_string_spec = [&](std::string_view raw_spec) {
        size_t pos = 0;
        while (pos <= raw_spec.size()) {
            const size_t comma = raw_spec.find(',', pos);
            const std::string_view raw_tok =
                (comma == std::string_view::npos) ? raw_spec.substr(pos)
                                                  : raw_spec.substr(pos, comma - pos);
            const std::string tok = trim_ws(raw_tok);
            if (!tok.empty()) {
                std::string ep = tok;
                const size_t eq = tok.find('=');
                const size_t scheme = tok.find("://");
                if (eq != std::string::npos && (scheme == std::string::npos || eq < scheme)) {
                    const std::string cid_str = trim_ws(std::string_view(tok).substr(0, eq));
                    ep = trim_ws(std::string_view(tok).substr(eq + 1));
                    int64_t cid = 0;
                    const auto [ptr, ec] =
                        std::from_chars(cid_str.data(), cid_str.data() + cid_str.size(), cid);
                    if (ec != std::errc{} || ptr != cid_str.data() + cid_str.size() ||
                        cid < 1 || cid > 65535) {
                        errors.push_back("Invalid cluster prefix in endpoints entry: " + tok);
                    }
                }
                if (!has_valid_endpoint_scheme(ep)) {
                    errors.push_back("Invalid endpoint URI (expected tcp:// or ipc://): " + ep);
                } else {
                    endpoints.push_back(ep);
                }
            }
            if (comma == std::string_view::npos) {
                break;
            }
            pos = comma + 1;
        }
    };

    if (spec != nullptr) {
        // 1. endpoints
        if (spec->contains("endpoints")) {
            const auto& eps = spec->at("endpoints");
            if (eps.is_array()) {
                for (const auto& item : eps) {
                    if (!item.is_string()) {
                        errors.push_back("All entries in endpoints array must be strings");
                        continue;
                    }
                    const std::string ep = trim_ws(item.get_ref<const std::string&>());
                    if (!has_valid_endpoint_scheme(ep)) {
                        errors.push_back("Invalid endpoint URI (expected tcp:// or ipc://): " + ep);
                    } else {
                        endpoints.push_back(ep);
                    }
                }
            } else if (eps.is_string()) {
                parse_endpoint_string_spec(eps.get_ref<const std::string&>());
            } else {
                errors.push_back("endpoints must be a string or array of strings");
            }
        } else if (spec->contains("endpoint") && spec->at("endpoint").is_string()) {
            parse_endpoint_string_spec(spec->at("endpoint").get_ref<const std::string&>());
        } else if (spec->contains("zmq_endpoint") && spec->at("zmq_endpoint").is_string()) {
            parse_endpoint_string_spec(spec->at("zmq_endpoint").get_ref<const std::string&>());
        }
        if (endpoints.empty()) {
            errors.push_back("At least one valid MorpheKVG endpoint is required");
        }

        // 2. cluster_id (1..65535)
        if (spec->contains("cluster_id")) {
            const auto& cid_j = spec->at("cluster_id");
            if (!cid_j.is_number_integer()) {
                errors.push_back("cluster_id must be an integer in 1..65535");
            } else {
                cluster_id = cid_j.get<int64_t>();
                if (cluster_id < 1 || cluster_id > 65535) {
                    errors.push_back("cluster_id out of range (must be 1..65535)");
                }
            }
        }

        // 3. timeout_ms / rpc_timeout_ms (> 0)
        auto validate_timeout_key = [&](const char* key) {
            if (!spec->contains(key)) {
                return;
            }
            const auto& tj = spec->at(key);
            if (!tj.is_number_integer()) {
                errors.push_back(std::string(key) + " must be a positive integer");
                return;
            }
            timeout_ms = tj.get<int64_t>();
            if (timeout_ms <= 0 || timeout_ms > std::numeric_limits<int>::max()) {
                errors.push_back(std::string(key) + " must be > 0 and <= INT_MAX");
            }
        };
        validate_timeout_key("timeout_ms");
        validate_timeout_key("rpc_timeout_ms");

        // 4. federated_zones / federation
        auto validate_fed_key = [&](const char* key) {
            if (!spec->contains(key)) {
                return;
            }
            const auto& fj = spec->at(key);
            if (!fj.is_array()) {
                errors.push_back(std::string(key) + " must be an array");
                return;
            }
            for (const auto& entry : fj) {
                if (!entry.is_object()) {
                    errors.push_back(std::string(key) + " entries must be JSON objects");
                    continue;
                }
                if (!entry.contains("endpoint") || !entry.at("endpoint").is_string() ||
                    !has_valid_endpoint_scheme(trim_ws(entry.at("endpoint").get_ref<const std::string&>()))) {
                    errors.push_back(std::string(key) + " entry missing valid endpoint URI");
                    continue;
                }
                int64_t fcid = -1;
                if (entry.contains("cluster_id") && entry.at("cluster_id").is_number_integer()) {
                    fcid = entry.at("cluster_id").get<int64_t>();
                } else if (entry.contains("id") && entry.at("id").is_number_integer()) {
                    fcid = entry.at("id").get<int64_t>();
                }
                if (fcid < 1 || fcid > 65535) {
                    errors.push_back(std::string(key) + " entry requires cluster_id/id in 1..65535");
                    continue;
                }
                ++federated_count;
            }
        };
        validate_fed_key("federated_zones");
        validate_fed_key("federation");
    }

    const bool ok = errors.empty();
    out["ok"] = ok;
    out["endpoints"] = endpoints;
    out["cluster_id"] = cluster_id;
    out["timeout_ms"] = timeout_ms;
    out["federated_zones"] = federated_count;
    out["telos_enabled"] = irods::morphekvg_catalog::kernels::kUsingCompiledTelos;
    out["errors"] = errors;
    std::cout << dump_json_safe(out) << '\n';
    return ok ? 0 : 1;
}

bool parse_and_compile_sql(const std::string& sql,
                           CompiledQuery& out_compiled,
                           std::string& out_error) {
    try {
        gq2::driver drv;
        if (drv.parse(sql) != 0) {
            out_error = "Failed to parse GenQuery2 SQL";
            return false;
        }
        const gq2::statement stmt{drv.select};
        auto ast_res = gq2::to_dendron_ast(stmt);
        if (!ast_res.ok()) {
            out_error = "Failed to lower GenQuery2 AST to Dendron AST";
            return false;
        }
        DendronQueryCompiler compiler;
        out_compiled = compiler.compile_select(ast_res.value());
        return true;
    } catch (const std::exception& e) {
        out_error = e.what();
        return false;
    } catch (...) {
        out_error = "Unknown internal error while compiling GenQuery2 SQL";
        return false;
    }
}

int cmd_compile_query(const std::string& sql) {
    CompiledQuery compiled;
    std::string err;
    if (!parse_and_compile_sql(sql, compiled, err)) {
        nlohmann::json out;
        out["ok"] = false;
        out["error"] = err;
        std::cout << dump_json_safe(out) << '\n';
        return 1;
    }

    nlohmann::json out;
    out["ok"] = true;
    out["root_entity"] = compiled.root_entity;
    out["seed_kind"] = seed_kind_to_string(compiled.seed.kind);
    out["steps"] = compiled.steps.size();
    out["is_unsat"] = compiled.is_unsat;
    out["predicate_bytes"] = compiled.has_predicate ? compiled.predicate_l3.size() : 0u;
    out["lens_bytes"] = compiled.has_lens ? compiled.lens_l3.size() : 0u;
    std::cout << dump_json_safe(out) << '\n';
    return 0;
}

int cmd_check_unsat(const std::string& sql) {
    CompiledQuery compiled;
    std::string err;
    if (!parse_and_compile_sql(sql, compiled, err)) {
        nlohmann::json out;
        out["ok"] = false;
        out["error"] = err;
        std::cout << dump_json_safe(out) << '\n';
        return 1;
    }

    nlohmann::json out;
    out["ok"] = true;
    out["is_unsat"] = compiled.is_unsat;
#ifdef MORPHEKVG_PLUGIN_ENABLE_Z3
    out["z3_enabled"] = true;
#else
    out["z3_enabled"] = false;
#endif
    std::cout << dump_json_safe(out) << '\n';
    return 0;
}

int cmd_health(const std::string& endpoint, int64_t cluster_id) {
    nlohmann::json out;
    out["endpoint"] = endpoint;
    out["cluster_id"] = cluster_id;
    if (!has_valid_endpoint_scheme(endpoint) || cluster_id < 1 || cluster_id > 65535) {
        out["ok"] = false;
        out["error"] = "Invalid endpoint or cluster_id (expected tcp://host:port or ipc://path and 1..65535)";
        std::cout << dump_json_safe(out) << '\n';
        return 1;
    }

    bool ok = false;
    try {
        morphekvg::RemoteClient client;
        client.add_peer(static_cast<uint32_t>(cluster_id), endpoint);
        client.set_timeout_ms(2000);
        ok = client.health(static_cast<uint32_t>(cluster_id));
    } catch (...) {
        ok = false;
    }

    out["ok"] = ok;
    std::cout << dump_json_safe(out) << '\n';
    return ok ? 0 : 1;
}

} // namespace

int main(int argc, char** argv) {
    try {
        if (argc < 2) {
            print_usage(std::cerr);
            return 2;
        }
        const std::string_view subcmd(argv[1]);
        if (subcmd == "--help" || subcmd == "-h" || subcmd == "help") {
            print_usage(std::cout);
            return 0;
        }
        if (subcmd == "validate-config") {
            if (argc != 3) {
                print_usage(std::cerr);
                return 2;
            }
            return cmd_validate_config(argv[2]);
        }
        if (subcmd == "compile-query") {
            if (argc != 3) {
                print_usage(std::cerr);
                return 2;
            }
            return cmd_compile_query(argv[2]);
        }
        if (subcmd == "check-unsat") {
            if (argc != 3) {
                print_usage(std::cerr);
                return 2;
            }
            return cmd_check_unsat(argv[2]);
        }
        if (subcmd == "health") {
            if (argc < 3 || argc > 4) {
                print_usage(std::cerr);
                return 2;
            }
            int64_t cid = 1;
            if (argc == 4) {
                const std::string_view sv(argv[3]);
                const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), cid);
                if (ec != std::errc{} || ptr != sv.data() + sv.size()) {
                    nlohmann::json out;
                    out["ok"] = false;
                    out["endpoint"] = argv[2];
                    out["cluster_id"] = argv[3];
                    out["error"] = "Invalid integer cluster_id";
                    std::cout << dump_json_safe(out) << '\n';
                    return 1;
                }
            }
            return cmd_health(argv[2], cid);
        }

        std::cerr << "Unknown subcommand: " << subcmd << '\n';
        print_usage(std::cerr);
        return 2;
    } catch (const std::exception& e) {
        nlohmann::json out;
        out["ok"] = false;
        out["error"] = std::string("Unhandled exception: ") + e.what();
        std::cout << dump_json_safe(out) << '\n';
        return 1;
    } catch (...) {
        nlohmann::json out;
        out["ok"] = false;
        out["error"] = "Unhandled unknown exception";
        std::cout << dump_json_safe(out) << '\n';
        return 1;
    }
}
