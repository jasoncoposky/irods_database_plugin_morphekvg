#include "catalog_internal.hpp"

#include <cmath>
#include <set>

namespace irods::morphekvg_catalog {

using namespace morphe::literals;

namespace {

struct AttachedAvu {
    snowflake_id_t meta_sid = 0;
    avu data;
};

std::vector<AttachedAvu> fetch_attached_avus(CatalogImpl& impl, snowflake_id_t target_sid) {
    std::vector<AttachedAvu> out;
    const auto meta_sids = impl.rpc_get_neighbors(impl.local_cluster(), target_sid, "HAS_METADATA");
    if (meta_sids.empty()) {
        return out;
    }
    std::vector<morphekvg::GraphReadOp> ops;
    ops.reserve(meta_sids.size());
    for (uint64_t msid : meta_sids) {
        ops.push_back({morphekvg::GraphReadKind::NodePayload, msid, "", -999999.0, 1});
    }
    auto res = impl.rpc_execute_multi_read(impl.local_cluster(), ops);
    out.reserve(meta_sids.size());
    for (size_t i = 0; i < meta_sids.size(); ++i) {
        if (i < res.size() && res[i].found && !res[i].bytes.empty()) {
            morphe::Buffer mb(reinterpret_cast<const uint8_t*>(res[i].bytes.data()),
                              res[i].bytes.size());
            out.push_back(AttachedAvu{meta_sids[i], deserialize_avu(mb.view())});
        }
    }
    return out;
}

void remove_pidx_if_unshared(morphekvg::MutationBatch& batch,
                             std::string_view scope,
                             snowflake_id_t target_sid,
                             const avu& removed,
                             const std::vector<avu>& remaining) {
    if (scope.empty() || removed.attribute.empty() || target_sid == 0) {
        return;
    }
    const std::string entity_hex = format_hex64(target_sid);

    bool share_str = false;
    bool share_num = false;
    bool share_unit = false;

    const auto rem_num = try_parse_strict_double(removed.value);
    const std::string rem_num_hex =
        rem_num.has_value() ? morphekvg::PropertyIndex::encode_sortable_double(*rem_num) : std::string{};

    for (const auto& other : remaining) {
        if (other.attribute != removed.attribute) continue;
        if (other.value == removed.value) {
            share_str = true;
        }
        if (rem_num.has_value()) {
            if (const auto onum = try_parse_strict_double(other.value); onum.has_value()) {
                if (morphekvg::PropertyIndex::encode_sortable_double(*onum) == rem_num_hex) {
                    share_num = true;
                }
            }
        }
        if (!removed.units.empty() && other.units == removed.units) {
            share_unit = true;
        }
    }

    if (!share_str) {
        if (const std::string sk = detail::pidx_str_key(scope, removed.attribute, removed.value, entity_hex);
            !sk.empty()) {
            batch.del_raw(sk);
        }
    }
    if (rem_num.has_value() && !share_num) {
        if (const std::string nk = detail::pidx_num_key(scope, removed.attribute, *rem_num, entity_hex);
            !nk.empty()) {
            batch.del_raw(nk);
        }
    }
    if (!removed.units.empty() && !share_unit) {
        if (const std::string uk = detail::pidx_unit_key(scope, removed.attribute, removed.units, entity_hex);
            !uk.empty()) {
            batch.del_raw(uk);
        }
    }
}

bool sql_like_match(std::string_view text, std::string_view pattern) {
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

snowflake_id_t resolve_ticket_sid(CatalogStore& store,
                                  CatalogImpl& impl,
                                  std::string_view ticket_id_or_str) {
    if (ticket_id_or_str.empty()) return 0;
    if (auto raw = impl.rpc_get_raw_key(impl.local_cluster(), index_key_ticket_str(ticket_id_or_str));
        raw.has_value()) {
        if (auto sid = detail::parse_sid_value(*raw); sid && *sid != 0) {
            return *sid;
        }
    }
    return store.resolve_id_from_index(EntityType::Ticket, "id", ticket_id_or_str);
}

} // namespace

// ============================================================================
// AVU Metadata Operations (with Atomic MorpheKVG PropertyIndex Maintenance)
// ============================================================================

irods::error CatalogStore::add_avu_metadata(std::string_view type,
                                            std::string_view target_id,
                                            const avu& metadata) {
    if (metadata.attribute.empty()) {
        return ERROR(CAT_INVALID_ARGUMENT, "AVU attribute cannot be empty");
    }
    const auto et = detail::parse_avu_entity_type(type);
    if (!et.has_value()) {
        return ERROR(CAT_INVALID_ARGUMENT, "Unsupported AVU target type: " + std::string(type));
    }
    const snowflake_id_t target_sid = resolve_target_entity_sid(type, target_id);
    if (target_sid == 0) {
        return ERROR(CAT_NO_ROWS_FOUND, "AVU target entity not found: " + std::string(target_id));
    }

    const auto existing = fetch_attached_avus(*impl_, target_sid);
    for (const auto& item : existing) {
        if (item.data.attribute == metadata.attribute &&
            item.data.value == metadata.value &&
            item.data.units == metadata.units) {
            return ERROR(CATALOG_ALREADY_HAS_ITEM_BY_THAT_NAME,
                         "Duplicate AVU (" + metadata.attribute + ", " + metadata.value + ")");
        }
    }

    avu m = metadata;
    if (m.id == 0) {
        auto err = get_next_sequence_value("meta_id", m.id);
        if (!err.ok()) return err;
    }
    const std::string now = detail::now_epoch_string();
    if (m.create_ts.empty()) m.create_ts = now;
    if (m.modify_ts.empty()) m.modify_ts = now;

    const snowflake_id_t meta_sid = make_id(EntityType::Metadata, m.id);
    const std::string mhex = format_hex64(meta_sid);
    const std::string scope = avu_property_scope(*et);

    morphekvg::MutationBatch batch;
    batch.put_node(meta_sid, serialize_avu(m));
    batch.add_edge(target_sid, "HAS_METADATA", 1.0, meta_sid);
    batch.put_raw(index_key_id(EntityType::Metadata, m.id), mhex);
    batch.put_raw(index_key_type_entry(EntityType::Metadata, meta_sid), mhex);
    batch.put_raw(detail::index_key_avu_entry(m.attribute, m.value, meta_sid), mhex);
    detail::append_avu_pidx_puts(batch, scope, m.attribute, m.value, m.units, target_sid);

    if (!impl_->commit_batch(batch)) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to add AVU metadata");
    }
    return SUCCESS();
}

irods::error CatalogStore::delete_avu_metadata(std::string_view type,
                                               std::string_view target_id,
                                               const avu& metadata,
                                               int option) {
    const auto et = detail::parse_avu_entity_type(type);
    if (!et.has_value()) {
        return ERROR(CAT_INVALID_ARGUMENT, "Unsupported AVU target type: " + std::string(type));
    }
    const snowflake_id_t target_sid = resolve_target_entity_sid(type, target_id);
    if (target_sid == 0) {
        return ERROR(CAT_NO_ROWS_FOUND, "AVU target entity not found");
    }

    const auto existing = fetch_attached_avus(*impl_, target_sid);
    std::vector<AttachedAvu> to_remove;
    std::vector<avu> remaining;

    auto matches = [&](const avu& cur) -> bool {
        if (option != 0) {
            const bool a_ok = metadata.attribute.empty() || sql_like_match(cur.attribute, metadata.attribute);
            const bool v_ok = metadata.value.empty() || sql_like_match(cur.value, metadata.value);
            const bool u_ok = metadata.units.empty() || sql_like_match(cur.units, metadata.units);
            return a_ok && v_ok && u_ok;
        }
        return cur.attribute == metadata.attribute &&
               cur.value == metadata.value &&
               cur.units == metadata.units;
    };

    for (const auto& item : existing) {
        if (matches(item.data)) {
            to_remove.push_back(item);
        } else {
            remaining.push_back(item.data);
        }
    }

    if (to_remove.empty()) {
        return ERROR(CAT_NO_ROWS_FOUND, "Matching AVU not found");
    }

    const std::string scope = avu_property_scope(*et);
    morphekvg::MutationBatch batch;
    for (const auto& item : to_remove) {
        batch.del_edge(target_sid, "HAS_METADATA", 1.0, item.meta_sid);
        batch.del_node(item.meta_sid);
        if (item.data.id != 0) {
            batch.del_raw(index_key_id(EntityType::Metadata, item.data.id));
        }
        batch.del_raw(index_key_type_entry(EntityType::Metadata, item.meta_sid));
        batch.del_raw(detail::index_key_avu_entry(item.data.attribute, item.data.value, item.meta_sid));
        remove_pidx_if_unshared(batch, scope, target_sid, item.data, remaining);
    }

    if (!impl_->commit_batch(batch)) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to delete AVU metadata");
    }
    return SUCCESS();
}

