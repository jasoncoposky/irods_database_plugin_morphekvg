#include "catalog_internal.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <limits>
#include <unordered_map>
#include <unordered_set>

namespace irods::morphekvg_catalog {

using namespace morphe::literals;

namespace {

constexpr size_t kMaxCacheableResultBytes = 4u * 1024u * 1024u;

void append_len_prefixed(std::string& dst, std::string_view sv) {
    const uint32_t len = static_cast<uint32_t>(sv.size());
    dst.append(reinterpret_cast<const char*>(&len), sizeof(len));
    dst.append(sv);
}

std::string build_query_cache_key(const compiler::CompiledQuery& compiled,
                                  const irods::experimental::genquery2::options* opts) {
    std::string key;
    const size_t env_sz = compiled.envelope.size();
    key.reserve(128 + compiled.seed.raw_key.size() + env_sz);
    key.append("env:");
    append_len_prefixed(key, compiled.seed.raw_key);

    if (opts == nullptr) {
        key.append("adm:null:");
    } else {
        key.append(opts->admin_mode ? "adm:1:" : "adm:0:");
        append_len_prefixed(key, opts->user_name);
        append_len_prefixed(key, opts->user_zone);
        append_len_prefixed(key, opts->session_ticket);
    }

    key.push_back(compiled.is_distinct ? 'D' : 'd');
    key.push_back(compiled.needs_post_concat ? 'C' : 'c');

    const uint32_t nspecs = static_cast<uint32_t>(compiled.output_specs.size());
    key.append(reinterpret_cast<const char*>(&nspecs), sizeof(nspecs));
    for (const auto& spec : compiled.output_specs) {
        key.push_back(spec.is_concat ? '1' : '0');
        const uint32_t raw_idx = static_cast<uint32_t>(spec.raw_col_idx);
        key.append(reinterpret_cast<const char*>(&raw_idx), sizeof(raw_idx));
        const uint32_t nparts = static_cast<uint32_t>(spec.concat_parts.size());
        key.append(reinterpret_cast<const char*>(&nparts), sizeof(nparts));
        for (const auto& part : spec.concat_parts) {
            key.push_back(part.is_literal ? 'L' : 'R');
            if (part.is_literal) {
                append_len_prefixed(key, part.literal);
            } else {
                const uint32_t pidx = static_cast<uint32_t>(part.raw_col_idx);
                key.append(reinterpret_cast<const char*>(&pidx), sizeof(pidx));
            }
        }
    }

    if (env_sz > 0) {
        key.append(reinterpret_cast<const char*>(compiled.envelope.data()), env_sz);
    }
    return key;
}

std::string format_f64_string(double v) {
    char buf[64];
    const auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), v);
    if (ec == std::errc{}) {
        return std::string(buf, static_cast<size_t>(ptr - buf));
    }
    return std::to_string(v);
}

int compare_query_cells(std::string_view a, std::string_view b) noexcept {
    if (a.empty() && b.empty()) return 0;
    if (a.empty()) return -1;
    if (b.empty()) return 1;
    const auto da = try_parse_strict_double(a);
    const auto db = try_parse_strict_double(b);
    if (da && db) {
        if (*da < *db) return -1;
        if (*da > *db) return 1;
        return 0;
    }
    if (da && !db) return -1;
    if (!da && db) return 1;
    const int c = a.compare(b);
    return (c < 0) ? -1 : (c > 0 ? 1 : 0);
}

std::vector<std::string> assemble_output_row(const compiler::CompiledQuery& compiled,
                                             const std::vector<std::string>& proj_vals) {
    if (!compiled.needs_post_concat) {
        return proj_vals;
    }
    std::vector<std::string> assembled;
    assembled.reserve(compiled.output_specs.size());
    for (const auto& spec : compiled.output_specs) {
        if (!spec.is_concat) {
            assembled.emplace_back(spec.raw_col_idx < proj_vals.size() ? proj_vals[spec.raw_col_idx]
                                                                       : std::string{});
        } else {
            std::string cell;
            for (const auto& part : spec.concat_parts) {
                if (part.is_literal) {
                    cell.append(part.literal);
                } else if (part.raw_col_idx < proj_vals.size()) {
                    cell.append(proj_vals[part.raw_col_idx]);
                }
            }
            assembled.push_back(std::move(cell));
        }
    }
    return assembled;
}

