#include "catalog_internal.hpp"

#include <cmath>
#include <unordered_set>

namespace irods::morphekvg_catalog {

using namespace morphe::literals;

namespace {

bool is_numeric_prop(std::string_view entity, std::string_view prop) noexcept {
    if (prop == "id" || prop == "cid" || prop == "pid" || prop == "did" || prop == "rid" ||
        prop == "rn" || prop == "sz" || prop == "mid" || prop == "uid" || prop == "oid" ||
        prop == "user_id" || prop == "ul" || prop == "uc" || prop == "wfc" || prop == "wfl" ||
        prop == "wbc" || prop == "wbl" || prop == "cpu" || prop == "mem" || prop == "swp" ||
        prop == "runq" || prop == "dsk" || prop == "neti" || prop == "neto" || prop == "lf" ||
        prop == "obj_cnt") {
        return true;
    }
    if (entity == "Resource" && prop == "st") return true;
    if (entity == "Quota" && (prop == "l" || prop == "o" || prop == "u")) return true;
    return false;
}

bool dml_like_match(std::string_view text, std::string_view pattern) {
    size_t ti = 0;
    size_t pi = 0;
    size_t star_p = std::string_view::npos;
    size_t star_t = 0;
    while (ti < text.size()) {
        if (pi < pattern.size() && (pattern[pi] == '_' || pattern[pi] == text[ti])) {
            ++ti;
            ++pi;
        } else if (pi < pattern.size() && pattern[pi] == '%') {
            star_p = pi++;
            star_t = ti;
        } else if (star_p != std::string_view::npos) {
            pi = star_p + 1;
            ti = ++star_t;
        } else {
            return false;
        }
    }
    while (pi < pattern.size() && pattern[pi] == '%') {
        ++pi;
    }
    return pi == pattern.size();
}

std::optional<std::string> read_prop_as_string(morphe::BufferView bv, std::string_view prop) {
    const morphe::HashedKey hk(prop);
    const morphe::ViewValue vv = bv.try_get_value(0, hk);
    switch (vv.type) {
        case morphe::Type::String:
            return std::string(vv.str);
        case morphe::Type::Int64:
            return std::to_string(vv.scalar.i64);
        case morphe::Type::Float64:
            return std::to_string(vv.scalar.f64);
        case morphe::Type::Bool:
            return vv.scalar.b ? "true" : "false";
        default:
            return std::nullopt;
    }
}

bool eval_dml_condition(morphe::BufferView bv,
                        std::string_view entity_type,
                        const compiler::DmlCondition& cond) {
    const auto cur_opt = read_prop_as_string(bv, cond.property);
    const bool present = cur_opt.has_value() && !cur_opt->empty();

    if (cond.op == "is_null") {
        return !present;
    }
    if (cond.op == "is_not_null") {
        return present;
    }
    if (!cur_opt.has_value()) {
        return false;
    }
    const std::string& cur = *cur_opt;

    if (cond.op == "in" || cond.op == "not in") {
        const bool found =
            std::find(cond.values.begin(), cond.values.end(), cur) != cond.values.end();
        return (cond.op == "in") ? found : !found;
    }
    if (cond.op == "like" || cond.op == "not like") {
        const bool m = dml_like_match(cur, cond.value);
        return (cond.op == "like") ? m : !m;
    }

    const bool numeric = is_numeric_prop(entity_type, cond.property);
    if (cond.op == "between" || cond.op == "not between") {
        bool in_range = false;
        if (numeric) {
            const auto v = try_parse_strict_double(cur);
            const auto lo = try_parse_strict_double(cond.value);
            const auto hi = try_parse_strict_double(cond.high_value);
            if (v && lo && hi) {
                in_range = (*v >= *lo && *v <= *hi);
            }
        } else {
            in_range = (cur >= cond.value && cur <= cond.high_value);
        }
        return (cond.op == "between") ? in_range : !in_range;
    }

    int cmp = 0;
    if (numeric) {
        const auto lhs_d = try_parse_strict_double(cur);
        const auto rhs_d = try_parse_strict_double(cond.value);
        if (lhs_d && rhs_d) {
            cmp = (*lhs_d < *rhs_d) ? -1 : (*lhs_d > *rhs_d ? 1 : 0);
        } else {
            cmp = cur.compare(cond.value);
        }
    } else {
        cmp = cur.compare(cond.value);
    }

    if (cond.op == "=") return cmp == 0;
    if (cond.op == "!=") return cmp != 0;
    if (cond.op == "<") return cmp < 0;
    if (cond.op == "<=") return cmp <= 0;
    if (cond.op == ">") return cmp > 0;
    if (cond.op == ">=") return cmp >= 0;
    return false;
}

bool eval_all_dml_conditions(morphe::BufferView bv,
                             std::string_view entity_type,
                             const std::vector<compiler::DmlCondition>& conds) {
    for (const auto& c : conds) {
        if (!eval_dml_condition(bv, entity_type, c)) {
            return false;
        }
    }
    return true;
}

std::string sequence_name_for_entity(std::string_view entity) {
    if (entity == "DataObject") return "data_id";
    if (entity == "Collection") return "coll_id";
    if (entity == "User" || entity == "Group") return "user_id";
    if (entity == "Resource") return "resc_id";
    if (entity == "Zone") return "zone_id";
    if (entity == "Metadata") return "meta_id";
    if (entity == "Rule") return "rule_exec_id";
    if (entity == "Ticket") return "ticket_id";
    if (entity == "Token") return "token_id";
    if (entity == "ServerLoad") return "server_load_id";
    return "generic_id";
}

void write_dml_prop(morphe::Buffer& buf,
                    std::string_view entity,
                    std::string_view prop,
                    std::string_view val) {
    const morphe::HashedKey hk(prop);
    if (is_numeric_prop(entity, prop)) {
        if (auto iv = detail::parse_i64_dec(val)) {
            buf.set_i64(0, hk, *iv);
            return;
        }
        if (auto fv = try_parse_strict_double(val)) {
            buf.set_f64(0, hk, *fv);
            return;
        }
    }
    buf.set_str(0, hk, val);
    if (entity == "Metadata" && prop == "v") {
        if (const auto num = try_parse_strict_double(val)) {
            buf.set_f64(0, "vn"_hk, *num);
        }
    }
}

struct StagedNode {
    snowflake_id_t sid = 0;
    std::string entity_type;
    morphe::Buffer buf;
};

struct BatchDmlState {
    morphekvg::MutationBatch batch;
    std::unordered_map<snowflake_id_t, StagedNode> staged;
    std::unordered_set<snowflake_id_t> deleted;
    std::unordered_map<snowflake_id_t, std::vector<snowflake_id_t>> staged_meta_owners;
    std::unordered_map<snowflake_id_t, std::vector<snowflake_id_t>> staged_owner_metas;
    size_t affected_rows = 0;
};

void index_entity_keys(morphekvg::MutationBatch& batch,
                       std::string_view entity,
                       snowflake_id_t sid,
                       morphe::BufferView bv,
                       bool add,
                       std::string_view local_zone) {
    const std::string hex = format_hex64(sid);
    auto put_or_del = [&](const std::string& k) {
        if (add) batch.put_raw(k, hex);
        else batch.del_raw(k);
    };

    put_or_del("idx:type:" + std::string(entity) + ":" + hex);

    const auto et_opt = parse_entity_type(entity);
    const auto id_v = bv.try_get_i64(0, "id"_hk);
    if (et_opt && id_v && *id_v > 0) {
        put_or_del(index_key_id(*et_opt, static_cast<uint64_t>(*id_v)));
    }

    if (entity == "DataObject") {
        const auto cn = bv.try_get_str(0, "pn"_hk).value_or("");
        const auto dn = bv.try_get_str(0, "n"_hk).value_or("");
        if (!cn.empty() && !dn.empty()) {
            put_or_del(index_key_data_path(cn, dn));
            put_or_del(index_key_data_parent_name(cn, dn));
        }
    } else if (entity == "Collection") {
        const auto name = bv.try_get_str(0, "n"_hk).value_or("");
        if (!name.empty()) {
            const std::string norm = detail::normalize_path(name);
            put_or_del(index_key_name(EntityType::Collection, norm));
            put_or_del(index_key_coll_path(norm));
            if (norm != "/") {
                const auto [p, leaf] = detail::split_parent_and_leaf(norm);
                put_or_del(detail::index_key_coll_parent_name(p, leaf));
            }
        }
    } else if (entity == "User" || entity == "Group") {
        const auto n = bv.try_get_str(0, "n"_hk).value_or("");
        const auto z = bv.try_get_str(0, "z"_hk).value_or(local_zone);
        const auto t = bv.try_get_str(0, "t"_hk).value_or("");
        const bool is_grp = (entity == "Group" || t == "rodsgroup");
        if (!n.empty()) {
            const std::string qual = std::string(n) + "#" + std::string(z);
            put_or_del(index_key_name(EntityType::User, qual));
            if (z == local_zone) put_or_del(index_key_name(EntityType::User, n));
            if (is_grp) {
                put_or_del(index_key_name(EntityType::Group, qual));
                if (z == local_zone) put_or_del(index_key_name(EntityType::Group, n));
                if (id_v && *id_v > 0) {
                    put_or_del(index_key_id(EntityType::Group, static_cast<uint64_t>(*id_v)));
                }
                put_or_del(index_key_type_entry(EntityType::Group, sid));
            }
        }
    } else if (entity == "Resource" || entity == "Zone" || entity == "Token") {
        if (const auto n = bv.try_get_str(0, "n"_hk); n && !n->empty() && et_opt) {
            put_or_del(index_key_name(*et_opt, *n));
            if (entity == "Token") {
                const auto ns = bv.try_get_str(0, "ns"_hk).value_or("");
                if (!ns.empty()) {
                    put_or_del("idx:Token:ns:" + std::string(ns) + ":" + std::string(*n));
                }
            }
        }
    } else if (entity == "Ticket") {
        if (const auto s = bv.try_get_str(0, "s"_hk); s && !s->empty()) {
            put_or_del(index_key_ticket_str(*s));
        }
    } else if (entity == "SpecificQuery") {
        if (const auto a = bv.try_get_str(0, "alias"_hk); a && !a->empty()) {
            put_or_del(index_key_name(EntityType::SpecificQuery, *a));
        }
    } else if (entity == "Metadata") {
        const auto a = bv.try_get_str(0, "a"_hk).value_or("");
        const auto v = bv.try_get_str(0, "v"_hk).value_or("");
        if (!a.empty()) {
            put_or_del(detail::index_key_avu_entry(a, v, sid));
        }
    } else if (entity == "GridConfig") {
        const auto ns = bv.try_get_str(0, "ns"_hk).value_or("");
        const auto opt = bv.try_get_str(0, "opt"_hk).value_or("");
        if (!opt.empty()) {
            const std::string k = ns.empty() ? std::string(opt) : (std::string(ns) + ":" + std::string(opt));
            put_or_del("idx:GridConfig:k:" + k);
        }
    }
}

irods::error resolve_avu_owner_types(CatalogImpl& impl,
                                     const BatchDmlState& state,
                                     const std::vector<snowflake_id_t>& owner_sids,
                                     std::unordered_map<snowflake_id_t, EntityType>& out_types) {
    static constexpr EntityType kAvuOwnerTypes[] = {
        EntityType::DataObject,
        EntityType::Collection,
        EntityType::User,
        EntityType::Resource,
        EntityType::Zone,
    };

    std::vector<snowflake_id_t> to_lookup;
    for (snowflake_id_t osid : owner_sids) {
        if (out_types.count(osid) > 0) continue;
        if (auto sit = state.staged.find(osid); sit != state.staged.end()) {
            if (auto et = detail::parse_avu_entity_type(sit->second.entity_type)) {
                out_types[osid] = (*et == EntityType::Group) ? EntityType::User : *et;
                continue;
            }
        }
        to_lookup.push_back(osid);
    }

    if (to_lookup.empty()) {
        return SUCCESS();
    }

    std::vector<morphekvg::GraphReadOp> ops;
    ops.reserve(to_lookup.size() * 5);
    for (snowflake_id_t osid : to_lookup) {
        for (EntityType et : kAvuOwnerTypes) {
            ops.push_back({morphekvg::GraphReadKind::RawKey, 0, index_key_type_entry(et, osid),
                           -999999.0, 1});
        }
    }
    auto res_opt = impl.rpc_execute_multi_read(impl.local_cluster(), ops);
    if (!res_opt) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to resolve AVU owner entity types via MultiRead");
    }
    const auto& res = *res_opt;
    for (size_t i = 0; i < to_lookup.size(); ++i) {
        for (size_t t = 0; t < 5; ++t) {
            if (res[i * 5 + t].found) {
                out_types[to_lookup[i]] = kAvuOwnerTypes[t];
                break;
            }
        }
    }
    return SUCCESS();
}

irods::error collect_surviving_sibling_avus(
    CatalogImpl& impl,
    const BatchDmlState& state,
    snowflake_id_t owner_sid,
    const std::unordered_set<snowflake_id_t>& excluded_meta_sids,
    std::vector<avu>& out_remaining) {
    out_remaining.clear();
    auto attached_opt = detail::fetch_attached_avus(impl, owner_sid);
    if (!attached_opt) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to fetch sibling AVUs for owner");
    }