irods::error CatalogStore::modify_avu_metadata(std::string_view type,
                                               std::string_view target_id,
                                               const avu& old_avu,
                                               const avu& new_avu) {
    if (new_avu.attribute.empty()) {
        return ERROR(CAT_INVALID_ARGUMENT, "New AVU attribute cannot be empty");
    }
    const auto et = detail::parse_avu_entity_type(type);
    if (!et.has_value()) {
        return ERROR(CAT_INVALID_ARGUMENT, "Unsupported AVU target type: " + std::string(type));
    }
    const snowflake_id_t target_sid = resolve_target_entity_sid(type, target_id);
    if (target_sid == 0) {
        return ERROR(CAT_NO_ROWS_FOUND, "AVU target entity not found");
    }

    const auto existing = fetch_attached_avus(*impl_, target_sid);
    const AttachedAvu* target_item = nullptr;
    std::vector<avu> others;
    others.reserve(existing.size());

    for (const auto& item : existing) {
        if (!target_item &&
            item.data.attribute == old_avu.attribute &&
            item.data.value == old_avu.value &&
            item.data.units == old_avu.units) {
            target_item = &item;
        } else {
            if (item.data.attribute == new_avu.attribute &&
                item.data.value == new_avu.value &&
                item.data.units == new_avu.units) {
                return ERROR(CATALOG_ALREADY_HAS_ITEM_BY_THAT_NAME, "Duplicate target AVU");
            }
            others.push_back(item.data);
        }
    }

    if (!target_item) {
        return ERROR(CAT_NO_ROWS_FOUND, "Original AVU not found for modification");
    }

    avu updated = target_item->data;
    updated.attribute = new_avu.attribute;
    updated.value = new_avu.value;
    updated.units = new_avu.units;
    updated.modify_ts = detail::now_epoch_string();

    // Include `updated` in `others` when checking which old PropertyIndex keys to delete
    std::vector<avu> post_avus = others;
    post_avus.push_back(updated);

    const std::string scope = avu_property_scope(*et);
    const std::string mhex = format_hex64(target_item->meta_sid);

    morphekvg::MutationBatch batch;
    batch.put_node(target_item->meta_sid, serialize_avu(updated));
    batch.del_raw(detail::index_key_avu_entry(target_item->data.attribute,
                                              target_item->data.value,
                                              target_item->meta_sid));
    batch.put_raw(detail::index_key_avu_entry(updated.attribute, updated.value, target_item->meta_sid),
                  mhex);

    remove_pidx_if_unshared(batch, scope, target_sid, target_item->data, post_avus);
    detail::append_avu_pidx_puts(
        batch, scope, updated.attribute, updated.value, updated.units, target_sid);

    if (!impl_->commit_batch(batch)) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to modify AVU metadata");
    }
    return SUCCESS();
}

irods::error CatalogStore::set_avu_metadata(std::string_view type,
                                            std::string_view target_id,
                                            const avu& metadata) {
    if (metadata.attribute.empty()) {
        return ERROR(CAT_INVALID_ARGUMENT, "AVU attribute cannot be empty");
    }
    const auto et = detail::parse_avu_entity_type(type);
    if (!et.has_value()) {
        return ERROR(CAT_INVALID_ARGUMENT, "Unsupported AVU target type");
    }
    const snowflake_id_t target_sid = resolve_target_entity_sid(type, target_id);
    if (target_sid == 0) {
        return ERROR(CAT_NO_ROWS_FOUND, "AVU target entity not found");
    }

    const auto existing = fetch_attached_avus(*impl_, target_sid);
    std::vector<AttachedAvu> to_remove;
    std::vector<avu> remaining;
    for (const auto& item : existing) {
        if (item.data.attribute == metadata.attribute) {
            to_remove.push_back(item);
        } else {
            remaining.push_back(item.data);
        }
    }

    avu m = metadata;
    if (m.id == 0) {
        auto err = get_next_sequence_value("meta_id", m.id);
        if (!err.ok()) return err;
    }
    const std::string now = detail::now_epoch_string();
    if (m.create_ts.empty()) m.create_ts = now;
    if (m.modify_ts.empty()) m.modify_ts = now;

    remaining.push_back(m);

    const std::string scope = avu_property_scope(*et);
    const snowflake_id_t meta_sid = make_id(EntityType::Metadata, m.id);
    const std::string mhex = format_hex64(meta_sid);

    morphekvg::MutationBatch batch;
    for (const auto& item : to_remove) {
        batch.del_edge(target_sid, "HAS_METADATA", 1.0, item.meta_sid);
        batch.del_node(item.meta_sid);
        if (item.data.id != 0) batch.del_raw(index_key_id(EntityType::Metadata, item.data.id));
        batch.del_raw(index_key_type_entry(EntityType::Metadata, item.meta_sid));
        batch.del_raw(detail::index_key_avu_entry(item.data.attribute, item.data.value, item.meta_sid));
        remove_pidx_if_unshared(batch, scope, target_sid, item.data, remaining);
    }

    batch.put_node(meta_sid, serialize_avu(m));
    batch.add_edge(target_sid, "HAS_METADATA", 1.0, meta_sid);
    batch.put_raw(index_key_id(EntityType::Metadata, m.id), mhex);
    batch.put_raw(index_key_type_entry(EntityType::Metadata, meta_sid), mhex);
    batch.put_raw(detail::index_key_avu_entry(m.attribute, m.value, meta_sid), mhex);
    detail::append_avu_pidx_puts(batch, scope, m.attribute, m.value, m.units, target_sid);

    if (!impl_->commit_batch(batch)) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to set AVU metadata");
    }
    return SUCCESS();
}

