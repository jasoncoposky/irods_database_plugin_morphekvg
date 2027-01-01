#include "catalog_internal.hpp"

#include <unordered_set>

namespace irods::morphekvg_catalog {

using namespace morphe::literals;

namespace {

constexpr size_t kMaxCacheableResultBytes = 4u * 1024u * 1024u;

std::string build_query_cache_key(const compiler::CompiledQuery& compiled,
                                  const irods::experimental::genquery2::options* opts) {
    std::string key;
    const size_t env_sz = compiled.envelope.size();
    key.reserve(64 + compiled.seed.raw_key.size() + env_sz);
    key.append("env:");
    if (!compiled.seed.raw_key.empty()) {
        key.append(compiled.seed.raw_key);
    }
    key.push_back('\0');
    if (opts != nullptr && !opts->admin_mode && !opts->user_name.empty()) {
        key.append("u:");
        key.append(opts->user_name);
        key.push_back('#');
        key.append(opts->user_zone);
    } else {
        key.append("adm");
    }
    key.push_back('\0');
    if (env_sz > 0) {
        key.append(reinterpret_cast<const char*>(compiled.envelope.data()), env_sz);
    }
    return key;
}

void apply_post_concat(const compiler::CompiledQuery& compiled,
                       morphe::BufferView raw_bv,
                       morphe::Buffer& out_buf) {
    out_buf.clear();
    out_buf.init_object();
    const size_t out_rows = out_buf.set_arr(0, "rows"_hk);

    if (raw_bv.size() < morphe::config::node_size) {
        return;
    }
    const auto in_rows = raw_bv.try_get_arr(0, "rows"_hk);
    if (!in_rows) {
        return;
    }

    const uint32_t nrows = raw_bv.arr_size(*in_rows);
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
                const uint32_t len = static_cast<uint32_t>(c.size());
                dedup_key.append(reinterpret_cast<const char*>(&len), sizeof(len));
                dedup_key.append(c);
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
}

bool append_hidden_id_projection_to_envelope(const compiler::CompiledQuery& compiled,
                                             const std::vector<uint64_t>* resolved_nodes,
                                             std::string_view acl_entity,
                                             morphe::Buffer& out_env,
                                             size_t& out_hidden_col_idx) {
    // Build a modified CompiledQuery copy with an extra hidden `{acl_entity, "id"}` projection,
    // without pagination (applied post-filter) and without compiled lens (so extra field is read).
    compiler::CompiledQuery mod = compiled;
    out_hidden_col_idx = mod.projections.size();
    mod.projections.push_back(compiler::ProjectionSpec{
        std::string(acl_entity), "id", morphekvg::Query::AggOp::None, false});
    mod.has_lens = false;
    mod.lens_l3.clear();
    mod.limit.reset();
    mod.offset.reset();

    if (resolved_nodes != nullptr) {
        mod.build_envelope_for_resolved_nodes(*resolved_nodes, out_env);
        return true;
    }

    // Re-serialize non-ExactKey envelope by copying fields via compiled.envelope or rebuilding
    // directly for the supported seed types.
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
    if (mod.is_distinct) {
        out_env.set_bool(0, "distinct"_hk, true);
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
    morphe::Buffer& out_buf) {
    // 1. Z3 / range unsatisfiability short-circuit -> 0 ZMQ RPCs!
    if (compiled.is_unsat) {
        detail::make_empty_rows_buffer(out_buf);
        return SUCCESS();
    }

    // 2. Thread-local query cache check (invalidated automatically on write_generation bump)
    const uint64_t gen = CatalogStore::get_write_generation();
    const std::string cache_key = build_query_cache_key(compiled, opts);
    if (auto cached = detail::tl_query_cache_get(
            impl.instance_id, impl.local_cluster(), gen, cache_key)) {
        out_buf = std::move(*cached);
        return SUCCESS();
    }

    // 3. Determine whether non-admin ACL filtering is required
    bool need_acl_post_filter = false;
    snowflake_id_t acl_user_sid = 0;
    EntityType acl_entity_type = EntityType::DataObject;
    std::string acl_entity_name;

    if (compiled.requires_acl_filter && opts != nullptr && !opts->admin_mode &&
        !opts->user_name.empty()) {
        int priv = 0;
        auto auth_err = store.check_auth(opts->user_name, opts->user_zone, priv);
        if (!auth_err.ok()) {
            detail::make_empty_rows_buffer(out_buf);
            return SUCCESS();
        }
        if (priv < LOCAL_PRIV_USER_AUTH) {
            acl_user_sid = store.resolve_user(opts->user_name, opts->user_zone);
            if (acl_user_sid == 0) {
                detail::make_empty_rows_buffer(out_buf);
                return SUCCESS();
            }
            bool has_data = (compiled.root_alias == "DataObject");
            bool has_coll = (compiled.root_alias == "Collection");
            for (const auto& st : compiled.steps) {
                if (st.as_alias == "DataObject") has_data = true;
                if (st.as_alias == "Collection") has_coll = true;
            }
            if (has_data) {
                acl_entity_type = EntityType::DataObject;
                acl_entity_name = "DataObject";
                need_acl_post_filter = !compiled.has_aggregates && compiled.groups.empty();
            } else if (has_coll) {
                acl_entity_type = EntityType::Collection;
                acl_entity_name = "Collection";
                need_acl_post_filter = !compiled.has_aggregates && compiled.groups.empty();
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
            detail::tl_query_cache_put(impl.instance_id, impl.local_cluster(), gen, cache_key, out_buf);
            return SUCCESS();
        }
        const auto sid = detail::parse_sid_value(*raw);
        if (!sid || *sid == 0) {
            detail::make_empty_rows_buffer(out_buf);
            detail::tl_query_cache_put(impl.instance_id, impl.local_cluster(), gen, cache_key, out_buf);
            return SUCCESS();
        }
        resolved_exact_nodes.push_back(*sid);
    }

    // 5. Execute DendronQuery RPC against morphekvg_server
    morphe::Buffer custom_env;
    morphe::BufferView env_view{};
    size_t hidden_acl_col_idx = 0;

    if (need_acl_post_filter) {
        if (append_hidden_id_projection_to_envelope(
                compiled,
                is_exact_seed ? &resolved_exact_nodes : nullptr,
                acl_entity_name,
                custom_env,
                hidden_acl_col_idx)) {
            env_view = custom_env.view();
        } else {
            need_acl_post_filter = false;
        }
    }

    if (!need_acl_post_filter) {
        if (is_exact_seed) {
            compiled.build_envelope_for_resolved_nodes(resolved_exact_nodes, custom_env);
            env_view = custom_env.view();
        } else {
            env_view = compiled.envelope.view();
        }
    }

    morphekvg::RpcStatus rpc_st = morphekvg::RpcStatus::InternalError;
    morphe::Buffer raw_out =
        impl.rpc_execute_dendron_query(impl.local_cluster(), env_view, &rpc_st);
    if (rpc_st != morphekvg::RpcStatus::Ok) {
        return ERROR(SYS_LIBRARY_ERROR,
                     "DendronQuery RPC failed with status " +
                         std::to_string(static_cast<unsigned>(rpc_st)));
    }
    if (raw_out.size() < morphe::config::node_size) {
        detail::make_empty_rows_buffer(raw_out);
    }

    // 6. Optional non-admin ACL post-filter (strips hidden ID column and applies offset/limit)
    if (need_acl_post_filter) {
        morphe::Buffer filtered;
        filtered.init_object();
        const size_t f_rows = filtered.set_arr(0, "rows"_hk);

        const morphe::BufferView rbv = raw_out.view();
        if (const auto in_rows = rbv.try_get_arr(0, "rows"_hk)) {
            const uint32_t nrows = rbv.arr_size(*in_rows);
            std::unordered_map<uint64_t, bool> perm_cache;
            const size_t ofs = compiled.offset.value_or(0);
            const size_t lim = compiled.limit.value_or(std::numeric_limits<size_t>::max());
            size_t matched = 0;
            size_t emitted = 0;

            for (uint32_t r = 0; r < nrows; ++r) {
                if (emitted >= lim) break;
                const auto row_ofs = rbv.arr_try_get_arr(*in_rows, r);
                if (!row_ofs) continue;
                const auto id_sv =
                    rbv.arr_try_get_str(*row_ofs, static_cast<uint32_t>(hidden_acl_col_idx));
                const auto obj_id = id_sv ? detail::parse_u64_dec(*id_sv) : std::nullopt;
                if (!obj_id || *obj_id == 0) continue;

                bool allowed = false;
                if (auto pit = perm_cache.find(*obj_id); pit != perm_cache.end()) {
                    allowed = pit->second;
                } else {
                    const snowflake_id_t target_sid = store.make_id(acl_entity_type, *obj_id);
                    (void)store.check_permission(acl_user_sid, target_sid, "read_object", allowed, true);
                    perm_cache[*obj_id] = allowed;
                }
                if (!allowed) continue;

                if (matched++ < ofs) continue;

                const size_t out_row = filtered.arr_append_arr(f_rows);
                for (size_t c = 0; c < hidden_acl_col_idx; ++c) {
                    const auto sv = rbv.arr_try_get_str(*row_ofs, static_cast<uint32_t>(c));
                    filtered.arr_append_str(out_row, sv.value_or(""));
                }
                ++emitted;
            }
        }
        raw_out = std::move(filtered);
    }

    // 7. General post-CONCAT (zero-copy move when not needed!)
    if (compiled.needs_post_concat) {
        apply_post_concat(compiled, raw_out.view(), out_buf);
    } else {
        out_buf = std::move(raw_out);
    }

    if (out_buf.size() <= kMaxCacheableResultBytes) {
        detail::tl_query_cache_put(impl.instance_id, impl.local_cluster(), gen, cache_key, out_buf);
    }
    return SUCCESS();
}

irods::error CatalogStore::execute_dendron_query(
    const dendron::AstModule& ast,
    const irods::experimental::genquery2::options* opts,
    morphe::Buffer& out_buf,
    const std::vector<uint64_t>& explicit_starts) {
    compiler::CompiledQuery compiled;
    try {
        compiled = impl_->query_compiler.compile_select(ast, opts, explicit_starts);
    } catch (const std::invalid_argument& e) {
        return ERROR(CAT_INVALID_ARGUMENT, e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    }
    return execute_compiled_query_impl(*this, *impl_, compiled, opts, out_buf);
}

irods::error CatalogStore::execute_dendron_query_to_resultset(
    const dendron::AstModule& ast,
    ResultSet& out_rs,
    const irods::experimental::genquery2::options* opts,
    const std::vector<uint64_t>& explicit_starts) {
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
    auto err = execute_compiled_query_impl(*this, *impl_, compiled, opts, buf);
    if (!err.ok()) {
        return err;
    }
    out_rs.bind_buffer(std::move(buf), std::move(compiled.output_columns));
    return SUCCESS();
}

} // namespace irods::morphekvg_catalog