    std::unordered_set<snowflake_id_t> seen_meta;
    for (const auto& item : *attached_opt) {
        seen_meta.insert(item.meta_sid);
        if (excluded_meta_sids.count(item.meta_sid) > 0 || state.deleted.count(item.meta_sid) > 0) {
            continue;
        }
        if (auto sit = state.staged.find(item.meta_sid); sit != state.staged.end()) {
            out_remaining.push_back(deserialize_avu(sit->second.buf.view()));
        } else {
            out_remaining.push_back(item.data);
        }
    }

    // Also include any in-batch inserted Metadata attached to this owner
    if (auto oit = state.staged_owner_metas.find(owner_sid); oit != state.staged_owner_metas.end()) {
        for (snowflake_id_t msid : oit->second) {
            if (!seen_meta.insert(msid).second) continue;
            if (excluded_meta_sids.count(msid) > 0 || state.deleted.count(msid) > 0) continue;
            if (auto sit = state.staged.find(msid); sit != state.staged.end()) {
                out_remaining.push_back(deserialize_avu(sit->second.buf.view()));
            }
        }
    }
    return SUCCESS();
}

std::vector<snowflake_id_t> gather_meta_owners(CatalogImpl& impl,
                                               const BatchDmlState& state,
                                               snowflake_id_t meta_sid) {
    std::vector<snowflake_id_t> owners;
    std::unordered_set<snowflake_id_t> seen;
    for (uint64_t osid : impl.rpc_get_in_neighbors(impl.local_cluster(), meta_sid, "HAS_METADATA")) {
        if (osid != 0 && seen.insert(osid).second) {
            owners.push_back(osid);
        }
    }
    if (auto it = state.staged_meta_owners.find(meta_sid); it != state.staged_meta_owners.end()) {
        for (snowflake_id_t osid : it->second) {
            if (osid != 0 && seen.insert(osid).second) {
                owners.push_back(osid);
            }
        }
    }
    return owners;
}