irods::error CatalogStore::copy_avu_metadata(std::string_view src_type,
                                             std::string_view src_id,
                                             std::string_view dst_type,
                                             std::string_view dst_id) {
    const auto dst_et = detail::parse_avu_entity_type(dst_type);
    if (!dst_et.has_value()) {
        return ERROR(CAT_INVALID_ARGUMENT, "Unsupported destination AVU type");
    }
    const snowflake_id_t src_sid = resolve_target_entity_sid(src_type, src_id);
    const snowflake_id_t dst_sid = resolve_target_entity_sid(dst_type, dst_id);
    if (src_sid == 0 || dst_sid == 0) {
        return ERROR(CAT_NO_ROWS_FOUND, "Source or destination entity not found for AVU copy");
    }

    const auto src_avus = fetch_attached_avus(*impl_, src_sid);
    if (src_avus.empty()) {
        return SUCCESS();
    }
    const auto dst_avus = fetch_attached_avus(*impl_, dst_sid);
    const std::string dst_scope = avu_property_scope(*dst_et);
    const std::string now = detail::now_epoch_string();

    morphekvg::MutationBatch batch;
    for (const auto& item : src_avus) {
        bool dup = false;
        for (const auto& d : dst_avus) {
            if (d.data.attribute == item.data.attribute &&
                d.data.value == item.data.value &&
                d.data.units == item.data.units) {
                dup = true;
                break;
            }
        }
        if (dup) continue;

        avu m = item.data;
        m.id = 0;
        auto err = get_next_sequence_value("meta_id", m.id);
        if (!err.ok()) return err;
        m.create_ts = now;
        m.modify_ts = now;

        const snowflake_id_t meta_sid = make_id(EntityType::Metadata, m.id);
        const std::string mhex = format_hex64(meta_sid);

        batch.put_node(meta_sid, serialize_avu(m));
        batch.add_edge(dst_sid, "HAS_METADATA", 1.0, meta_sid);
        batch.put_raw(index_key_id(EntityType::Metadata, m.id), mhex);
        batch.put_raw(index_key_type_entry(EntityType::Metadata, meta_sid), mhex);
        batch.put_raw(detail::index_key_avu_entry(m.attribute, m.value, meta_sid), mhex);
        detail::append_avu_pidx_puts(batch, dst_scope, m.attribute, m.value, m.units, dst_sid);

        if (!impl_->flush_if_chunk_full(batch)) {
            return ERROR(SYS_LIBRARY_ERROR, "Failed to flush AVU copy batch");
        }
    }

    if (!impl_->commit_batch(batch)) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to copy AVU metadata");
    }
    CatalogStore::bump_write_generation();
    return SUCCESS();
}

irods::error CatalogStore::delete_unused_avus(size_t* out_deleted) {
    if (out_deleted) *out_deleted = 0;
    auto entries = impl_->rpc_get_prefix_entries(impl_->local_cluster(),
                                                 index_key_type_prefix(EntityType::Metadata));
    if (entries.empty()) {
        return SUCCESS();
    }

    std::vector<snowflake_id_t> meta_sids;
    meta_sids.reserve(entries.size());
    std::vector<morphekvg::GraphReadOp> ops;
    ops.reserve(entries.size() * 2);
    for (const auto& [_, v] : entries) {
        if (auto sid = detail::parse_sid_value(v); sid && *sid != 0) {
            meta_sids.push_back(*sid);
            ops.push_back({morphekvg::GraphReadKind::InNeighbors, *sid, "HAS_METADATA", -999999.0, 1});
            ops.push_back({morphekvg::GraphReadKind::NodePayload, *sid, "", -999999.0, 1});
        }
    }

    auto res = impl_->rpc_execute_multi_read(impl_->local_cluster(), ops);
    morphekvg::MutationBatch batch;
    size_t deleted = 0;

    for (size_t i = 0; i < meta_sids.size(); ++i) {
        const auto& in_r = res[i * 2];
        const auto& pay_r = res[i * 2 + 1];
        if (!in_r.neighbors.empty()) {
            continue;
        }
        const snowflake_id_t msid = meta_sids[i];
        batch.del_node(msid);
        batch.del_raw(index_key_type_entry(EntityType::Metadata, msid));
        if (pay_r.found && !pay_r.bytes.empty()) {
            morphe::Buffer mb(reinterpret_cast<const uint8_t*>(pay_r.bytes.data()), pay_r.bytes.size());
            const avu a = deserialize_avu(mb.view());
            if (a.id != 0) batch.del_raw(index_key_id(EntityType::Metadata, a.id));
            batch.del_raw(detail::index_key_avu_entry(a.attribute, a.value, msid));
        }
        ++deleted;
        if (!impl_->flush_if_chunk_full(batch)) {
            return ERROR(SYS_LIBRARY_ERROR, "Failed to flush unused AVU deletion");
        }
    }

    if (!impl_->commit_batch(batch)) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to commit unused AVU deletion");
    }
    if (deleted > 0) {
        CatalogStore::bump_write_generation();
    }
    if (out_deleted) *out_deleted = deleted;
    return SUCCESS();
}

// ============================================================================
// ACL Operations
// ============================================================================