irods::error apply_post_concat(const compiler::CompiledQuery& compiled,
                               morphe::BufferView raw_bv,
                               morphe::Buffer& out_buf) {
    out_buf.clear();
    out_buf.init_object();
    const size_t out_rows = out_buf.set_arr(0, "rows"_hk);

    if (raw_bv.size() == 0) {
        return SUCCESS();
    }
    if (!detail::is_valid_lite3_object(raw_bv)) {
        return ERROR(SYS_LIBRARY_ERROR, "Malformed DendronQuery buffer in post-CONCAT");
    }
    const auto in_rows = raw_bv.try_get_arr(0, "rows"_hk);
    if (!in_rows) {
        return SUCCESS();
    }

    const uint32_t nrows = raw_bv.arr_size(*in_rows);
    const size_t max_possible_rows = raw_bv.size() / morphe::config::node_size;
    if (nrows > max_possible_rows) {
        return ERROR(SYS_LIBRARY_ERROR, "Malformed DendronQuery response: nrows exceeds buffer size");
    }

    std::unordered_set<std::string> seen;

    for (uint32_t r = 0; r < nrows; ++r) {
        const auto row_ofs = raw_bv.arr_try_get_arr(*in_rows, r);
        if (!row_ofs) continue;

        std::vector<std::string> assembled;
        assembled.reserve(compiled.output_specs.size());

        for (const auto& spec : compiled.output_specs) {
            if (!spec.is_concat) {
                auto sv = raw_bv.arr_try_get_str(*row_ofs, static_cast<uint32_t>(spec.raw_col_idx));
                assembled.emplace_back(sv ? std::string(*sv) : std::string{});
            } else {
                std::string cell;
                for (const auto& part : spec.concat_parts) {
                    if (part.is_literal) {
                        cell.append(part.literal);
                    } else {
                        auto sv = raw_bv.arr_try_get_str(
                            *row_ofs, static_cast<uint32_t>(part.raw_col_idx));
                        if (sv) cell.append(*sv);
                    }
                }
                assembled.push_back(std::move(cell));
            }
        }

        if (compiled.is_distinct) {
            std::string dedup_key;
            for (const auto& c : assembled) {
                append_len_prefixed(dedup_key, c);
            }
            if (!seen.insert(std::move(dedup_key)).second) {
                continue;
            }
        }

        const size_t out_row = out_buf.arr_append_arr(out_rows);
        for (const auto& c : assembled) {
            out_buf.arr_append_str(out_row, c);
        }
    }
    return SUCCESS();
}

struct AclRewritePlan {
    size_t hidden_acl_col_idx = 0;
    bool need_post_agg = false;
    std::vector<size_t> group_raw_cols;
    std::vector<int> sort_proj_indices; // >= 0 -> compiled.projections[idx], -1 -> raw col
    std::vector<size_t> sort_raw_cols;
};