irods::error stage_entity_cleanup_for_remove(CatalogImpl& impl,
                                             BatchDmlState& state,
                                             std::string_view entity_type,
                                             snowflake_id_t sid,
                                             morphe::BufferView bv) {
    auto clean_attached_metas_and_accesses =
        [&](EntityType owner_et,
            const std::vector<uint64_t>& meta_sids,
            const std::vector<uint64_t>& acc_sids,
            const std::vector<uint64_t>& repl_sids) -> irods::error {
        std::vector<morphekvg::GraphReadOp> sub_ops;
        sub_ops.reserve(repl_sids.size() + meta_sids.size() + acc_sids.size());
        for (uint64_t rsid : repl_sids) {
            sub_ops.push_back({morphekvg::GraphReadKind::OutNeighbors, rsid, "STORED_ON", -999999.0, 16});
        }
        for (uint64_t msid : meta_sids) {
            sub_ops.push_back({morphekvg::GraphReadKind::NodePayload, msid, "", -999999.0, 1});
        }
        for (uint64_t asid : acc_sids) {
            sub_ops.push_back({morphekvg::GraphReadKind::OutNeighbors, asid, "GRANTED_TO", -999999.0, 16});
        }
        std::vector<morphekvg::GraphReadResult> sub_res;
        if (!sub_ops.empty()) {
            auto sub_opt = impl.rpc_execute_multi_read(impl.local_cluster(), sub_ops);
            if (!sub_opt) {
                return ERROR(SYS_LIBRARY_ERROR, "Failed to read attached entities for DML REMOVE");
            }
            sub_res = std::move(*sub_opt);
        }

        size_t idx = 0;
        for (uint64_t rsid : repl_sids) {
            state.batch.del_edge(sid, "HAS_REPLICA", 1.0, rsid);
            for (uint64_t resc_sid : sub_res[idx].neighbors) {
                state.batch.del_edge(rsid, "STORED_ON", 1.0, resc_sid);
            }
            state.batch.del_node(rsid);
            state.batch.del_raw(index_key_type_entry(EntityType::Replica, rsid));
            state.deleted.insert(rsid);
            state.staged.erase(rsid);
            ++idx;
        }

        const std::string scope = avu_property_scope(owner_et);
        for (uint64_t msid : meta_sids) {
            state.batch.del_edge(sid, "HAS_METADATA", 1.0, msid);
            state.batch.del_node(msid);
            state.batch.del_raw(index_key_type_entry(EntityType::Metadata, msid));
            if (sub_res[idx].found && !sub_res[idx].bytes.empty()) {
                if (auto mb = detail::make_validated_buffer(sub_res[idx].bytes)) {
                    const avu a = deserialize_avu(mb->view());
                    if (a.id != 0) state.batch.del_raw(index_key_id(EntityType::Metadata, a.id));
                    state.batch.del_raw(detail::index_key_avu_entry(a.attribute, a.value, msid));
                    detail::append_avu_pidx_dels(
                        state.batch, scope, a.attribute, a.value, a.units, sid);
                }
            }
            state.deleted.insert(msid);
            state.staged.erase(msid);
            ++idx;
        }

        for (uint64_t asid : acc_sids) {
            state.batch.del_edge(sid, "HAS_ACCESS", 1.0, asid);
            for (uint64_t usid : sub_res[idx].neighbors) {
                state.batch.del_edge(asid, "GRANTED_TO", 1.0, usid);
            }
            state.batch.del_node(asid);
            state.batch.del_raw(index_key_type_entry(EntityType::Access, asid));
            state.deleted.insert(asid);
            state.staged.erase(asid);
            ++idx;
        }
        return SUCCESS();
    };

    if (entity_type == "DataObject") {
        std::vector<morphekvg::GraphReadOp> ops = {
            {morphekvg::GraphReadKind::OutNeighbors, sid, "IN_COLLECTION", -999999.0, 16},
            {morphekvg::GraphReadKind::OutNeighbors, sid, "HAS_REPLICA", -999999.0, 1000},
            {morphekvg::GraphReadKind::OutNeighbors, sid, "HAS_METADATA", -999999.0, 10000},
            {morphekvg::GraphReadKind::OutNeighbors, sid, "HAS_ACCESS", -999999.0, 10000},
            {morphekvg::GraphReadKind::InNeighbors, sid, "FOR_OBJECT", -999999.0, 1000},
        };
        auto res_opt = impl.rpc_execute_multi_read(impl.local_cluster(), ops);
        if (!res_opt) {
            return ERROR(SYS_LIBRARY_ERROR, "Failed to read DataObject edges for DML REMOVE");
        }
        const auto& res = *res_opt;
        for (uint64_t csid : res[0].neighbors) state.batch.del_edge(sid, "IN_COLLECTION", 1.0, csid);
        for (uint64_t tsid : res[4].neighbors) state.batch.del_edge(tsid, "FOR_OBJECT", 1.0, sid);
        return clean_attached_metas_and_accesses(
            EntityType::DataObject, res[2].neighbors, res[3].neighbors, res[1].neighbors);
    }

    if (entity_type == "Replica") {
        std::vector<morphekvg::GraphReadOp> ops = {
            {morphekvg::GraphReadKind::InNeighbors, sid, "HAS_REPLICA", -999999.0, 16},
            {morphekvg::GraphReadKind::OutNeighbors, sid, "STORED_ON", -999999.0, 16},
        };
        auto res_opt = impl.rpc_execute_multi_read(impl.local_cluster(), ops);
        if (!res_opt) {
            return ERROR(SYS_LIBRARY_ERROR, "Failed to read Replica edges for DML REMOVE");
        }
        const auto& res = *res_opt;
        for (uint64_t dsid : res[0].neighbors) state.batch.del_edge(dsid, "HAS_REPLICA", 1.0, sid);
        for (uint64_t rsid : res[1].neighbors) state.batch.del_edge(sid, "STORED_ON", 1.0, rsid);
        return SUCCESS();
    }

    if (entity_type == "Collection") {
        std::vector<morphekvg::GraphReadOp> ops = {
            {morphekvg::GraphReadKind::OutNeighbors, sid, "CHILD_OF", -999999.0, 16},
            {morphekvg::GraphReadKind::OutNeighbors, sid, "PARENT_OF", -999999.0, 10000},
            {morphekvg::GraphReadKind::OutNeighbors, sid, "HAS_METADATA", -999999.0, 10000},
            {morphekvg::GraphReadKind::OutNeighbors, sid, "HAS_ACCESS", -999999.0, 10000},
            {morphekvg::GraphReadKind::InNeighbors, sid, "HAS_ROOT_COLL", -999999.0, 16},
            {morphekvg::GraphReadKind::InNeighbors, sid, "IN_COLLECTION", -999999.0, 10000},
            {morphekvg::GraphReadKind::InNeighbors, sid, "FOR_OBJECT", -999999.0, 1000},
        };
        auto res_opt = impl.rpc_execute_multi_read(impl.local_cluster(), ops);
        if (!res_opt) {
            return ERROR(SYS_LIBRARY_ERROR, "Failed to read Collection edges for DML REMOVE");
        }
        const auto& res = *res_opt;
        for (uint64_t psid : res[0].neighbors) {
            state.batch.del_edge(sid, "CHILD_OF", 1.0, psid);
            state.batch.del_edge(psid, "PARENT_OF", 1.0, sid);
        }
        for (uint64_t chsid : res[1].neighbors) {
            state.batch.del_edge(sid, "PARENT_OF", 1.0, chsid);
            state.batch.del_edge(chsid, "CHILD_OF", 1.0, sid);
        }
        for (uint64_t zsid : res[4].neighbors) state.batch.del_edge(zsid, "HAS_ROOT_COLL", 1.0, sid);
        for (uint64_t dsid : res[5].neighbors) state.batch.del_edge(dsid, "IN_COLLECTION", 1.0, sid);
        for (uint64_t tsid : res[6].neighbors) state.batch.del_edge(tsid, "FOR_OBJECT", 1.0, sid);
        if (const auto cname = bv.try_get_str(0, "n"_hk); cname && !cname->empty()) {
            state.batch.del_raw("lquota:" + detail::normalize_path(*cname));
        }
        return clean_attached_metas_and_accesses(
            EntityType::Collection, res[2].neighbors, res[3].neighbors, {});
    }

    if (entity_type == "User" || entity_type == "Group") {
        std::vector<morphekvg::GraphReadOp> ops = {
            {morphekvg::GraphReadKind::OutNeighbors, sid, "MEMBER_OF", -999999.0, 1000},
            {morphekvg::GraphReadKind::InNeighbors, sid, "MEMBER_OF", -999999.0, 10000},
            {morphekvg::GraphReadKind::InNeighbors, sid, "HAS_USER", -999999.0, 16},
            {morphekvg::GraphReadKind::OutNeighbors, sid, "HAS_METADATA", -999999.0, 10000},
            {morphekvg::GraphReadKind::InNeighbors, sid, "GRANTED_TO", -999999.0, 10000},
            {morphekvg::GraphReadKind::InNeighbors, sid, "OWNED_BY", -999999.0, 10000},
            {morphekvg::GraphReadKind::InNeighbors, sid, "LIMITS", -999999.0, 1000},
        };
        auto res_opt = impl.rpc_execute_multi_read(impl.local_cluster(), ops);
        if (!res_opt) {
            return ERROR(SYS_LIBRARY_ERROR, "Failed to read User/Group edges for DML REMOVE");
        }
        const auto& res = *res_opt;
        for (uint64_t gsid : res[0].neighbors) state.batch.del_edge(sid, "MEMBER_OF", 1.0, gsid);
        for (uint64_t msid : res[1].neighbors) state.batch.del_edge(msid, "MEMBER_OF", 1.0, sid);
        for (uint64_t zsid : res[2].neighbors) state.batch.del_edge(zsid, "HAS_USER", 1.0, sid);
        for (uint64_t asid : res[4].neighbors) state.batch.del_edge(asid, "GRANTED_TO", 1.0, sid);
        for (uint64_t osid : res[5].neighbors) state.batch.del_edge(osid, "OWNED_BY", 1.0, sid);
        for (uint64_t qsid : res[6].neighbors) state.batch.del_edge(qsid, "LIMITS", 1.0, sid);
        const std::string hex = format_hex64(sid);
        state.batch.del_raw("auth:pw:" + hex);
        state.batch.del_raw("auth:tpw:" + hex);
        return clean_attached_metas_and_accesses(EntityType::User, res[3].neighbors, {}, {});
    }

    if (entity_type == "Resource") {
        std::vector<morphekvg::GraphReadOp> ops = {
            {morphekvg::GraphReadKind::OutNeighbors, sid, "CHILD_OF", -999999.0, 16},
            {morphekvg::GraphReadKind::OutNeighbors, sid, "PARENT_OF", -999999.0, 1000},
            {morphekvg::GraphReadKind::InNeighbors, sid, "HAS_RESC", -999999.0, 16},
            {morphekvg::GraphReadKind::OutNeighbors, sid, "HAS_METADATA", -999999.0, 10000},
            {morphekvg::GraphReadKind::OutNeighbors, sid, "HAS_ACCESS", -999999.0, 10000},
            {morphekvg::GraphReadKind::InNeighbors, sid, "STORED_ON", -999999.0, 10000},
            {morphekvg::GraphReadKind::InNeighbors, sid, "ON_RESC", -999999.0, 1000},
        };
        auto res_opt = impl.rpc_execute_multi_read(impl.local_cluster(), ops);
        if (!res_opt) {
            return ERROR(SYS_LIBRARY_ERROR, "Failed to read Resource edges for DML REMOVE");
        }
        const auto& res = *res_opt;
        for (uint64_t psid : res[0].neighbors) {
            state.batch.del_edge(sid, "CHILD_OF", 1.0, psid);
            state.batch.del_edge(psid, "PARENT_OF", 1.0, sid);
        }
        for (uint64_t chsid : res[1].neighbors) {
            state.batch.del_edge(sid, "PARENT_OF", 1.0, chsid);
            state.batch.del_edge(chsid, "CHILD_OF", 1.0, sid);
        }
        for (uint64_t zsid : res[2].neighbors) state.batch.del_edge(zsid, "HAS_RESC", 1.0, sid);
        for (uint64_t rsid : res[5].neighbors) state.batch.del_edge(rsid, "STORED_ON", 1.0, sid);
        for (uint64_t qsid : res[6].neighbors) state.batch.del_edge(qsid, "ON_RESC", 1.0, sid);
        return clean_attached_metas_and_accesses(
            EntityType::Resource, res[3].neighbors, res[4].neighbors, {});
    }

    if (entity_type == "Zone") {
        std::vector<morphekvg::GraphReadOp> ops = {
            {morphekvg::GraphReadKind::OutNeighbors, sid, "HAS_USER", -999999.0, 10000},
            {morphekvg::GraphReadKind::OutNeighbors, sid, "HAS_RESC", -999999.0, 10000},
            {morphekvg::GraphReadKind::OutNeighbors, sid, "HAS_RULE", -999999.0, 10000},
            {morphekvg::GraphReadKind::OutNeighbors, sid, "HAS_ROOT_COLL", -999999.0, 1000},
            {morphekvg::GraphReadKind::OutNeighbors, sid, "HAS_METADATA", -999999.0, 10000},
            {morphekvg::GraphReadKind::OutNeighbors, sid, "HAS_ACCESS", -999999.0, 10000},
        };
        auto res_opt = impl.rpc_execute_multi_read(impl.local_cluster(), ops);
        if (!res_opt) {
            return ERROR(SYS_LIBRARY_ERROR, "Failed to read Zone edges for DML REMOVE");
        }
        const auto& res = *res_opt;
        for (uint64_t usid : res[0].neighbors) state.batch.del_edge(sid, "HAS_USER", 1.0, usid);
        for (uint64_t rsid : res[1].neighbors) state.batch.del_edge(sid, "HAS_RESC", 1.0, rsid);
        for (uint64_t rlsid : res[2].neighbors) state.batch.del_edge(sid, "HAS_RULE", 1.0, rlsid);
        for (uint64_t csid : res[3].neighbors) state.batch.del_edge(sid, "HAS_ROOT_COLL", 1.0, csid);
        return clean_attached_metas_and_accesses(
            EntityType::Zone, res[4].neighbors, res[5].neighbors, {});
    }

    if (entity_type == "Ticket") {
        std::vector<morphekvg::GraphReadOp> ops = {
            {morphekvg::GraphReadKind::OutNeighbors, sid, "FOR_OBJECT", -999999.0, 16},
            {morphekvg::GraphReadKind::OutNeighbors, sid, "OWNED_BY", -999999.0, 16},
        };
        auto res_opt = impl.rpc_execute_multi_read(impl.local_cluster(), ops);
        if (!res_opt) {
            return ERROR(SYS_LIBRARY_ERROR, "Failed to read Ticket edges for DML REMOVE");
        }
        const auto& res = *res_opt;
        for (uint64_t osid : res[0].neighbors) state.batch.del_edge(sid, "FOR_OBJECT", 1.0, osid);
        for (uint64_t usid : res[1].neighbors) state.batch.del_edge(sid, "OWNED_BY", 1.0, usid);
        state.batch.del_raw(detail::ticket_counter_uc_key(sid));
        state.batch.del_raw(detail::ticket_counter_wfc_key(sid));
        state.batch.del_raw(detail::ticket_counter_wbc_key(sid));
        impl.purge_ticket_session_files(sid);
        return SUCCESS();
    }

    if (entity_type == "Rule") {
        std::vector<morphekvg::GraphReadOp> ops = {
            {morphekvg::GraphReadKind::InNeighbors, sid, "HAS_RULE", -999999.0, 16},
            {morphekvg::GraphReadKind::OutNeighbors, sid, "OWNED_BY", -999999.0, 16},
        };
        auto res_opt = impl.rpc_execute_multi_read(impl.local_cluster(), ops);
        if (!res_opt) {
            return ERROR(SYS_LIBRARY_ERROR, "Failed to read Rule edges for DML REMOVE");
        }
        const auto& res = *res_opt;
        for (uint64_t zsid : res[0].neighbors) state.batch.del_edge(zsid, "HAS_RULE", 1.0, sid);
        for (uint64_t usid : res[1].neighbors) state.batch.del_edge(sid, "OWNED_BY", 1.0, usid);
        return SUCCESS();
    }

    if (entity_type == "Access") {
        std::vector<morphekvg::GraphReadOp> ops = {
            {morphekvg::GraphReadKind::InNeighbors, sid, "HAS_ACCESS", -999999.0, 16},
            {morphekvg::GraphReadKind::OutNeighbors, sid, "GRANTED_TO", -999999.0, 16},
        };
        auto res_opt = impl.rpc_execute_multi_read(impl.local_cluster(), ops);
        if (!res_opt) {
            return ERROR(SYS_LIBRARY_ERROR, "Failed to read Access edges for DML REMOVE");
        }
        const auto& res = *res_opt;
        for (uint64_t osid : res[0].neighbors) state.batch.del_edge(osid, "HAS_ACCESS", 1.0, sid);
        for (uint64_t usid : res[1].neighbors) state.batch.del_edge(sid, "GRANTED_TO", 1.0, usid);
        return SUCCESS();
    }

    if (entity_type == "Quota") {
        std::vector<morphekvg::GraphReadOp> ops = {
            {morphekvg::GraphReadKind::OutNeighbors, sid, "LIMITS", -999999.0, 16},
            {morphekvg::GraphReadKind::OutNeighbors, sid, "ON_RESC", -999999.0, 16},
        };
        auto res_opt = impl.rpc_execute_multi_read(impl.local_cluster(), ops);
        if (!res_opt) {
            return ERROR(SYS_LIBRARY_ERROR, "Failed to read Quota edges for DML REMOVE");
        }
        const auto& res = *res_opt;
        for (uint64_t usid : res[0].neighbors) state.batch.del_edge(sid, "LIMITS", 1.0, usid);
        for (uint64_t rsid : res[1].neighbors) state.batch.del_edge(sid, "ON_RESC", 1.0, rsid);
        return SUCCESS();
    }

    return SUCCESS();
}