irods::error CatalogStore::set_access(std::string_view user_name,
                                      std::string_view zone,
                                      std::string_view target_path,
                                      std::string_view level,
                                      bool recursive) {
    const std::string canon_level = detail::canonical_access_level(level);
    const std::string norm_path = detail::normalize_path(target_path);

    // Special iRODS `inherit` / `noinherit` mode on collections
    if (canon_level == "inherit" || canon_level == "noinherit") {
        snowflake_id_t tsid = 0;
        EntityType ttype = EntityType::Collection;
        auto err = resolve_path(norm_path, tsid, ttype);
        if (!err.ok()) return err;
        if (ttype != EntityType::Collection) {
            return ERROR(CAT_INVALID_ARGUMENT, "Inheritance applies only to collections");
        }
        auto cbuf = impl_->rpc_get_node_payload(impl_->local_cluster(), tsid);
        if (!cbuf) return ERROR(CAT_UNKNOWN_COLLECTION, "Collection payload missing");
        const coll_id_t cid = static_cast<coll_id_t>(cbuf->view().try_get_i64(0, "id"_hk).value_or(0));
        return modify_collection(cid, "inheritance", canon_level == "inherit" ? "1" : "0");
    }

    const snowflake_id_t user_sid = resolve_user(user_name, zone);
    if (user_sid == 0) {
        return ERROR(CAT_INVALID_USER, "User/group not found: " + std::string(user_name));
    }
    int64_t user_irods_id = 0;
    if (auto ubuf = impl_->rpc_get_node_payload(impl_->local_cluster(), user_sid)) {
        user_irods_id = ubuf->view().try_get_i64(0, "id"_hk).value_or(0);
    }

    snowflake_id_t root_sid = 0;
    EntityType root_type = EntityType::Collection;
    auto err = resolve_path(norm_path, root_sid, root_type);
    if (!err.ok()) return err;

    std::vector<snowflake_id_t> target_sids;
    target_sids.push_back(root_sid);

    if (recursive && root_type == EntityType::Collection) {
        const std::string pfx_tail = (norm_path == "/") ? "/" : (norm_path + "/");
        auto sub_colls = impl_->rpc_get_prefix_entries(impl_->local_cluster(),
                                                       "idx:Collection:path:" + pfx_tail);
        auto sub_datas = impl_->rpc_get_prefix_entries(impl_->local_cluster(),
                                                       "idx:DataObject:pn:" + pfx_tail);
        target_sids.reserve(1 + sub_colls.size() + sub_datas.size());
        for (const auto& [_, v] : sub_colls) {
            if (auto s = detail::parse_sid_value(v); s && *s != 0 && *s != root_sid) {
                target_sids.push_back(*s);
            }
        }
        for (const auto& [_, v] : sub_datas) {
            if (auto s = detail::parse_sid_value(v); s && *s != 0) {
                target_sids.push_back(*s);
            }
        }
    }

    // Fetch iRODS numeric IDs for targets in bulk so `oid` is accurate on Access nodes
    std::vector<int64_t> target_ids(target_sids.size(), 0);
    if (canon_level != "null") {
        std::vector<morphekvg::GraphReadOp> ops;
        ops.reserve(target_sids.size());
        for (snowflake_id_t tsid : target_sids) {
            ops.push_back({morphekvg::GraphReadKind::NodePayload, tsid, "", -999999.0, 1});
        }
        auto res = impl_->rpc_execute_multi_read(impl_->local_cluster(), ops);
        for (size_t i = 0; i < target_sids.size() && i < res.size(); ++i) {
            if (res[i].found && !res[i].bytes.empty()) {
                morphe::Buffer tb(reinterpret_cast<const uint8_t*>(res[i].bytes.data()),
                                  res[i].bytes.size());
                target_ids[i] = tb.view().try_get_i64(0, "id"_hk).value_or(0);
            }
        }
    }

    const std::string now = detail::now_epoch_string();
    morphekvg::MutationBatch batch;

    for (size_t i = 0; i < target_sids.size(); ++i) {
        const snowflake_id_t tsid = target_sids[i];
        const snowflake_id_t acc_sid =
            detail::make_access_sid(impl_->local_cluster(), tsid, user_sid);
        const std::string ahex = format_hex64(acc_sid);

        if (canon_level == "null") {
            batch.del_edge(tsid, "HAS_ACCESS", 1.0, acc_sid);
            batch.del_edge(acc_sid, "GRANTED_TO", 1.0, user_sid);
            batch.del_node(acc_sid);
            batch.del_raw(index_key_type_entry(EntityType::Access, acc_sid));
        } else {
            morphe::Buffer abuf;
            abuf.init_object();
            abuf.set_str(0, "l"_hk, canon_level);
            abuf.set_i64(0, "user_id"_hk, user_irods_id);
            abuf.set_i64(0, "oid"_hk, target_ids[i]);
            abuf.set_str(0, "t"_hk, "access_type");
            abuf.set_str(0, "mt"_hk, now);

            batch.put_node(acc_sid, abuf);
            batch.put_raw(index_key_type_entry(EntityType::Access, acc_sid), ahex);
            batch.add_edge(tsid, "HAS_ACCESS", 1.0, acc_sid);
            batch.add_edge(acc_sid, "GRANTED_TO", 1.0, user_sid);
        }

        if (!impl_->flush_if_chunk_full(batch)) {
            return ERROR(SYS_LIBRARY_ERROR, "Failed to flush ACL batch");
        }
    }

    if (!impl_->commit_batch(batch)) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to set ACL");
    }
    CatalogStore::bump_write_generation();
    return SUCCESS();
}