bool build_acl_rewritten_envelope(const compiler::CompiledQuery& compiled,
                                  const std::vector<uint64_t>* resolved_nodes,
                                  std::string_view acl_entity,
                                  morphe::Buffer& out_env,
                                  AclRewritePlan& plan) {
    plan = AclRewritePlan{};
    plan.need_post_agg = compiled.has_aggregates || !compiled.groups.empty();

    // Build a modified CompiledQuery copy requesting unaggregated raw column values + hidden
    // `{acl_entity, "id"}` projection, stripping groups, aggregates, distinct, limit, offset, lens.
    compiler::CompiledQuery mod = compiled;
    mod.has_lens = false;
    mod.lens_l3.clear();
    mod.limit.reset();
    mod.offset.reset();
    mod.is_distinct = false;
    mod.has_aggregates = false;
    mod.groups.clear();

    for (auto& p : mod.projections) {
        p.agg = morphekvg::Query::AggOp::None;
        p.distinct = false;
    }

    auto find_or_append_raw_col = [&](std::string_view alias, std::string_view prop) -> size_t {
        for (size_t i = 0; i < mod.projections.size(); ++i) {
            if (mod.projections[i].alias == alias && mod.projections[i].prop == prop) {
                return i;
            }
        }
        const size_t idx = mod.projections.size();
        mod.projections.push_back(compiler::ProjectionSpec{
            std::string(alias), std::string(prop), morphekvg::Query::AggOp::None, false});
        return idx;
    };

    if (plan.need_post_agg) {
        plan.group_raw_cols.reserve(compiled.groups.size());
        for (const auto& g : compiled.groups) {
            plan.group_raw_cols.push_back(find_or_append_raw_col(g.alias, g.prop));
        }

        plan.sort_proj_indices.reserve(compiled.sorts.size());
        plan.sort_raw_cols.reserve(compiled.sorts.size());
        for (const auto& s : compiled.sorts) {
            int matched_proj = -1;
            for (size_t i = 0; i < compiled.projections.size(); ++i) {
                if (compiled.projections[i].alias == s.alias &&
                    compiled.projections[i].prop == s.prop) {
                    matched_proj = static_cast<int>(i);
                    break;
                }
            }
            plan.sort_proj_indices.push_back(matched_proj);
            if (matched_proj >= 0) {
                plan.sort_raw_cols.push_back(0);
            } else {
                plan.sort_raw_cols.push_back(find_or_append_raw_col(s.alias, s.prop));
            }
        }

        // Sorting must happen in C++ AFTER grouping/aggregation over permitted rows.
        mod.sorts.clear();
    }

    plan.hidden_acl_col_idx = mod.projections.size();
    mod.projections.push_back(compiler::ProjectionSpec{
        std::string(acl_entity), "id", morphekvg::Query::AggOp::None, false});

    if (resolved_nodes != nullptr) {
        mod.build_envelope_for_resolved_nodes(*resolved_nodes, out_env);
        return true;
    }

    out_env.clear();
    out_env.init_object();
    out_env.set_str(0, "root_alias"_hk, mod.root_alias);

    const size_t seed_ofs = out_env.set_obj(0, "seed"_hk);
    switch (mod.seed.kind) {
        case compiler::SeedPlan::Kind::ExplicitNodes: {
            out_env.set_str(seed_ofs, "type"_hk, "nodes");
            std::vector<std::byte> packed(mod.seed.node_ids.size() * sizeof(uint64_t));
            auto* raw = reinterpret_cast<uint8_t*>(packed.data());
            for (size_t i = 0; i < mod.seed.node_ids.size(); ++i) {
                morphekvg::rpc_detail::write_u64_le(raw + i * sizeof(uint64_t), mod.seed.node_ids[i]);
            }
            out_env.set_bytes(seed_ofs, "ids"_hk,
                              std::span<const std::byte>(packed.data(), packed.size()));
            break;
        }
        case compiler::SeedPlan::Kind::SubtreePrefix:
        case compiler::SeedPlan::Kind::KvPrefix: {
            out_env.set_str(seed_ofs, "type"_hk, "kv_prefix");
            out_env.set_str(seed_ofs, "prefix"_hk, mod.seed.kv_prefix);
            out_env.set_i64(seed_ofs, "limit"_hk, static_cast<int64_t>(mod.seed.scan_limit));
            break;
        }
        case compiler::SeedPlan::Kind::PropertyIndexScan: {
            out_env.set_str(seed_ofs, "type"_hk, "prop_index");
            out_env.set_str(seed_ofs, "scope"_hk, mod.seed.prop_scope);
            out_env.set_str(seed_ofs, "attr"_hk, mod.seed.prop_query.attr);
            out_env.set_i64(seed_ofs, "op"_hk, static_cast<int64_t>(mod.seed.prop_query.op));
            if (!mod.seed.prop_query.val.empty()) {
                out_env.set_str(seed_ofs, "val"_hk, mod.seed.prop_query.val);
            }
            if (std::isfinite(mod.seed.prop_query.num_min)) {
                out_env.set_f64(seed_ofs, "num_min"_hk, mod.seed.prop_query.num_min);
            }
            if (std::isfinite(mod.seed.prop_query.num_max)) {
                out_env.set_f64(seed_ofs, "num_max"_hk, mod.seed.prop_query.num_max);
            }
            out_env.set_bool(seed_ofs, "min_inclusive"_hk, mod.seed.prop_query.min_inclusive);
            out_env.set_bool(seed_ofs, "max_inclusive"_hk, mod.seed.prop_query.max_inclusive);
            out_env.set_i64(seed_ofs, "limit"_hk, static_cast<int64_t>(mod.seed.scan_limit));
            break;
        }
        default:
            return false;
    }

    if (!mod.steps.empty()) {
        const size_t steps_ofs = out_env.set_arr(0, "steps"_hk);
        for (const auto& st : mod.steps) {
            const size_t s_ofs = out_env.arr_append_obj(steps_ofs);
            out_env.set_str(s_ofs, "dir"_hk,
                            st.dir == compiler::PathStep::Direction::Out ? "out" : "in");
            out_env.set_str(s_ofs, "label"_hk, st.label);
            out_env.set_str(s_ofs, "as"_hk, st.as_alias);
            if (!st.from_alias.empty()) {
                out_env.set_str(s_ofs, "from"_hk, st.from_alias);
            }
        }
    }
    if (mod.has_predicate && mod.predicate_l3.size() > 0) {
        out_env.set_bytes(0, "predicate_l3"_hk,
                          std::span<const std::byte>(
                              reinterpret_cast<const std::byte*>(mod.predicate_l3.data()),
                              mod.predicate_l3.size()));
    }
    if (mod.ctx_l3.size() > 0) {
        out_env.set_bytes(0, "ctx_l3"_hk,
                          std::span<const std::byte>(
                              reinterpret_cast<const std::byte*>(mod.ctx_l3.data()),
                              mod.ctx_l3.size()));
    }
    if (!mod.projections.empty()) {
        const size_t proj_ofs = out_env.set_arr(0, "projections"_hk);
        for (const auto& p : mod.projections) {
            const size_t p_ofs = out_env.arr_append_obj(proj_ofs);
            out_env.set_str(p_ofs, "alias"_hk, p.alias);
            out_env.set_str(p_ofs, "prop"_hk, p.prop);
        }
    }
    if (!mod.sorts.empty()) {
        const size_t sorts_ofs = out_env.set_arr(0, "sorts"_hk);
        for (const auto& s : mod.sorts) {
            const size_t s_ofs = out_env.arr_append_obj(sorts_ofs);
            out_env.set_str(s_ofs, "alias"_hk, s.alias);
            out_env.set_str(s_ofs, "prop"_hk, s.prop);
            out_env.set_bool(s_ofs, "asc"_hk, s.asc);
        }
    }
    out_env.set_bool(0, "flat_rows"_hk, true);
    return true;
}

} // namespace