std::optional<std::vector<std::pair<snowflake_id_t, morphe::Buffer>>> find_matching_dml_targets(
    CatalogStore& store,
    CatalogImpl& impl,
    const compiler::CompiledDmlPlan& plan,
    const BatchDmlState& state) {
    std::vector<snowflake_id_t> candidate_sids;
    std::unordered_set<snowflake_id_t> seen;

    auto add_cand = [&](snowflake_id_t s) {
        if (s != 0 && state.deleted.count(s) == 0 && seen.insert(s).second) {
            candidate_sids.push_back(s);
        }
    };

    // Fast path: check exact index condition (`id`, `n` (+ `z` for User/Group), `s`, `pn + n`)
    bool used_exact = false;
    const auto et_opt = parse_entity_type(plan.entity_type);
    if (et_opt.has_value()) {
        std::string eq_pn;
        std::string eq_n;
        std::string eq_z;
        for (const auto& c : plan.conditions) {
            if (c.op != "=") continue;
            if (c.property == "id") {
                add_cand(store.resolve_id_from_index(*et_opt, "id", c.value));
                used_exact = true;
                break;
            }
            if (c.property == "s" && plan.entity_type == "Ticket") {
                add_cand(store.resolve_id_from_index(EntityType::Ticket, "str", c.value));
                used_exact = true;
                break;
            }
            if (c.property == "n") eq_n = c.value;
            if (c.property == "pn") eq_pn = c.value;
            if (c.property == "z") eq_z = c.value;
        }
        if (!used_exact && plan.entity_type == "DataObject" && !eq_pn.empty() && !eq_n.empty()) {
            if (auto raw = impl.rpc_get_raw_key(impl.local_cluster(),
                                                index_key_data_path(eq_pn, eq_n))) {
                add_cand(detail::parse_sid_value(*raw).value_or(0));
            }
            used_exact = true;
        } else if (!used_exact && plan.entity_type == "Collection" && !eq_n.empty()) {
            add_cand(store.resolve_id_from_index(EntityType::Collection, "path",
                                                 detail::normalize_path(eq_n)));
            used_exact = true;
        } else if (!used_exact && (plan.entity_type == "User" || plan.entity_type == "Group")) {
            if (!eq_n.empty()) {
                if (eq_n.find('#') != std::string::npos) {
                    add_cand(store.resolve_user(eq_n, ""));
                    used_exact = true;
                } else if (!eq_z.empty()) {
                    add_cand(store.resolve_user(eq_n, eq_z));
                    used_exact = true;
                }
            }
        } else if (!used_exact && !eq_n.empty() &&
                   (plan.entity_type == "Resource" || plan.entity_type == "Zone" ||
                    plan.entity_type == "Token")) {
            add_cand(store.resolve_id_from_index(*et_opt, "n", eq_n));
            used_exact = true;
        }
    }

    // Also include any in-batch staged nodes of the same entity type
    for (const auto& [sid, st] : state.staged) {
        if (st.entity_type == plan.entity_type) {
            add_cand(sid);
        }
    }

    if (!used_exact) {
        const std::string pfx = "idx:type:" + plan.entity_type + ":";
        auto entries = impl.rpc_get_prefix_entries(impl.local_cluster(), pfx);
        for (const auto& [_, v] : entries) {
            if (auto sid = detail::parse_sid_value(v); sid && *sid != 0) {
                add_cand(*sid);
            }
        }
    }

    // Load payloads for candidates not already in `state.staged`
    std::vector<snowflake_id_t> to_fetch;
    for (snowflake_id_t sid : candidate_sids) {
        if (state.staged.find(sid) == state.staged.end()) {
            to_fetch.push_back(sid);
        }
    }
    std::unordered_map<snowflake_id_t, morphe::Buffer> fetched;
    if (!to_fetch.empty()) {
        std::vector<morphekvg::GraphReadOp> ops;
        ops.reserve(to_fetch.size());
        for (snowflake_id_t sid : to_fetch) {
            ops.push_back({morphekvg::GraphReadKind::NodePayload, sid, "", -999999.0, 1});
        }
        auto res_opt = impl.rpc_execute_multi_read(impl.local_cluster(), ops);
        if (!res_opt) {
            return std::nullopt;
        }
        const auto& res = *res_opt;
        for (size_t i = 0; i < to_fetch.size() && i < res.size(); ++i) {
            if (res[i].found && !res[i].bytes.empty()) {
                if (auto mb = detail::make_validated_buffer(res[i].bytes)) {
                    fetched.emplace(to_fetch[i], std::move(*mb));
                }
            }
        }
    }

    std::vector<std::pair<snowflake_id_t, morphe::Buffer>> matches;
    for (snowflake_id_t sid : candidate_sids) {
        morphe::Buffer buf;
        if (auto sit = state.staged.find(sid); sit != state.staged.end()) {
            buf = morphe::Buffer(sit->second.buf.data(), sit->second.buf.size());
        } else if (auto fit = fetched.find(sid); fit != fetched.end()) {
            buf = std::move(fit->second);
        } else {
            continue;
        }
        if (eval_all_dml_conditions(buf.view(), plan.entity_type, plan.conditions)) {
            matches.emplace_back(sid, std::move(buf));
        }
    }
    return matches;
}