irods::error CatalogStore::check_permission(snowflake_id_t user_sid,
                                            snowflake_id_t target_sid,
                                            std::string_view level,
                                            bool& out_allowed,
                                            bool check_parents) {
    out_allowed = false;
    if (user_sid == 0 || target_sid == 0) {
        return ERROR(CAT_INVALID_ARGUMENT, "Invalid user or target SID");
    }

    // Load user payload and group memberships in 1 MultiRead
    std::vector<morphekvg::GraphReadOp> uops(2);
    uops[0] = {morphekvg::GraphReadKind::NodePayload, user_sid, "", -999999.0, 1};
    uops[1] = {morphekvg::GraphReadKind::OutNeighbors, user_sid, "MEMBER_OF", -999999.0, 256};
    auto ures = impl_->rpc_execute_multi_read(impl_->local_cluster(), uops);
    if (ures.empty() || !ures[0].found || ures[0].bytes.empty()) {
        return ERROR(CAT_INVALID_USER, "User not found");
    }
    {
        morphe::Buffer ub(reinterpret_cast<const uint8_t*>(ures[0].bytes.data()),
                          ures[0].bytes.size());
        const auto utype = ub.view().try_get_str(0, "t"_hk).value_or("");
        if (utype == "rodsadmin") {
            out_allowed = true;
            return SUCCESS();
        }
    }

    std::vector<snowflake_id_t> principals;
    principals.push_back(user_sid);
    if (ures.size() >= 2) {
        for (uint64_t gsid : ures[1].neighbors) {
            principals.push_back(gsid);
        }
    }

    const int required_rank = detail::access_level_rank(level);

    auto check_direct_on_target = [&](snowflake_id_t tsid) -> bool {
        std::vector<morphekvg::GraphReadOp> aops;
        aops.reserve(principals.size());
        for (snowflake_id_t psid : principals) {
            const snowflake_id_t acc_sid =
                detail::make_access_sid(impl_->local_cluster(), tsid, psid);
            aops.push_back({morphekvg::GraphReadKind::NodePayload, acc_sid, "", -999999.0, 1});
        }
        auto ares = impl_->rpc_execute_multi_read(impl_->local_cluster(), aops);
        for (const auto& r : ares) {
            if (!r.found || r.bytes.empty()) continue;
            morphe::Buffer ab(reinterpret_cast<const uint8_t*>(r.bytes.data()), r.bytes.size());
            const auto lvl = ab.view().try_get_str(0, "l"_hk).value_or("");
            if (detail::access_level_rank(lvl) >= required_rank) {
                return true;
            }
        }
        return false;
    };

    if (check_direct_on_target(target_sid)) {
        out_allowed = true;
        return SUCCESS();
    }

    if (!check_parents) {
        return SUCCESS();
    }

    // Walk up IN_COLLECTION (for DataObject) and CHILD_OF (for Collection) checking inherited ACLs
    snowflake_id_t cur = target_sid;
    std::unordered_set<snowflake_id_t> visited;
    visited.insert(cur);

    for (int depth = 0; depth < 64; ++depth) {
        std::vector<morphekvg::GraphReadOp> pops(2);
        pops[0] = {morphekvg::GraphReadKind::OutNeighbors, cur, "IN_COLLECTION", -999999.0, 4};
        pops[1] = {morphekvg::GraphReadKind::OutNeighbors, cur, "CHILD_OF", -999999.0, 4};
        auto pres = impl_->rpc_execute_multi_read(impl_->local_cluster(), pops);

        snowflake_id_t parent_sid = 0;
        if (!pres.empty() && !pres[0].neighbors.empty()) {
            parent_sid = pres[0].neighbors.front();
        } else if (pres.size() >= 2 && !pres[1].neighbors.empty()) {
            parent_sid = pres[1].neighbors.front();
        }
        if (parent_sid == 0 || !visited.insert(parent_sid).second) {
            break;
        }

        auto pbuf = impl_->rpc_get_node_payload(impl_->local_cluster(), parent_sid);
        if (!pbuf) break;
        const auto inh = pbuf->view().try_get_str(0, "inh"_hk).value_or("0");
        if (inh == "1") {
            if (check_direct_on_target(parent_sid)) {
                out_allowed = true;
                return SUCCESS();
            }
        }
        cur = parent_sid;
    }

    return SUCCESS();
}

irods::error CatalogStore::check_permission_to_modify_data_object(snowflake_id_t user_sid,
                                                                   snowflake_id_t target_sid,
                                                                   bool& out_allowed) {
    return check_permission(user_sid, target_sid, "modify_object", out_allowed, true);
}

irods::error CatalogStore::get_collection_acls(std::string_view coll_name,
                                               std::vector<AclEntry>& out_acls) {
    out_acls.clear();
    const std::string norm = detail::normalize_path(coll_name);
    const snowflake_id_t coll_sid = resolve_id_from_index(EntityType::Collection, "path", norm);
    if (coll_sid == 0) {
        return ERROR(CAT_UNKNOWN_COLLECTION, "Collection not found: " + norm);
    }

    const auto acc_sids = impl_->rpc_get_neighbors(impl_->local_cluster(), coll_sid, "HAS_ACCESS");
    if (acc_sids.empty()) {
        return SUCCESS();
    }

    std::vector<morphekvg::GraphReadOp> ops;
    ops.reserve(acc_sids.size() * 2);
    for (uint64_t asid : acc_sids) {
        ops.push_back({morphekvg::GraphReadKind::NodePayload, asid, "", -999999.0, 1});
        ops.push_back({morphekvg::GraphReadKind::OutNeighbors, asid, "GRANTED_TO", -999999.0, 4});
    }
    auto res = impl_->rpc_execute_multi_read(impl_->local_cluster(), ops);

    std::vector<std::pair<std::string, snowflake_id_t>> acc_users;
    std::vector<morphekvg::GraphReadOp> uops;
    for (size_t i = 0; i < acc_sids.size(); ++i) {
        const auto& pr = res[i * 2];
        const auto& ur = res[i * 2 + 1];
        if (!pr.found || pr.bytes.empty() || ur.neighbors.empty()) continue;
        morphe::Buffer ab(reinterpret_cast<const uint8_t*>(pr.bytes.data()), pr.bytes.size());
        const std::string lvl(ab.view().try_get_str(0, "l"_hk).value_or(""));
        const snowflake_id_t usid = ur.neighbors.front();
        acc_users.emplace_back(lvl, usid);
        uops.push_back({morphekvg::GraphReadKind::NodePayload, usid, "", -999999.0, 1});
    }

    auto ures = impl_->rpc_execute_multi_read(impl_->local_cluster(), uops);
    out_acls.reserve(acc_users.size());
    for (size_t i = 0; i < acc_users.size() && i < ures.size(); ++i) {
        if (!ures[i].found || ures[i].bytes.empty()) continue;
        morphe::Buffer ub(reinterpret_cast<const uint8_t*>(ures[i].bytes.data()), ures[i].bytes.size());
        const user u = deserialize_user(ub.view());
        out_acls.push_back(AclEntry{u.name, u.zone, acc_users[i].first, u.type});
    }
    return SUCCESS();
}

// ============================================================================
// Ticket Operations
// ============================================================================