static irods::error execute_compiled_query_impl(
    CatalogStore& store,
    CatalogImpl& impl,
    const compiler::CompiledQuery& compiled,
    const irods::experimental::genquery2::options* opts,
    morphe::Buffer& out_buf,
    std::string_view client_host = {}) {
    const bool has_session_ticket = (opts != nullptr && !opts->session_ticket.empty());

    // 0. Fail-closed authorization check for non-admin queries with missing user_name & ticket
    if (opts != nullptr && !opts->admin_mode && opts->user_name.empty() && !has_session_ticket) {
        return ERROR(CAT_INSUFFICIENT_PRIVILEGE_LEVEL,
                     "Non-admin query requires a non-empty user_name");
    }

    // 1. Z3 / range unsatisfiability short-circuit -> 0 ZMQ RPCs!
    if (compiled.is_unsat) {
        detail::make_empty_rows_buffer(out_buf);
        return SUCCESS();
    }

    // 2. Opt-in local query cache check (disabled by default for immediate cross-process
    //    consistency; NEVER caches non-admin or session-ticket queries!)
    const bool is_non_admin_query = (opts != nullptr && !opts->admin_mode);
    const bool use_cache =
        impl.cfg.enable_local_cache && !is_non_admin_query && !has_session_ticket;
    const uint64_t gen = use_cache ? CatalogStore::get_write_generation() : 0;
    std::string cache_key;
    if (use_cache) {
        cache_key = build_query_cache_key(compiled, opts);
        if (auto cached = detail::tl_query_cache_get(
                impl.instance_id, impl.local_cluster(), gen, cache_key)) {
            out_buf = std::move(*cached);
            return SUCCESS();
        }
    }

    // 3. Determine whether non-admin ACL filtering is required
    bool need_acl_post_filter = false;
    snowflake_id_t acl_user_sid = 0;
    EntityType acl_entity_type = EntityType::DataObject;
    std::string acl_entity_name;

    if (compiled.requires_acl_filter && is_non_admin_query) {
        bool user_is_local_admin = false;
        if (!opts->user_name.empty()) {
            int priv = 0;
            auto auth_err = store.check_auth(opts->user_name, opts->user_zone, priv);
            if (!auth_err.ok()) {
                if (auth_err.code() == CAT_INVALID_USER) {
                    if (!has_session_ticket) {
                        detail::make_empty_rows_buffer(out_buf);
                        return SUCCESS();
                    }
                } else {
                    return auth_err;
                }
            } else if (priv >= LOCAL_PRIV_USER_AUTH) {
                user_is_local_admin = true;
            } else {
                acl_user_sid = store.resolve_user(opts->user_name, opts->user_zone);
                if (acl_user_sid == 0 && !has_session_ticket) {
                    detail::make_empty_rows_buffer(out_buf);
                    return SUCCESS();
                }
            }
        }

        if (!user_is_local_admin) {
            bool has_data = (compiled.root_alias == "DataObject");
            bool has_coll = (compiled.root_alias == "Collection");
            for (const auto& st : compiled.steps) {
                if (st.as_alias == "DataObject") has_data = true;
                if (st.as_alias == "Collection") has_coll = true;
            }
            if (has_data) {
                acl_entity_type = EntityType::DataObject;
                acl_entity_name = "DataObject";
                need_acl_post_filter = true;
            } else if (has_coll) {
                acl_entity_type = EntityType::Collection;
                acl_entity_name = "Collection";
                need_acl_post_filter = true;
            }
        }
    }

    // 4. Resolve ExactKey / ExactComposite seed if needed
    std::vector<uint64_t> resolved_exact_nodes;
    const bool is_exact_seed =
        (compiled.seed.kind == compiler::SeedPlan::Kind::ExactKey ||
         compiled.seed.kind == compiler::SeedPlan::Kind::ExactComposite);

    if (is_exact_seed) {
        auto raw = impl.rpc_get_raw_key(impl.local_cluster(), compiled.seed.raw_key);
        if (!raw) {
            detail::make_empty_rows_buffer(out_buf);
            if (use_cache) {
                detail::tl_query_cache_put(impl.instance_id, impl.local_cluster(), gen, cache_key, out_buf);
            }
            return SUCCESS();
        }
        const auto sid = detail::parse_sid_value(*raw);
        if (!sid || *sid == 0) {
            detail::make_empty_rows_buffer(out_buf);
            if (use_cache) {
                detail::tl_query_cache_put(impl.instance_id, impl.local_cluster(), gen, cache_key, out_buf);
            }
            return SUCCESS();
        }
        resolved_exact_nodes.push_back(*sid);
    }

    // 5. Execute DendronQuery RPC against morphekvg_server
    morphe::Buffer custom_env;
    morphe::BufferView env_view{};
    AclRewritePlan acl_plan;

    if (need_acl_post_filter) {
        if (!build_acl_rewritten_envelope(
                compiled,
                is_exact_seed ? &resolved_exact_nodes : nullptr,
                acl_entity_name,
                custom_env,
                acl_plan)) {
            return ERROR(SYS_LIBRARY_ERROR,
                         "Failed to rewrite DendronQuery envelope for non-admin ACL enforcement");
        }
        env_view = custom_env.view();
    } else if (is_exact_seed) {
        compiled.build_envelope_for_resolved_nodes(resolved_exact_nodes, custom_env);
        env_view = custom_env.view();
    } else {
        env_view = compiled.envelope.view();
    }

    morphekvg::RpcStatus rpc_st = morphekvg::RpcStatus::InternalError;
    morphe::Buffer raw_out =
        impl.rpc_execute_dendron_query(impl.local_cluster(), env_view, &rpc_st);
    if (rpc_st != morphekvg::RpcStatus::Ok) {
        return ERROR(SYS_LIBRARY_ERROR,
                     "DendronQuery RPC failed with status " +
                         std::to_string(static_cast<unsigned>(rpc_st)));
    }
    if (raw_out.size() == 0) {
        detail::make_empty_rows_buffer(raw_out);
    } else if (!detail::is_valid_lite3_object(raw_out.view())) {
        return ERROR(SYS_LIBRARY_ERROR, "Malformed Lite3 response buffer from DendronQuery");
    }

    // 6. Non-admin ACL post-filter (+ optional C++ grouping/aggregates/CONCAT/DISTINCT/SORT/LIMIT/OFFSET)
    if (need_acl_post_filter) {
        const morphe::BufferView rbv = raw_out.view();
        std::vector<std::vector<std::string>> permitted_rows;

        if (const auto in_rows = rbv.try_get_arr(0, "rows"_hk)) {
            const uint32_t nrows = rbv.arr_size(*in_rows);
            const size_t max_possible_rows = rbv.size() / morphe::config::node_size;
            if (nrows > max_possible_rows) {
                return ERROR(SYS_LIBRARY_ERROR,
                             "Malformed DendronQuery response: nrows exceeds buffer size");
            }

            std::unordered_map<uint64_t, bool> perm_cache;
            permitted_rows.reserve(nrows);

            for (uint32_t r = 0; r < nrows; ++r) {
                const auto row_ofs = rbv.arr_try_get_arr(*in_rows, r);
                if (!row_ofs) continue;
                const auto id_sv =
                    rbv.arr_try_get_str(*row_ofs, static_cast<uint32_t>(acl_plan.hidden_acl_col_idx));
                const auto obj_id = id_sv ? detail::parse_u64_dec(*id_sv) : std::nullopt;
                if (!obj_id || *obj_id == 0) continue;

                bool allowed = false;
                if (auto pit = perm_cache.find(*obj_id); pit != perm_cache.end()) {
                    allowed = pit->second;
                } else {
                    const snowflake_id_t target_sid = store.make_id(acl_entity_type, *obj_id);
                    if (acl_user_sid != 0) {
                        auto perr = store.check_permission(
                            acl_user_sid, target_sid, "read_object", allowed, true);
                        if (!perr.ok()) {
                            if (perr.code() == CAT_INVALID_USER) {
                                allowed = false;
                            } else {
                                return perr;
                            }
                        }
                    }
                    if (!allowed && has_session_ticket) {
                        auto terr = store.check_ticket_access(
                            opts->session_ticket,
                            target_sid,
                            "read_object",
                            opts->user_name,
                            client_host);
                        if (terr.ok()) {
                            allowed = true;
                        }
                    }
                    perm_cache[*obj_id] = allowed;
                }
                if (!allowed) continue;

                std::vector<std::string> row_vals;
                row_vals.reserve(acl_plan.hidden_acl_col_idx);
                for (size_t c = 0; c < acl_plan.hidden_acl_col_idx; ++c) {
                    const auto sv = rbv.arr_try_get_str(*row_ofs, static_cast<uint32_t>(c));
                    row_vals.emplace_back(sv.value_or(""));
                }
                permitted_rows.push_back(std::move(row_vals));
            }
        }

        struct FinalRow {
            std::vector<std::string> cells;
            std::vector<std::string> sort_keys;
        };
        std::vector<FinalRow> final_rows;
        const size_t nproj = compiled.projections.size();

        if (acl_plan.need_post_agg) {
            std::unordered_map<std::string, std::vector<size_t>> groups_map;
            std::vector<std::string> group_order;

            for (size_t ri = 0; ri < permitted_rows.size(); ++ri) {
                std::string gk;
                for (size_t gcol : acl_plan.group_raw_cols) {
                    append_len_prefixed(
                        gk, gcol < permitted_rows[ri].size() ? std::string_view(permitted_rows[ri][gcol])
                                                             : std::string_view{});
                }
                auto [it, ins] = groups_map.try_emplace(gk);
                if (ins) group_order.push_back(gk);
                it->second.push_back(ri);
            }

            final_rows.reserve(group_order.size());
            for (const auto& gk : group_order) {
                const auto& part_indices = groups_map[gk];
                std::vector<std::string> agg_proj(nproj);

                for (size_t i = 0; i < nproj; ++i) {
                    const auto& p = compiled.projections[i];
                    if (p.agg == morphekvg::Query::AggOp::None) {
                        if (!part_indices.empty() && i < permitted_rows[part_indices[0]].size()) {
                            agg_proj[i] = permitted_rows[part_indices[0]][i];
                        }
                    } else if (p.agg == morphekvg::Query::AggOp::Count) {
                        int64_t cnt = 0;
                        if (p.distinct) {
                            std::unordered_set<std::string_view> dv;
                            for (size_t ri : part_indices) {
                                if (i < permitted_rows[ri].size() && !permitted_rows[ri][i].empty()) {
                                    dv.insert(permitted_rows[ri][i]);
                                }
                            }
                            cnt = static_cast<int64_t>(dv.size());
                        } else {
                            cnt = static_cast<int64_t>(part_indices.size());
                        }
                        agg_proj[i] = std::to_string(cnt);
                    } else {
                        auto acc = morphekvg::telos_abi::morphekvg_pushdown_agg_init();
                        for (size_t ri : part_indices) {
                            if (i >= permitted_rows[ri].size() || permitted_rows[ri][i].empty()) {
                                continue;
                            }
                            if (const auto d = try_parse_strict_double(permitted_rows[ri][i])) {
                                acc = morphekvg::telos_abi::morphekvg_pushdown_agg_add(acc, *d);
                            }
                        }
                        const double fin = morphekvg::telos_abi::morphekvg_pushdown_agg_finalize(
                            acc, static_cast<uint32_t>(p.agg));
                        agg_proj[i] = format_f64_string(fin);
                    }
                }

                FinalRow frow;
                frow.sort_keys.reserve(compiled.sorts.size());
                for (size_t si = 0; si < compiled.sorts.size(); ++si) {
                    if (acl_plan.sort_proj_indices[si] >= 0) {
                        const size_t pi = static_cast<size_t>(acl_plan.sort_proj_indices[si]);
                        frow.sort_keys.push_back(pi < agg_proj.size() ? agg_proj[pi] : std::string{});
                    } else if (!part_indices.empty()) {
                        const size_t rcol = acl_plan.sort_raw_cols[si];
                        const auto& first_row = permitted_rows[part_indices[0]];
                        frow.sort_keys.push_back(rcol < first_row.size() ? first_row[rcol] : std::string{});
                    } else {
                        frow.sort_keys.emplace_back();
                    }
                }
                frow.cells = assemble_output_row(compiled, agg_proj);
                final_rows.push_back(std::move(frow));
            }
        } else {
            final_rows.reserve(permitted_rows.size());
            for (auto& prow : permitted_rows) {
                if (prow.size() > nproj) {
                    prow.resize(nproj);
                }
                FinalRow frow;
                frow.cells = assemble_output_row(compiled, prow);
                final_rows.push_back(std::move(frow));
            }
        }

        // Apply DISTINCT after stripping hidden ID and assembling CONCAT/aggregates
        if (compiled.is_distinct && final_rows.size() > 1) {
            std::unordered_set<std::string> seen;
            std::vector<FinalRow> uniq;
            uniq.reserve(final_rows.size());
            for (auto& frow : final_rows) {
                std::string dk;
                for (const auto& c : frow.cells) {
                    append_len_prefixed(dk, c);
                }
                if (seen.insert(std::move(dk)).second) {
                    uniq.push_back(std::move(frow));
                }
            }
            final_rows = std::move(uniq);
        }

        // Apply ORDER BY in C++ when grouping/aggregation ran post-ACL
        if (acl_plan.need_post_agg && !compiled.sorts.empty() && final_rows.size() > 1) {
            std::stable_sort(final_rows.begin(), final_rows.end(),
                             [&](const FinalRow& a, const FinalRow& b) {
                                 for (size_t si = 0; si < compiled.sorts.size(); ++si) {
                                     const std::string_view ka =
                                         (si < a.sort_keys.size()) ? std::string_view(a.sort_keys[si])
                                                                   : std::string_view{};
                                     const std::string_view kb =
                                         (si < b.sort_keys.size()) ? std::string_view(b.sort_keys[si])
                                                                   : std::string_view{};
                                     const int cmp = compare_query_cells(ka, kb);
                                     if (cmp != 0) {
                                         return compiled.sorts[si].asc ? (cmp < 0) : (cmp > 0);
                                     }
                                 }
                                 return false;
                             });
        }

        // Apply OFFSET and LIMIT on the visible permitted rows
        const size_t ofs = compiled.offset.value_or(0);
        const size_t lim = compiled.limit.value_or(std::numeric_limits<size_t>::max());

        out_buf.clear();
        out_buf.init_object();
        const size_t out_rows = out_buf.set_arr(0, "rows"_hk);

        size_t emitted = 0;
        for (size_t i = ofs; i < final_rows.size() && emitted < lim; ++i, ++emitted) {
            const size_t out_row = out_buf.arr_append_arr(out_rows);
            for (const auto& c : final_rows[i].cells) {
                out_buf.arr_append_str(out_row, c);
            }
        }
        return SUCCESS();
    }

    // 7. Admin path: general post-CONCAT (zero-copy move when not needed!)
    if (compiled.needs_post_concat) {
        auto cerr = apply_post_concat(compiled, raw_out.view(), out_buf);
        if (!cerr.ok()) {
            return cerr;
        }
    } else {
        out_buf = std::move(raw_out);
    }

    if (use_cache && out_buf.size() <= kMaxCacheableResultBytes) {
        detail::tl_query_cache_put(impl.instance_id, impl.local_cluster(), gen, cache_key, out_buf);
    }
    return SUCCESS();
}