irods::error stage_dml_plan(CatalogStore& store,
                            CatalogImpl& impl,
                            const compiler::CompiledDmlPlan& plan,
                            BatchDmlState& state) {
    const std::string now = detail::now_epoch_string();
    const std::string local_zone = impl.local_zone();

    if (plan.action == compiler::DmlAction::Insert) {
        morphe::Buffer buf;
        buf.init_object();
        for (const auto& [k, v] : plan.properties) {
            write_dml_prop(buf, plan.entity_type, k, v);
        }

        if (!buf.view().try_get_str(0, "ct"_hk).has_value()) {
            buf.set_str(0, "ct"_hk, now);
        }
        if (!buf.view().try_get_str(0, "mt"_hk).has_value()) {
            buf.set_str(0, "mt"_hk, now);
        }

        const auto et_opt = parse_entity_type(plan.entity_type);
        snowflake_id_t sid = 0;

        if (plan.entity_type == "Replica") {
            const uint64_t did = static_cast<uint64_t>(buf.view().try_get_i64(0, "did"_hk).value_or(0));
            const uint32_t rn = static_cast<uint32_t>(buf.view().try_get_i64(0, "rn"_hk).value_or(0));
            if (did == 0) {
                return ERROR(CAT_INVALID_ARGUMENT, "Replica INSERT requires DATA_ID");
            }
            sid = detail::make_replica_sid(impl.local_cluster(), did, rn);
            const snowflake_id_t data_sid = store.make_id(EntityType::DataObject, did);
            state.batch.add_edge(data_sid, "HAS_REPLICA", 1.0, sid);
            if (auto rid = buf.view().try_get_i64(0, "rid"_hk); rid && *rid > 0) {
                state.batch.add_edge(
                    sid, "STORED_ON", 1.0,
                    store.make_id(EntityType::Resource, static_cast<uint64_t>(*rid)));
            }
        } else if (plan.entity_type == "GridConfig") {
            const std::string ns(buf.view().try_get_str(0, "ns"_hk).value_or("default"));
            const std::string opt(buf.view().try_get_str(0, "opt"_hk).value_or(""));
            sid = detail::make_scoped_sid(impl.local_cluster(), "GridConfig", ns + ":" + opt);
        } else if (plan.entity_type == "SpecificQuery") {
            const std::string alias(buf.view().try_get_str(0, "alias"_hk).value_or(""));
            sid = make_snowflake_id_from_key(impl.local_cluster(), EntityType::SpecificQuery, alias);
        } else if (et_opt.has_value()) {
            uint64_t id = static_cast<uint64_t>(buf.view().try_get_i64(0, "id"_hk).value_or(0));
            if (id == 0) {
                auto err = store.get_next_sequence_value(sequence_name_for_entity(plan.entity_type), id);
                if (!err.ok()) return err;
                buf.set_i64(0, "id"_hk, static_cast<int64_t>(id));
            }
            sid = store.make_id(*et_opt, id);
        } else {
            uint64_t id = 0;
            auto err = store.get_next_sequence_value(sequence_name_for_entity(plan.entity_type), id);
            if (!err.ok()) return err;
            buf.set_i64(0, "id"_hk, static_cast<int64_t>(id));
            sid = detail::make_scoped_sid(impl.local_cluster(), plan.entity_type, std::to_string(id));
        }

        // Entity-specific denormalized fields & graph edges
        if (plan.entity_type == "DataObject") {
            std::string cn(buf.view().try_get_str(0, "pn"_hk).value_or(""));
            const std::string dn(buf.view().try_get_str(0, "n"_hk).value_or(""));
            const auto cid_opt = buf.view().try_get_i64(0, "cid"_hk);
            snowflake_id_t coll_sid = 0;
            if (!cn.empty()) {
                cn = detail::normalize_path(cn);
                buf.set_str(0, "pn"_hk, cn);
                coll_sid = store.resolve_id_from_index(EntityType::Collection, "path", cn);
            } else if (cid_opt && *cid_opt > 0) {
                coll_sid = store.make_id(EntityType::Collection, static_cast<uint64_t>(*cid_opt));
                if (auto cbuf = impl.rpc_get_node_payload(impl.local_cluster(), coll_sid)) {
                    cn.assign(cbuf->view().try_get_str(0, "n"_hk).value_or(""));
                    if (!cn.empty()) buf.set_str(0, "pn"_hk, cn);
                }
            }
            if (!cn.empty() && !dn.empty()) {
                buf.set_str(0, "fp"_hk, detail::normalize_join_path(cn, dn));
            }
            if (coll_sid != 0) {
                state.batch.add_edge(sid, "IN_COLLECTION", 1.0, coll_sid);
            }
        } else if (plan.entity_type == "Collection") {
            const std::string norm = detail::normalize_path(buf.view().try_get_str(0, "n"_hk).value_or(""));
            if (!norm.empty()) {
                buf.set_str(0, "n"_hk, norm);
                const auto [p, _] = detail::split_parent_and_leaf(norm);
                if (!buf.view().try_get_str(0, "pn"_hk).has_value() && norm != "/") {
                    buf.set_str(0, "pn"_hk, p);
                }
                if (norm != "/" && !p.empty()) {
                    const snowflake_id_t psid =
                        store.resolve_id_from_index(EntityType::Collection, "path", p);
                    if (psid != 0) {
                        state.batch.add_edge(sid, "CHILD_OF", 1.0, psid);
                        state.batch.add_edge(psid, "PARENT_OF", 1.0, sid);
                    }
                }
            }
        } else if (plan.entity_type == "User" || plan.entity_type == "Group") {
            if (!buf.view().try_get_str(0, "z"_hk).has_value()) {
                buf.set_str(0, "z"_hk, local_zone);
            }
            if (const snowflake_id_t zsid = store.get_zone_id(); zsid != 0) {
                state.batch.add_edge(zsid, "HAS_USER", 1.0, sid);
            }
        } else if (plan.entity_type == "Resource") {
            if (const snowflake_id_t zsid = store.get_zone_id(); zsid != 0) {
                state.batch.add_edge(zsid, "HAS_RESC", 1.0, sid);
            }
        } else if (plan.entity_type == "Metadata") {
            const auto a = buf.view().try_get_str(0, "a"_hk).value_or("");
            const auto v = buf.view().try_get_str(0, "v"_hk).value_or("");
            const auto u = buf.view().try_get_str(0, "u"_hk).value_or("");
            if (const auto oid = buf.view().try_get_i64(0, "oid"_hk); oid && *oid > 0) {
                const auto ot_str = buf.view().try_get_str(0, "ot"_hk).value_or("DataObject");
                const EntityType target_et =
                    detail::parse_avu_entity_type(ot_str).value_or(EntityType::DataObject);
                const snowflake_id_t target_sid =
                    store.make_id(target_et, static_cast<uint64_t>(*oid));
                state.batch.add_edge(target_sid, "HAS_METADATA", 1.0, sid);
                detail::append_avu_pidx_puts(
                    state.batch, avu_property_scope(target_et), a, v, u, target_sid);
                state.staged_meta_owners[sid].push_back(target_sid);
                state.staged_owner_metas[target_sid].push_back(sid);
            }
        }

        state.batch.put_node(sid, buf);
        index_entity_keys(state.batch, plan.entity_type, sid, buf.view(), true, local_zone);
        state.staged[sid] = StagedNode{sid, plan.entity_type, std::move(buf)};
        state.deleted.erase(sid);
        ++state.affected_rows;
        return SUCCESS();
    }

    auto matches_opt = find_matching_dml_targets(store, impl, plan, state);
    if (!matches_opt) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to locate matching targets for Dendron DML");
    }
    auto& matches = *matches_opt;

    if (plan.action == compiler::DmlAction::Update) {
        for (auto& [sid, buf] : matches) {
            const morphe::Buffer old_copy(buf.data(), buf.size());
            index_entity_keys(state.batch, plan.entity_type, sid, old_copy.view(), false, local_zone);

            if (plan.entity_type == "Metadata") {
                const avu old_avu = deserialize_avu(old_copy.view());
                avu updated = old_avu;
                for (const auto& [k, v] : plan.properties) {
                    if (k == "id") {
                        if (auto iv = detail::parse_u64_dec(v)) updated.id = *iv;
                    } else if (k == "a") {
                        updated.attribute = v;
                    } else if (k == "v") {
                        updated.value = v;
                    } else if (k == "u") {
                        updated.units = v;
                    } else if (k == "ct") {
                        updated.create_ts = v;
                    } else if (k == "mt") {
                        updated.modify_ts = v;
                    }
                }
                for (const auto& nk : plan.null_properties) {
                    if (nk == "a") updated.attribute.clear();
                    else if (nk == "v") updated.value.clear();
                    else if (nk == "u") updated.units.clear();
                    else if (nk == "ct") updated.create_ts.clear();
                    else if (nk == "mt") updated.modify_ts.clear();
                }
                updated.modify_ts = now;

                // Rebuild cleanly via serialize_avu so stale `vn` is dropped when `v` becomes non-numeric
                buf = serialize_avu(updated);
                if (auto oid = old_copy.view().try_get_i64(0, "oid"_hk)) {
                    buf.set_i64(0, "oid"_hk, *oid);
                }
                if (auto ot = old_copy.view().try_get_str(0, "ot"_hk)) {
                    buf.set_str(0, "ot"_hk, *ot);
                }

                // Atomically update PropertyIndex for every owner of this Metadata node
                const auto owners = gather_meta_owners(impl, state, sid);
                std::unordered_map<snowflake_id_t, EntityType> owner_types;
                auto terr = resolve_avu_owner_types(impl, state, owners, owner_types);
                if (!terr.ok()) return terr;

                const std::unordered_set<snowflake_id_t> excl = {sid};
                for (snowflake_id_t osid : owners) {
                    std::vector<avu> post_avus;
                    auto serr = collect_surviving_sibling_avus(impl, state, osid, excl, post_avus);
                    if (!serr.ok()) return serr;
                    post_avus.push_back(updated);

                    if (auto oit = owner_types.find(osid); oit != owner_types.end()) {
                        const std::string scope = avu_property_scope(oit->second);
                        detail::remove_pidx_if_unshared(state.batch, scope, osid, old_avu, post_avus);
                        detail::append_avu_pidx_puts(
                            state.batch, scope, updated.attribute, updated.value, updated.units, osid);
                    } else {
                        for (EntityType et : {EntityType::DataObject, EntityType::Collection,
                                              EntityType::User, EntityType::Resource, EntityType::Zone}) {
                            detail::remove_pidx_if_unshared(
                                state.batch, avu_property_scope(et), osid, old_avu, post_avus);
                        }
                    }
                }
            } else {
                for (const auto& [k, v] : plan.properties) {
                    write_dml_prop(buf, plan.entity_type, k, v);
                }
                for (const auto& nk : plan.null_properties) {
                    buf.set_str(0, morphe::HashedKey(nk), "");
                }
                buf.set_str(0, "mt"_hk, now);

                if (plan.entity_type == "DataObject") {
                    const auto cn = buf.view().try_get_str(0, "pn"_hk).value_or("");
                    const auto dn = buf.view().try_get_str(0, "n"_hk).value_or("");
                    if (!cn.empty() && !dn.empty()) {
                        buf.set_str(0, "fp"_hk, detail::normalize_join_path(cn, dn));
                    }
                }
            }

            state.batch.put_node(sid, buf);
            index_entity_keys(state.batch, plan.entity_type, sid, buf.view(), true, local_zone);
            state.staged[sid] = StagedNode{sid, plan.entity_type, std::move(buf)};
            ++state.affected_rows;
        }
        return SUCCESS();
    }

    if (plan.action == compiler::DmlAction::Remove) {
        std::unordered_set<snowflake_id_t> removing_set;
        removing_set.reserve(matches.size());
        for (const auto& [sid, _] : matches) {
            removing_set.insert(sid);
        }

        for (auto& [sid, buf] : matches) {
            if (plan.entity_type == "Metadata") {
                const avu old_avu = deserialize_avu(buf.view());
                const auto owners = gather_meta_owners(impl, state, sid);
                std::unordered_map<snowflake_id_t, EntityType> owner_types;
                auto terr = resolve_avu_owner_types(impl, state, owners, owner_types);
                if (!terr.ok()) return terr;

                for (snowflake_id_t osid : owners) {
                    state.batch.del_edge(osid, "HAS_METADATA", 1.0, sid);
                    std::vector<avu> remaining;
                    auto serr = collect_surviving_sibling_avus(impl, state, osid, removing_set, remaining);
                    if (!serr.ok()) return serr;

                    if (auto oit = owner_types.find(osid); oit != owner_types.end()) {
                        detail::remove_pidx_if_unshared(
                            state.batch, avu_property_scope(oit->second), osid, old_avu, remaining);
                    } else {
                        for (EntityType et : {EntityType::DataObject, EntityType::Collection,
                                              EntityType::User, EntityType::Resource, EntityType::Zone}) {
                            detail::remove_pidx_if_unshared(
                                state.batch, avu_property_scope(et), osid, old_avu, remaining);
                        }
                    }
                }
            } else {
                auto cerr = stage_entity_cleanup_for_remove(impl, state, plan.entity_type, sid, buf.view());
                if (!cerr.ok()) return cerr;
            }
            index_entity_keys(state.batch, plan.entity_type, sid, buf.view(), false, local_zone);
            state.batch.del_node(sid);
            state.staged.erase(sid);
            state.deleted.insert(sid);
            ++state.affected_rows;
        }
        return SUCCESS();
    }

    return ERROR(CAT_INVALID_ARGUMENT, "Unsupported DML action");
}

} // namespace