irods::error CatalogStore::create_ticket(uint64_t ticket_id,
                                         std::string_view ticket_string,
                                         std::string_view ticket_type,
                                         snowflake_id_t target_sid,
                                         EntityType target_type,
                                         snowflake_id_t user_sid,
                                         std::string_view user_name,
                                         std::string_view target_path) {
    if (ticket_string.empty()) {
        return ERROR(CAT_INVALID_ARGUMENT, "Ticket string cannot be empty");
    }
    if (resolve_ticket_sid(*this, *impl_, ticket_string) != 0) {
        return ERROR(CATALOG_ALREADY_HAS_ITEM_BY_THAT_NAME,
                     "Ticket already exists: " + std::string(ticket_string));
    }
    if (ticket_id == 0) {
        auto err = get_next_sequence_value("ticket_id", ticket_id);
        if (!err.ok()) return err;
    }

    int64_t user_irods_id = 0;
    if (user_sid != 0) {
        if (auto ub = impl_->rpc_get_node_payload(impl_->local_cluster(), user_sid)) {
            user_irods_id = ub->view().try_get_i64(0, "id"_hk).value_or(0);
        }
    }
    int64_t obj_irods_id = 0;
    std::string resolved_path(target_path);
    if (target_sid != 0) {
        if (auto tb = impl_->rpc_get_node_payload(impl_->local_cluster(), target_sid)) {
            obj_irods_id = tb->view().try_get_i64(0, "id"_hk).value_or(0);
            if (resolved_path.empty()) {
                if (target_type == EntityType::DataObject) {
                    resolved_path.assign(tb->view().try_get_str(0, "fp"_hk).value_or(""));
                } else {
                    resolved_path.assign(tb->view().try_get_str(0, "n"_hk).value_or(""));
                }
            }
        }
    }

    const std::string now = detail::now_epoch_string();
    const snowflake_id_t sid = make_id(EntityType::Ticket, ticket_id);
    const std::string hex = format_hex64(sid);

    morphe::Buffer buf;
    buf.init_object();
    buf.set_i64(0, "id"_hk, static_cast<int64_t>(ticket_id));
    buf.set_str(0, "s"_hk, ticket_string);
    buf.set_str(0, "t"_hk, ticket_type.empty() ? "read" : ticket_type);
    buf.set_i64(0, "uid"_hk, user_irods_id);
    buf.set_i64(0, "oid"_hk, obj_irods_id);
    buf.set_str(0, "ot"_hk, target_type == EntityType::Collection ? "collection" : "data");
    buf.set_i64(0, "ul"_hk, 0);
    buf.set_i64(0, "uc"_hk, 0);
    buf.set_i64(0, "wfc"_hk, 0);
    buf.set_i64(0, "wfl"_hk, 10);
    buf.set_i64(0, "wbc"_hk, 0);
    buf.set_i64(0, "wbl"_hk, 0);
    buf.set_str(0, "ex"_hk, "");
    buf.set_str(0, "ct"_hk, now);
    buf.set_str(0, "mt"_hk, now);
    buf.set_str(0, "tp"_hk, resolved_path);
    buf.set_str(0, "un"_hk, user_name);
    buf.set_i64(0, "tsid"_hk, static_cast<int64_t>(target_sid));
    buf.set_i64(0, "usid"_hk, static_cast<int64_t>(user_sid));
    buf.set_str(0, "h"_hk, "");
    buf.set_str(0, "au"_hk, "");
    buf.set_str(0, "ag"_hk, "");

    morphekvg::MutationBatch batch;
    batch.put_node(sid, buf);
    batch.put_raw(index_key_id(EntityType::Ticket, ticket_id), hex);
    batch.put_raw(index_key_ticket_str(ticket_string), hex);
    batch.put_raw(index_key_type_entry(EntityType::Ticket, sid), hex);
    if (target_sid != 0) batch.add_edge(sid, "FOR_OBJECT", 1.0, target_sid);
    if (user_sid != 0) batch.add_edge(sid, "OWNED_BY", 1.0, user_sid);

    if (!impl_->commit_batch(batch)) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to create ticket");
    }
    return SUCCESS();
}

irods::error CatalogStore::delete_ticket(std::string_view ticket_string,
                                         std::string_view calling_user,
                                         bool is_admin) {
    const snowflake_id_t sid = resolve_ticket_sid(*this, *impl_, ticket_string);
    if (sid == 0) {
        return ERROR(CAT_TICKET_INVALID, "Ticket not found: " + std::string(ticket_string));
    }
    auto buf_opt = impl_->rpc_get_node_payload(impl_->local_cluster(), sid);
    if (!buf_opt) {
        return ERROR(CAT_TICKET_INVALID, "Ticket payload missing");
    }
    const std::string owner(buf_opt->view().try_get_str(0, "un"_hk).value_or(""));
    if (!is_admin && !calling_user.empty() && !owner.empty() && calling_user != owner) {
        return ERROR(CAT_INSUFFICIENT_PRIVILEGE_LEVEL, "Not authorized to delete ticket");
    }

    const int64_t tid = buf_opt->view().try_get_i64(0, "id"_hk).value_or(0);
    const std::string tstr(buf_opt->view().try_get_str(0, "s"_hk).value_or(ticket_string));
    const uint64_t tsid = static_cast<uint64_t>(buf_opt->view().try_get_i64(0, "tsid"_hk).value_or(0));
    const uint64_t usid = static_cast<uint64_t>(buf_opt->view().try_get_i64(0, "usid"_hk).value_or(0));

    morphekvg::MutationBatch batch;
    if (tsid != 0) batch.del_edge(sid, "FOR_OBJECT", 1.0, tsid);
    if (usid != 0) batch.del_edge(sid, "OWNED_BY", 1.0, usid);
    batch.del_node(sid);
    if (tid > 0) batch.del_raw(index_key_id(EntityType::Ticket, static_cast<uint64_t>(tid)));
    batch.del_raw(index_key_ticket_str(tstr));
    batch.del_raw(index_key_type_entry(EntityType::Ticket, sid));

    if (!impl_->commit_batch(batch)) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to delete ticket");
    }
    return SUCCESS();
}

irods::error CatalogStore::modify_ticket(std::string_view ticket_string,
                                         std::string_view op,
                                         std::string_view arg1,
                                         std::string_view arg2,
                                         std::string_view calling_user,
                                         bool is_admin) {
    const snowflake_id_t sid = resolve_ticket_sid(*this, *impl_, ticket_string);
    if (sid == 0) {
        return ERROR(CAT_TICKET_INVALID, "Ticket not found: " + std::string(ticket_string));
    }
    auto buf_opt = impl_->rpc_get_node_payload(impl_->local_cluster(), sid);
    if (!buf_opt) {
        return ERROR(CAT_TICKET_INVALID, "Ticket payload missing");
    }
    morphe::Buffer buf = std::move(*buf_opt);
    const std::string owner(buf.view().try_get_str(0, "un"_hk).value_or(""));
    if (!is_admin && !calling_user.empty() && !owner.empty() && calling_user != owner) {
        return ERROR(CAT_INSUFFICIENT_PRIVILEGE_LEVEL, "Not authorized to modify ticket");
    }

    auto edit_csv_field = [&](const morphe::HashedKey& hk, bool add, std::string_view val) {
        auto items = detail::split_csv(buf.view().try_get_str(0, hk).value_or(""));
        if (add) {
            if (std::find(items.begin(), items.end(), val) == items.end()) {
                items.emplace_back(val);
            }
        } else {
            items.erase(std::remove(items.begin(), items.end(), val), items.end());
        }
        buf.set_str(0, hk, detail::join_csv(items));
    };

    if (op == "add" || op == "remove") {
        const bool is_add = (op == "add");
        if (arg1 == "host") {
            edit_csv_field("h"_hk, is_add, arg2);
        } else if (arg1 == "user") {
            edit_csv_field("au"_hk, is_add, arg2);
        } else if (arg1 == "group") {
            edit_csv_field("ag"_hk, is_add, arg2);
        } else {
            return ERROR(CAT_INVALID_ARGUMENT, "Unknown ticket restriction type: " + std::string(arg1));
        }
    } else if (op == "uses") {
        auto v = detail::parse_i64_dec(arg1);
        if (!v) return ERROR(CAT_INVALID_ARGUMENT, "Invalid uses limit");
        buf.set_i64(0, "ul"_hk, *v);
    } else if (op == "write-file") {
        auto v = detail::parse_i64_dec(arg1);
        if (!v) return ERROR(CAT_INVALID_ARGUMENT, "Invalid write-file limit");
        buf.set_i64(0, "wfl"_hk, *v);
    } else if (op == "write-byte") {
        auto v = detail::parse_i64_dec(arg1);
        if (!v) return ERROR(CAT_INVALID_ARGUMENT, "Invalid write-byte limit");
        buf.set_i64(0, "wbl"_hk, *v);
    } else if (op == "expire") {
        buf.set_str(0, "ex"_hk, arg1);
    } else {
        return ERROR(CAT_INVALID_ARGUMENT, "Unknown ticket modify op: " + std::string(op));
    }

    buf.set_str(0, "mt"_hk, detail::now_epoch_string());
    morphekvg::MutationBatch batch;
    batch.put_node(sid, buf);
    if (!impl_->commit_batch(batch)) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to modify ticket");
    }
    return SUCCESS();
}