irods::error CatalogStore::execute_dendron_query(
    const dendron::AstModule& ast,
    const irods::experimental::genquery2::options* opts,
    morphe::Buffer& out_buf,
    const std::vector<uint64_t>& explicit_starts,
    std::string_view client_host) {
    compiler::CompiledQuery compiled;
    try {
        compiled = impl_->query_compiler.compile_select(ast, opts, explicit_starts);
    } catch (const std::invalid_argument& e) {
        return ERROR(CAT_INVALID_ARGUMENT, e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    }
    return execute_compiled_query_impl(*this, *impl_, compiled, opts, out_buf, client_host);
}

irods::error CatalogStore::execute_dendron_query_to_resultset(
    const dendron::AstModule& ast,
    ResultSet& out_rs,
    const irods::experimental::genquery2::options* opts,
    const std::vector<uint64_t>& explicit_starts,
    std::string_view client_host) {
    out_rs.clear();
    compiler::CompiledQuery compiled;
    try {
        compiled = impl_->query_compiler.compile_select(ast, opts, explicit_starts);
    } catch (const std::invalid_argument& e) {
        return ERROR(CAT_INVALID_ARGUMENT, e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    }

    morphe::Buffer buf;
    auto err = execute_compiled_query_impl(*this, *impl_, compiled, opts, buf, client_host);
    if (!err.ok()) {
        return err;
    }
    out_rs.bind_buffer(std::move(buf), std::move(compiled.output_columns));
    return SUCCESS();
}

} // namespace irods::morphekvg_catalog