// ============================================================================
// Dendron DML Execution (Single Statement & Atomic Batch)
// ============================================================================

irods::error CatalogStore::execute_dendron_dml(const dendron::AstModule& ast,
                                               morphe::Buffer& out_buf) {
    compiler::CompiledDmlPlan plan;
    try {
        plan = impl_->query_compiler.compile_dml(ast);
    } catch (const std::invalid_argument& e) {
        return ERROR(CAT_INVALID_ARGUMENT, e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    }

    BatchDmlState state;
    auto err = stage_dml_plan(*this, *impl_, plan, state);
    if (!err.ok()) {
        return err;
    }

    if (!impl_->commit_batch(state.batch)) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to commit Dendron DML mutation batch");
    }

    out_buf.clear();
    out_buf.init_object();
    out_buf.set_i64(0, "affected_rows"_hk, static_cast<int64_t>(state.affected_rows));
    return SUCCESS();
}

irods::error CatalogStore::execute_dendron_dml_batch(const dendron::AstModule& ast) {
    std::vector<compiler::CompiledDmlPlan> plans;
    try {
        plans = impl_->query_compiler.compile_dml_batch(ast);
    } catch (const std::invalid_argument& e) {
        return ERROR(CAT_INVALID_ARGUMENT, e.what());
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    }

    if (plans.empty()) {
        return SUCCESS();
    }

    BatchDmlState state;
    for (const auto& plan : plans) {
        auto err = stage_dml_plan(*this, *impl_, plan, state);
        if (!err.ok()) {
            return err;
        }
    }

    // Commit the entire batch in ONE atomic RPC!
    if (!impl_->commit_batch(state.batch)) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to commit atomic Dendron DML batch");
    }
    return SUCCESS();
}