irods::error CatalogStore::get_ticket_restrictions(
    std::string_view ticket_id_or_str,
    std::string_view restriction_type,
    std::vector<std::pair<std::string, std::string>>& out_restrictions) {
    out_restrictions.clear();
    const snowflake_id_t sid = resolve_ticket_sid(*this, *impl_, ticket_id_or_str);
    if (sid == 0) {
        return ERROR(CAT_TICKET_INVALID, "Ticket not found");
    }
    auto buf_opt = impl_->rpc_get_node_payload(impl_->local_cluster(), sid);
    if (!buf_opt) {
        return ERROR(CAT_TICKET_INVALID, "Ticket payload missing");
    }
    const std::string tid_str = std::to_string(buf_opt->view().try_get_i64(0, "id"_hk).value_or(0));

    morphe::HashedKey hk = "h"_hk;
    if (restriction_type == "host" || restriction_type == "hosts") {
        hk = "h"_hk;
    } else if (restriction_type == "user" || restriction_type == "users") {
        hk = "au"_hk;
    } else if (restriction_type == "group" || restriction_type == "groups") {
        hk = "ag"_hk;
    } else {
        return ERROR(CAT_INVALID_ARGUMENT, "Unknown restriction type: " + std::string(restriction_type));
    }

    for (const auto& item : detail::split_csv(buf_opt->view().try_get_str(0, hk).value_or(""))) {
        out_restrictions.emplace_back(tid_str, item);
    }
    return SUCCESS();
}

irods::error CatalogStore::validate_ticket(std::string_view ticket_str,
                                           std::string_view client_user,
                                           std::string_view client_host,
                                           std::string* out_target_path,
                                           std::string* out_target_type) {
    const snowflake_id_t sid = resolve_ticket_sid(*this, *impl_, ticket_str);
    if (sid == 0) {
        return ERROR(CAT_TICKET_INVALID, "Invalid ticket");
    }
    auto buf_opt = impl_->rpc_get_node_payload(impl_->local_cluster(), sid);
    if (!buf_opt) {
        return ERROR(CAT_TICKET_INVALID, "Ticket payload missing");
    }
    const morphe::BufferView bv = buf_opt->view();

    // 1. Expiry check
    if (const auto ex_sv = bv.try_get_str(0, "ex"_hk); ex_sv && !ex_sv->empty()) {
        if (const auto ex_ts = detail::parse_i64_dec(*ex_sv); ex_ts && *ex_ts > 0) {
            if (detail::now_epoch_i64() > *ex_ts) {
                return ERROR(CAT_TICKET_EXPIRED, "Ticket has expired");
            }
        }
    }

    // 2. Uses limit check
    const int64_t ul = bv.try_get_i64(0, "ul"_hk).value_or(0);
    const int64_t uc = bv.try_get_i64(0, "uc"_hk).value_or(0);
    if (ul > 0 && uc >= ul) {
        return ERROR(CAT_TICKET_USES_EXCEEDED, "Ticket uses limit exceeded");
    }

    // 3. Host restrictions
    const auto hosts = detail::split_csv(bv.try_get_str(0, "h"_hk).value_or(""));
    if (!hosts.empty()) {
        if (client_host.empty() ||
            std::find(hosts.begin(), hosts.end(), client_host) == hosts.end()) {
            return ERROR(CAT_TICKET_HOST_EXCLUDED, "Client host excluded by ticket");
        }
    }

    // 4. User restrictions
    const auto users = detail::split_csv(bv.try_get_str(0, "au"_hk).value_or(""));
    if (!users.empty()) {
        if (client_user.empty() ||
            std::find(users.begin(), users.end(), client_user) == users.end()) {
            return ERROR(CAT_TICKET_USER_EXCLUDED, "Client user excluded by ticket");
        }
    }

    // 5. Group restrictions
    const auto groups = detail::split_csv(bv.try_get_str(0, "ag"_hk).value_or(""));
    if (!groups.empty()) {
        const snowflake_id_t usid = resolve_user(client_user, "");
        bool in_allowed_group = false;
        if (usid != 0) {
            const auto g_sids = impl_->rpc_get_neighbors(impl_->local_cluster(), usid, "MEMBER_OF");
            for (uint64_t gsid : g_sids) {
                if (auto gb = impl_->rpc_get_node_payload(impl_->local_cluster(), gsid)) {
                    const auto gname = gb->view().try_get_str(0, "n"_hk).value_or("");
                    if (std::find(groups.begin(), groups.end(), gname) != groups.end()) {
                        in_allowed_group = true;
                        break;
                    }
                }
            }
        }
        if (!in_allowed_group) {
            return ERROR(CAT_TICKET_GROUP_EXCLUDED, "Client group excluded by ticket");
        }
    }

    if (out_target_path) {
        out_target_path->assign(bv.try_get_str(0, "tp"_hk).value_or(""));
    }
    if (out_target_type) {
        out_target_type->assign(bv.try_get_str(0, "ot"_hk).value_or(""));
    }
    return SUCCESS();
}

irods::error CatalogStore::check_ticket_access(std::string_view ticket_str,
                                               snowflake_id_t obj_sid,
                                               std::string_view access_type,
                                               std::string_view client_user,
                                               std::string_view client_host) {
    auto verr = validate_ticket(ticket_str, client_user, client_host);
    if (!verr.ok()) return verr;

    const snowflake_id_t sid = resolve_ticket_sid(*this, *impl_, ticket_str);
    auto buf_opt = impl_->rpc_get_node_payload(impl_->local_cluster(), sid);
    if (!buf_opt) {
        return ERROR(CAT_TICKET_INVALID, "Ticket payload missing");
    }
    const morphe::BufferView bv = buf_opt->view();
    const std::string ttype(bv.try_get_str(0, "t"_hk).value_or("read"));
    const std::string req_type = detail::canonical_access_level(access_type);
    const bool wants_write = (req_type == "modify_object" || req_type == "own" ||
                              req_type == "create_object" || req_type == "delete_object");
    if (wants_write && ttype != "write") {
        return ERROR(CAT_NO_ACCESS_PERMISSION, "Read-only ticket cannot grant write access");
    }

    const snowflake_id_t ticket_target_sid =
        static_cast<snowflake_id_t>(bv.try_get_i64(0, "tsid"_hk).value_or(0));
    if (obj_sid != 0 && ticket_target_sid != 0 && obj_sid != ticket_target_sid) {
        // Check if obj_sid is inside ticket's target collection
        const std::string ot(bv.try_get_str(0, "ot"_hk).value_or(""));
        const std::string tp(bv.try_get_str(0, "tp"_hk).value_or(""));
        bool inside = false;
        if (ot == "collection" && !tp.empty()) {
            if (auto ob = impl_->rpc_get_node_payload(impl_->local_cluster(), obj_sid)) {
                const auto fp = ob->view().try_get_str(0, "fp"_hk);
                const auto cn = ob->view().try_get_str(0, "n"_hk);
                const std::string_view obj_path = (fp && !fp->empty()) ? *fp : cn.value_or("");
                if (obj_path == tp ||
                    (obj_path.size() > tp.size() && obj_path.starts_with(tp) &&
                     obj_path[tp.size()] == '/')) {
                    inside = true;
                }
            }
        }
        if (!inside) {
            return ERROR(CAT_NO_ACCESS_PERMISSION, "Ticket does not cover target object");
        }
    }

    if (wants_write) {
        const int64_t wfl = bv.try_get_i64(0, "wfl"_hk).value_or(0);
        const int64_t wfc = bv.try_get_i64(0, "wfc"_hk).value_or(0);
        if (wfl > 0 && wfc >= wfl) {
            return ERROR(CAT_TICKET_WRITE_USES_EXCEEDED, "Ticket write-file limit exceeded");
        }
        const int64_t wbl = bv.try_get_i64(0, "wbl"_hk).value_or(0);
        const int64_t wbc = bv.try_get_i64(0, "wbc"_hk).value_or(0);
        if (wbl > 0 && wbc >= wbl) {
            return ERROR(CAT_TICKET_WRITE_BYTES_EXCEEDED, "Ticket write-byte limit exceeded");
        }
    }
    return SUCCESS();
}

irods::error CatalogStore::update_ticket_write_bytes(std::string_view ticket_str,
                                                     snowflake_id_t /*obj_sid*/,
                                                     int64_t bytes) {
    const snowflake_id_t sid = resolve_ticket_sid(*this, *impl_, ticket_str);
    if (sid == 0) {
        return ERROR(CAT_TICKET_INVALID, "Ticket not found");
    }
    auto buf_opt = impl_->rpc_get_node_payload(impl_->local_cluster(), sid);
    if (!buf_opt) {
        return ERROR(CAT_TICKET_INVALID, "Ticket payload missing");
    }
    morphe::Buffer buf = std::move(*buf_opt);
    const int64_t wbl = buf.view().try_get_i64(0, "wbl"_hk).value_or(0);
    const int64_t wbc = buf.view().try_get_i64(0, "wbc"_hk).value_or(0);
    const int64_t next_wbc = wbc + bytes;
    if (wbl > 0 && next_wbc > wbl) {
        return ERROR(CAT_TICKET_WRITE_BYTES_EXCEEDED, "Ticket write-byte limit exceeded");
    }
    buf.set_i64(0, "wbc"_hk, next_wbc);
    buf.set_str(0, "mt"_hk, detail::now_epoch_string());

    morphekvg::MutationBatch batch;
    batch.put_node(sid, buf);
    if (!impl_->commit_batch(batch)) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to update ticket write bytes");
    }
    return SUCCESS();
}

irods::error CatalogStore::increment_ticket_uses(std::string_view ticket_str, uint64_t data_id) {
    const snowflake_id_t sid = resolve_ticket_sid(*this, *impl_, ticket_str);
    if (sid == 0) {
        return ERROR(CAT_TICKET_INVALID, "Ticket not found");
    }
    auto buf_opt = impl_->rpc_get_node_payload(impl_->local_cluster(), sid);
    if (!buf_opt) {
        return ERROR(CAT_TICKET_INVALID, "Ticket payload missing");
    }
    morphe::Buffer buf = std::move(*buf_opt);
    const int64_t ul = buf.view().try_get_i64(0, "ul"_hk).value_or(0);
    const int64_t uc = buf.view().try_get_i64(0, "uc"_hk).value_or(0);
    if (ul > 0 && uc >= ul) {
        return ERROR(CAT_TICKET_USES_EXCEEDED, "Ticket uses limit exceeded");
    }
    buf.set_i64(0, "uc"_hk, uc + 1);

    const std::string ttype(buf.view().try_get_str(0, "t"_hk).value_or("read"));
    if (ttype == "write" && data_id != 0) {
        const std::string sess_key = std::string(ticket_str) + ":" + std::to_string(data_id);
        bool first_in_session = false;
        {
            std::lock_guard<std::mutex> lk(impl_->ticket_session_mu);
            first_in_session = impl_->ticket_session_files.insert(sess_key).second;
        }
        if (first_in_session) {
            const int64_t wfl = buf.view().try_get_i64(0, "wfl"_hk).value_or(0);
            const int64_t wfc = buf.view().try_get_i64(0, "wfc"_hk).value_or(0);
            if (wfl > 0 && wfc >= wfl) {
                return ERROR(CAT_TICKET_WRITE_USES_EXCEEDED, "Ticket write-file limit exceeded");
            }
            buf.set_i64(0, "wfc"_hk, wfc + 1);
        }
    }

    buf.set_str(0, "mt"_hk, detail::now_epoch_string());
    morphekvg::MutationBatch batch;
    batch.put_node(sid, buf);
    if (!impl_->commit_batch(batch)) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to increment ticket uses");
    }
    return SUCCESS();
}

void CatalogStore::reset_ticket_session_state() {
    std::lock_guard<std::mutex> lk(impl_->ticket_session_mu);
    impl_->ticket_session_files.clear();
}

} // namespace irods::morphekvg_catalog