// ============================================================================
// Batched Recursive Subtree Delete (`irm -rf` fast path)
// ============================================================================

irods::error CatalogStore::delete_collection_subtree_batched(std::string_view coll_path,
                                                             size_t* out_deleted_objects,
                                                             size_t* out_deleted_collections) {
    if (out_deleted_objects) *out_deleted_objects = 0;
    if (out_deleted_collections) *out_deleted_collections = 0;

    const std::string norm = detail::normalize_path(coll_path);
    if (norm.empty() || norm == "/") {
        return ERROR(CAT_INVALID_ARGUMENT, "Refusing to recursively delete root or empty collection");
    }

    const snowflake_id_t root_coll_sid =
        resolve_id_from_index(EntityType::Collection, "path", norm);
    if (root_coll_sid == 0) {
        return ERROR(CAT_UNKNOWN_COLLECTION, "Collection not found: " + norm);
    }

    static constexpr size_t kSubtreeScanLimit = 100000;
    const std::string dir_pfx = norm + "/";
    size_t total_deleted_objects = 0;
    size_t total_deleted_collections = 0;
    bool root_deleted = false;

    // Loop prefix-scan waves until all descendants (even > 100k) and root are deleted!
    while (!root_deleted) {
        // Step 1: Bulk-list descendant collections & data objects via 1 MultiRead of 2 PrefixScans
        std::vector<morphekvg::GraphReadOp> list_ops(2);
        list_ops[0] = {morphekvg::GraphReadKind::PrefixScan, 0, "idx:Collection:path:" + dir_pfx,
                       -999999.0, kSubtreeScanLimit};
        list_ops[1] = {morphekvg::GraphReadKind::PrefixScan, 0, "idx:DataObject:pn:" + dir_pfx,
                       -999999.0, kSubtreeScanLimit};
        auto list_res_opt = impl_->rpc_execute_multi_read(impl_->local_cluster(), list_ops);
        if (!list_res_opt) {
            return ERROR(SYS_LIBRARY_ERROR, "Failed to list subtree entries via MultiRead");
        }
        const auto& list_res = *list_res_opt;

        const bool more_waves = (list_res[0].kv_entries.size() >= kSubtreeScanLimit ||
                                 list_res[1].kv_entries.size() >= kSubtreeScanLimit);

        std::vector<snowflake_id_t> coll_sids;
        std::unordered_set<snowflake_id_t> coll_seen;
        if (!more_waves) {
            coll_sids.push_back(root_coll_sid);
            coll_seen.insert(root_coll_sid);
        }
        for (const auto& [_, v] : list_res[0].kv_entries) {
            if (auto sid = detail::parse_sid_value(v);
                sid && *sid != 0 && *sid != root_coll_sid && coll_seen.insert(*sid).second) {
                coll_sids.push_back(*sid);
            }
        }

        std::vector<snowflake_id_t> data_sids;
        std::unordered_set<snowflake_id_t> data_seen;
        data_sids.reserve(list_res[1].kv_entries.size());
        for (const auto& [_, v] : list_res[1].kv_entries) {
            if (auto sid = detail::parse_sid_value(v); sid && *sid != 0 && data_seen.insert(*sid).second) {
                data_sids.push_back(*sid);
            }
        }

        if (coll_sids.empty() && data_sids.empty()) {
            if (more_waves) {
                return ERROR(SYS_LIBRARY_ERROR, "Subtree delete made no progress on prefix scan wave");
            }
            break;
        }

        // Step 2: Bulk multi-read all payloads and incident edges (including Ticket FOR_OBJECT!)
        std::vector<morphekvg::GraphReadOp> phase2_ops;
        phase2_ops.reserve(coll_sids.size() * 7 + data_sids.size() * 6);

        for (snowflake_id_t csid : coll_sids) {
            phase2_ops.push_back({morphekvg::GraphReadKind::NodePayload, csid, "", -999999.0, 1});
            phase2_ops.push_back({morphekvg::GraphReadKind::OutNeighbors, csid, "CHILD_OF", -999999.0, 16});
            phase2_ops.push_back({morphekvg::GraphReadKind::OutNeighbors, csid, "PARENT_OF", -999999.0, 10000});
            phase2_ops.push_back({morphekvg::GraphReadKind::OutNeighbors, csid, "HAS_METADATA", -999999.0, 10000});
            phase2_ops.push_back({morphekvg::GraphReadKind::OutNeighbors, csid, "HAS_ACCESS", -999999.0, 10000});
            phase2_ops.push_back({morphekvg::GraphReadKind::InNeighbors, csid, "HAS_ROOT_COLL", -999999.0, 16});
            phase2_ops.push_back({morphekvg::GraphReadKind::InNeighbors, csid, "FOR_OBJECT", -999999.0, 1000});
        }
        for (snowflake_id_t dsid : data_sids) {
            phase2_ops.push_back({morphekvg::GraphReadKind::NodePayload, dsid, "", -999999.0, 1});
            phase2_ops.push_back({morphekvg::GraphReadKind::OutNeighbors, dsid, "IN_COLLECTION", -999999.0, 16});
            phase2_ops.push_back({morphekvg::GraphReadKind::OutNeighbors, dsid, "HAS_REPLICA", -999999.0, 1000});
            phase2_ops.push_back({morphekvg::GraphReadKind::OutNeighbors, dsid, "HAS_METADATA", -999999.0, 10000});
            phase2_ops.push_back({morphekvg::GraphReadKind::OutNeighbors, dsid, "HAS_ACCESS", -999999.0, 10000});
            phase2_ops.push_back({morphekvg::GraphReadKind::InNeighbors, dsid, "FOR_OBJECT", -999999.0, 1000});
        }

        auto phase2_res_opt = impl_->rpc_execute_multi_read(impl_->local_cluster(), phase2_ops);
        if (!phase2_res_opt) {
            return ERROR(SYS_LIBRARY_ERROR, "Failed to read subtree payloads/edges via MultiRead");
        }
        const auto& phase2_res = *phase2_res_opt;

        struct MetaRef {
            snowflake_id_t owner_sid = 0;
            EntityType owner_type = EntityType::DataObject;
            snowflake_id_t meta_sid = 0;
        };
        struct AccessRef {
            snowflake_id_t owner_sid = 0;
            snowflake_id_t acc_sid = 0;
        };
        struct ReplicaRef {
            snowflake_id_t data_sid = 0;
            snowflake_id_t repl_sid = 0;
        };

        std::vector<MetaRef> all_metas;
        std::vector<AccessRef> all_accesses;
        std::vector<ReplicaRef> all_replicas;

        for (size_t i = 0; i < coll_sids.size(); ++i) {
            const size_t base = i * 7;
            for (uint64_t msid : phase2_res[base + 3].neighbors) {
                all_metas.push_back({coll_sids[i], EntityType::Collection, msid});
            }
            for (uint64_t asid : phase2_res[base + 4].neighbors) {
                all_accesses.push_back({coll_sids[i], asid});
            }
        }
        const size_t data_base_ofs = coll_sids.size() * 7;
        for (size_t i = 0; i < data_sids.size(); ++i) {
            const size_t base = data_base_ofs + i * 6;
            for (uint64_t rsid : phase2_res[base + 2].neighbors) {
                all_replicas.push_back({data_sids[i], rsid});
            }
            for (uint64_t msid : phase2_res[base + 3].neighbors) {
                all_metas.push_back({data_sids[i], EntityType::DataObject, msid});
            }
            for (uint64_t asid : phase2_res[base + 4].neighbors) {
                all_accesses.push_back({data_sids[i], asid});
            }
        }

        // Step 3: Bulk multi-read Replica STORED_ON, Metadata payloads, and Access GRANTED_TO
        std::vector<morphekvg::GraphReadOp> phase3_ops;
        phase3_ops.reserve(all_replicas.size() + all_metas.size() + all_accesses.size());
        for (const auto& rr : all_replicas) {
            phase3_ops.push_back({morphekvg::GraphReadKind::OutNeighbors, rr.repl_sid, "STORED_ON", -999999.0, 16});
        }
        for (const auto& mr : all_metas) {
            phase3_ops.push_back({morphekvg::GraphReadKind::NodePayload, mr.meta_sid, "", -999999.0, 1});
        }
        for (const auto& ar : all_accesses) {
            phase3_ops.push_back({morphekvg::GraphReadKind::OutNeighbors, ar.acc_sid, "GRANTED_TO", -999999.0, 16});
        }
        std::vector<morphekvg::GraphReadResult> phase3_res;
        if (!phase3_ops.empty()) {
            auto phase3_res_opt = impl_->rpc_execute_multi_read(impl_->local_cluster(), phase3_ops);
            if (!phase3_res_opt) {
                return ERROR(SYS_LIBRARY_ERROR, "Failed to read subtree secondary entities via MultiRead");
            }
            phase3_res = std::move(*phase3_res_opt);
        }

        // Step 4: Chunked atomic MutationBatch deletions (512 ops/batch)
        morphekvg::MutationBatch batch;
        auto maybe_flush = [&]() -> bool {
            return impl_->flush_if_chunk_full(batch, detail::kMutationBatchChunkSize);
        };

        // 4a. Replicas
        size_t p3_idx = 0;
        for (const auto& rr : all_replicas) {
            batch.del_edge(rr.data_sid, "HAS_REPLICA", 1.0, rr.repl_sid);
            for (uint64_t resc_sid : phase3_res[p3_idx].neighbors) {
                batch.del_edge(rr.repl_sid, "STORED_ON", 1.0, resc_sid);
            }
            batch.del_node(rr.repl_sid);
            batch.del_raw(index_key_type_entry(EntityType::Replica, rr.repl_sid));
            ++p3_idx;
            if (!maybe_flush()) return ERROR(SYS_LIBRARY_ERROR, "Failed flushing replica delete batch");
        }

        // 4b. Metadata nodes + secondary indexes + PropertyIndex keys
        for (const auto& mr : all_metas) {
            batch.del_edge(mr.owner_sid, "HAS_METADATA", 1.0, mr.meta_sid);
            batch.del_node(mr.meta_sid);
            batch.del_raw(index_key_type_entry(EntityType::Metadata, mr.meta_sid));
            if (phase3_res[p3_idx].found && !phase3_res[p3_idx].bytes.empty()) {
                if (auto mb = detail::make_validated_buffer(phase3_res[p3_idx].bytes)) {
                    const avu a = deserialize_avu(mb->view());
                    if (a.id != 0) batch.del_raw(index_key_id(EntityType::Metadata, a.id));
                    batch.del_raw(detail::index_key_avu_entry(a.attribute, a.value, mr.meta_sid));
                    detail::append_avu_pidx_dels(
                        batch, avu_property_scope(mr.owner_type), a.attribute, a.value, a.units, mr.owner_sid);
                }
            }
            ++p3_idx;
            if (!maybe_flush()) return ERROR(SYS_LIBRARY_ERROR, "Failed flushing metadata delete batch");
        }

        // 4c. Access nodes + edges
        for (const auto& ar : all_accesses) {
            batch.del_edge(ar.owner_sid, "HAS_ACCESS", 1.0, ar.acc_sid);
            for (uint64_t usid : phase3_res[p3_idx].neighbors) {
                batch.del_edge(ar.acc_sid, "GRANTED_TO", 1.0, usid);
            }
            batch.del_node(ar.acc_sid);
            batch.del_raw(index_key_type_entry(EntityType::Access, ar.acc_sid));
            ++p3_idx;
            if (!maybe_flush()) return ERROR(SYS_LIBRARY_ERROR, "Failed flushing access delete batch");
        }

        // 4d. DataObjects + Ticket FOR_OBJECT edges
        for (size_t i = 0; i < data_sids.size(); ++i) {
            const size_t base = data_base_ofs + i * 6;
            const snowflake_id_t dsid = data_sids[i];
            for (uint64_t csid : phase2_res[base + 1].neighbors) {
                batch.del_edge(dsid, "IN_COLLECTION", 1.0, csid);
            }
            for (uint64_t tsid : phase2_res[base + 5].neighbors) {
                batch.del_edge(tsid, "FOR_OBJECT", 1.0, dsid);
            }
            if (phase2_res[base].found && !phase2_res[base].bytes.empty()) {
                if (auto db = detail::make_validated_buffer(phase2_res[base].bytes)) {
                    const data_object d = deserialize_data_object(db->view());
                    if (d.id != 0) batch.del_raw(index_key_id(EntityType::DataObject, d.id));
                    if (!d.coll_name.empty() && !d.name.empty()) {
                        batch.del_raw(index_key_data_path(d.coll_name, d.name));
                        batch.del_raw(index_key_data_parent_name(d.coll_name, d.name));
                    }
                }
            }
            batch.del_node(dsid);
            batch.del_raw(index_key_type_entry(EntityType::DataObject, dsid));
            if (!maybe_flush()) return ERROR(SYS_LIBRARY_ERROR, "Failed flushing data object delete batch");
        }

        // 4e. Collections + Ticket FOR_OBJECT edges + lquota raw keys
        for (size_t i = 0; i < coll_sids.size(); ++i) {
            const size_t base = i * 7;
            const snowflake_id_t csid = coll_sids[i];
            for (uint64_t psid : phase2_res[base + 1].neighbors) {
                batch.del_edge(csid, "CHILD_OF", 1.0, psid);
                batch.del_edge(psid, "PARENT_OF", 1.0, csid);
            }
            for (uint64_t chsid : phase2_res[base + 2].neighbors) {
                batch.del_edge(csid, "PARENT_OF", 1.0, chsid);
                batch.del_edge(chsid, "CHILD_OF", 1.0, csid);
            }
            for (uint64_t zsid : phase2_res[base + 5].neighbors) {
                batch.del_edge(zsid, "HAS_ROOT_COLL", 1.0, csid);
            }
            for (uint64_t tsid : phase2_res[base + 6].neighbors) {
                batch.del_edge(tsid, "FOR_OBJECT", 1.0, csid);
            }
            if (phase2_res[base].found && !phase2_res[base].bytes.empty()) {
                if (auto cb = detail::make_validated_buffer(phase2_res[base].bytes)) {
                    const collection c = deserialize_collection(cb->view());
                    if (c.id != 0) batch.del_raw(index_key_id(EntityType::Collection, c.id));
                    if (!c.name.empty()) {
                        batch.del_raw(index_key_name(EntityType::Collection, c.name));
                        batch.del_raw(index_key_coll_path(c.name));
                        batch.del_raw("lquota:" + detail::normalize_path(c.name));
                        if (c.name != "/") {
                            const auto [p, leaf] = detail::split_parent_and_leaf(c.name);
                            batch.del_raw(detail::index_key_coll_parent_name(p, leaf));
                        }
                    }
                }
            }
            batch.del_node(csid);
            batch.del_raw(index_key_type_entry(EntityType::Collection, csid));
            if (!maybe_flush()) return ERROR(SYS_LIBRARY_ERROR, "Failed flushing collection delete batch");
        }

        if (!impl_->commit_batch(batch)) {
            return ERROR(SYS_LIBRARY_ERROR, "Failed committing subtree delete batch");
        }

        total_deleted_objects += data_sids.size();
        total_deleted_collections += coll_sids.size();
        if (!more_waves) {
            root_deleted = true;
        }
    }

    CatalogStore::bump_write_generation();
    if (out_deleted_objects) *out_deleted_objects = total_deleted_objects;
    if (out_deleted_collections) *out_deleted_collections = total_deleted_collections;
    return SUCCESS();
}

} // namespace irods::morphekvg_catalog
