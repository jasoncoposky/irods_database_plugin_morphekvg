#include "catalog_internal.hpp"

#include <cmath>
#include <ctime>
#include <limits>
#include <set>
#include <thread>

namespace irods::morphekvg_catalog {

using namespace morphe::literals;

namespace {

std::optional<int64_t> parse_ticket_expiry_epoch(std::string_view sv) noexcept {
    if (sv.empty()) {
        return int64_t{0};
    }
    // 1. Numeric epoch seconds (non-negative integer)
    if (const auto num = detail::parse_i64_dec(sv)) {
        if (*num < 0) {
            return std::nullopt;
        }
        return *num;
    }
    // 2. iRODS timestamp format: YYYY-MM-DD.HH:MM:SS (also accepts space or 'T' separator)
    if (sv.size() == 19 && sv[4] == '-' && sv[7] == '-' &&
        (sv[10] == '.' || sv[10] == ' ' || sv[10] == 'T') &&
        sv[13] == ':' && sv[16] == ':') {
        auto parse_u32 = [](std::string_view part) -> std::optional<int> {
            auto v = detail::parse_u64_dec(part);
            if (!v || *v > 9999u) return std::nullopt;
            return static_cast<int>(*v);
        };
        const auto yr = parse_u32(sv.substr(0, 4));
        const auto mo = parse_u32(sv.substr(5, 2));
        const auto dy = parse_u32(sv.substr(8, 2));
        const auto hr = parse_u32(sv.substr(11, 2));
        const auto mn = parse_u32(sv.substr(14, 2));
        const auto sc = parse_u32(sv.substr(17, 2));
        if (!yr || !mo || !dy || !hr || !mn || !sc) {
            return std::nullopt;
        }
        if (*yr < 1970 || *mo < 1 || *mo > 12 || *dy < 1 || *dy > 31 ||
            *hr < 0 || *hr > 23 || *mn < 0 || *mn > 59 || *sc < 0 || *sc > 59) {
            return std::nullopt;
        }
        std::tm tm_in{};
        tm_in.tm_year = *yr - 1900;
        tm_in.tm_mon = *mo - 1;
        tm_in.tm_mday = *dy;
        tm_in.tm_hour = *hr;
        tm_in.tm_min = *mn;
        tm_in.tm_sec = *sc;
        tm_in.tm_isdst = 0;

        std::tm tm_copy = tm_in;
        const std::time_t epoch = ::timegm(&tm_copy);
        if (epoch < 0) {
            return std::nullopt;
        }
        // Verify strict calendar validity (e.g. reject Feb 31)
        std::tm tm_check{};
        if (::gmtime_r(&epoch, &tm_check) == nullptr ||
            tm_check.tm_year != tm_in.tm_year ||
            tm_check.tm_mon != tm_in.tm_mon ||
            tm_check.tm_mday != tm_in.tm_mday ||
            tm_check.tm_hour != tm_in.tm_hour ||
            tm_check.tm_min != tm_in.tm_min ||
            tm_check.tm_sec != tm_in.tm_sec) {
            return std::nullopt;
        }
        return static_cast<int64_t>(epoch);
    }
    return std::nullopt;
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

uint64_t cas_content_hash(std::string_view raw) noexcept {
    if (raw.empty()) {
        return 0;
    }
    const uint64_t h = XXH3_64bits(raw.data(), raw.size());
    return (h == 0) ? 1ULL : h;
}

std::optional<int64_t> decode_atomic_counter(std::string_view raw) noexcept {
    if (raw.empty()) {
        return std::nullopt;
    }
    if (auto mb = detail::make_validated_buffer(raw)) {
        if (auto iv = mb->view().try_get_i64(0, "v"_hk)) {
            return *iv;
        }
    }
    if (raw.size() == sizeof(int64_t)) {
        if (auto u = unpack_u64_le(raw)) {
            return static_cast<int64_t>(*u);
        }
    }
    return std::nullopt;
}

std::optional<int64_t> read_atomic_counter(CatalogImpl& impl, std::string_view key) {
    auto raw = impl.rpc_get_raw_key(impl.local_cluster(), key);
    if (!raw || raw->empty()) {
        return std::nullopt;
    }
    return decode_atomic_counter(*raw);
}

enum class CasCounterStatus : uint8_t {
    Ok = 0,
    LimitExceeded,
    Deleted,
    TransportError,
};

struct CasCounterResult {
    CasCounterStatus status = CasCounterStatus::TransportError;
    int64_t new_val = 0;
    std::string msg;
};

template <typename CheckNextFn>
CasCounterResult cas_advance_counter(CatalogImpl& impl,
                                     snowflake_id_t sid,
                                     std::string_view counter_key,
                                     morphe::HashedKey payload_field,
                                     int64_t min_expected_val,
                                     CheckNextFn&& check_next_fn) {
    constexpr int kMaxCasRetries = 64;
    for (int attempt = 0; attempt < kMaxCasRetries; ++attempt) {
        std::optional<std::string> raw_opt;
        try {
            raw_opt = impl.rpc_get_raw_key(impl.local_cluster(), counter_key);
        } catch (const std::exception& e) {
            return {CasCounterStatus::TransportError, 0, e.what()};
        }

        int64_t cur_val = 0;
        uint64_t expected_hash = 0;
        if (!raw_opt || raw_opt->empty()) {
            // Missing counter key: verify ticket still exists (may be deleted or migrated/DML-created)
            auto node_buf = impl.rpc_get_node_payload(impl.local_cluster(), sid);
            if (!node_buf) {
                if (!impl.rpc_health(impl.local_cluster())) {
                    return {CasCounterStatus::TransportError, 0,
                            "MorpheKVG transport failure while reading ticket"};
                }
                return {CasCounterStatus::Deleted, 0, "Ticket deleted concurrently"};
            }
            cur_val = node_buf->view().try_get_i64(0, payload_field).value_or(0);
            expected_hash = 0;
        } else {
            const auto decoded = decode_atomic_counter(*raw_opt);
            if (!decoded) {
                return {CasCounterStatus::TransportError, 0,
                        "Corrupt ticket atomic counter value"};
            }
            cur_val = *decoded;
            expected_hash = cas_content_hash(*raw_opt);
        }

        const int64_t next_val = check_next_fn(cur_val);
        if (next_val < 0 || next_val < min_expected_val) {
            return {CasCounterStatus::LimitExceeded, 0, "Ticket counter limit exceeded"};
        }

        morphekvg::MutationBatch batch;
        batch.cas_raw(counter_key, pack_u64_le(static_cast<uint64_t>(next_val)), expected_hash);
        bool ok = false;
        try {
            ok = impl.rpc_execute_batch(impl.local_cluster(), batch);
        } catch (const std::exception& e) {
            return {CasCounterStatus::TransportError, 0, e.what()};
        }
        if (ok) {
            return {CasCounterStatus::Ok, next_val, {}};
        }
        std::this_thread::yield();
    }
    return {CasCounterStatus::TransportError, 0, "Ticket counter CAS retries exhausted"};
}

void cas_rollback_counter(CatalogImpl& impl, std::string_view counter_key, int64_t delta) noexcept {
    if (delta <= 0) {
        return;
    }
    constexpr int kMaxRollbackRetries = 16;
    for (int attempt = 0; attempt < kMaxRollbackRetries; ++attempt) {
        try {
            auto raw_opt = impl.rpc_get_raw_key(impl.local_cluster(), counter_key);
            if (!raw_opt || raw_opt->empty()) {
                // Counter key already removed (e.g. concurrent delete_ticket); never resurrect
                return;
            }
            const auto decoded = decode_atomic_counter(*raw_opt);
            if (!decoded) {
                return;
            }
            const int64_t next_val = (*decoded >= delta) ? (*decoded - delta) : 0;
            morphekvg::MutationBatch batch;
            batch.cas_raw(counter_key,
                          pack_u64_le(static_cast<uint64_t>(next_val)),
                          cas_content_hash(*raw_opt));
            if (impl.rpc_execute_batch(impl.local_cluster(), batch)) {
                return;
            }
        } catch (...) {
            return;
        }
        std::this_thread::yield();
    }
}

void purge_deleted_ticket_counters(CatalogImpl& impl, snowflake_id_t sid) noexcept {
    try {
        morphekvg::MutationBatch cleanup;
        cleanup.del_raw(detail::ticket_counter_uc_key(sid));
        cleanup.del_raw(detail::ticket_counter_wfc_key(sid));
        cleanup.del_raw(detail::ticket_counter_wbc_key(sid));
        (void)impl.rpc_execute_batch(impl.local_cluster(), cleanup);
    } catch (...) {
    }
}

struct TicketSyncRequirements {
    bool require_uc = false;
    bool require_wfc = false;
    bool require_wbc = false;
    int64_t min_uc = 0;
    int64_t min_wfc = 0;
    int64_t min_wbc = 0;
    bool emit_trace = false;
};

template <typename MutateFn>
irods::error cas_sync_ticket_node(CatalogImpl& impl,
                                  snowflake_id_t sid,
                                  const TicketSyncRequirements& req,
                                  MutateFn&& mutate_fn) {
    const std::string node_key(morphekvg::KeyBuilder::node_key(sid));
    const std::string uc_key = detail::ticket_counter_uc_key(sid);
    const std::string wfc_key = detail::ticket_counter_wfc_key(sid);
    const std::string wbc_key = detail::ticket_counter_wbc_key(sid);

    constexpr int kMaxCasRetries = 64;
    for (int attempt = 0; attempt < kMaxCasRetries; ++attempt) {
        auto raw_node = impl.rpc_get_node_payload_raw(impl.local_cluster(), sid);
        if (!raw_node || raw_node->empty()) {
            if (!impl.rpc_health(impl.local_cluster())) {
                return ERROR(SYS_LIBRARY_ERROR,
                             "MorpheKVG transport failure while reading ticket");
            }
            purge_deleted_ticket_counters(impl, sid);
            return ERROR(CAT_TICKET_INVALID, "Ticket deleted concurrently");
        }
        if (!detail::is_valid_lite3_object(*raw_node)) {
            return ERROR(SYS_LIBRARY_ERROR, "Corrupt ticket payload");
        }
        const uint64_t expected_hash = cas_content_hash(*raw_node);
        if (expected_hash == 0) {
            return ERROR(SYS_LIBRARY_ERROR, "Invalid empty ticket payload hash");
        }

        morphe::Buffer buf(reinterpret_cast<const uint8_t*>(raw_node->data()), raw_node->size());
        if (auto merr = mutate_fn(buf); !merr.ok()) {
            return merr;
        }

        const auto live_uc = read_atomic_counter(impl, uc_key);
        const auto live_wfc = read_atomic_counter(impl, wfc_key);
        const auto live_wbc = read_atomic_counter(impl, wbc_key);

        if ((req.require_uc && !live_uc) ||
            (req.require_wfc && !live_wfc) ||
            (req.require_wbc && !live_wbc)) {
            if (!impl.rpc_health(impl.local_cluster())) {
                return ERROR(SYS_LIBRARY_ERROR,
                             "MorpheKVG transport failure while reading ticket counters");
            }
            purge_deleted_ticket_counters(impl, sid);
            return ERROR(CAT_TICKET_INVALID, "Ticket deleted concurrently");
        }

        const int64_t cur_payload_uc = buf.view().try_get_i64(0, "uc"_hk).value_or(0);
        const int64_t cur_payload_wfc = buf.view().try_get_i64(0, "wfc"_hk).value_or(0);
        const int64_t cur_payload_wbc = buf.view().try_get_i64(0, "wbc"_hk).value_or(0);

        if (live_uc.has_value() || req.require_uc) {
            buf.set_i64(0, "uc"_hk,
                        std::max({cur_payload_uc, live_uc.value_or(0), req.min_uc}));
        }
        if (live_wfc.has_value() || req.require_wfc) {
            buf.set_i64(0, "wfc"_hk,
                        std::max({cur_payload_wfc, live_wfc.value_or(0), req.min_wfc}));
        }
        if (live_wbc.has_value() || req.require_wbc) {
            buf.set_i64(0, "wbc"_hk,
                        std::max({cur_payload_wbc, live_wbc.value_or(0), req.min_wbc}));
        }
        buf.set_str(0, "mt"_hk, detail::now_epoch_string());

        morphekvg::MutationBatch batch;
        batch.cas_raw(node_key, buf, expected_hash);
        if (impl.commit_batch(batch, req.emit_trace)) {
            return SUCCESS();
        }
        std::this_thread::yield();
    }
    return ERROR(SYS_LIBRARY_ERROR, "Ticket node CAS sync retries exhausted");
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

    auto existing_opt = detail::fetch_attached_avus(*impl_, target_sid);
    if (!existing_opt) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to read existing AVU metadata");
    }
    const auto& existing = *existing_opt;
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

    auto existing_opt = detail::fetch_attached_avus(*impl_, target_sid);
    if (!existing_opt) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to read existing AVU metadata");
    }
    const auto& existing = *existing_opt;
    std::vector<detail::AttachedAvu> to_remove;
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
        detail::remove_pidx_if_unshared(batch, scope, target_sid, item.data, remaining);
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

    auto existing_opt = detail::fetch_attached_avus(*impl_, target_sid);
    if (!existing_opt) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to read existing AVU metadata");
    }
    const auto& existing = *existing_opt;
    const detail::AttachedAvu* target_item = nullptr;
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

    detail::remove_pidx_if_unshared(batch, scope, target_sid, target_item->data, post_avus);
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

    auto existing_opt = detail::fetch_attached_avus(*impl_, target_sid);
    if (!existing_opt) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to read existing AVU metadata");
    }
    const auto& existing = *existing_opt;
    std::vector<detail::AttachedAvu> to_remove;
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
        detail::remove_pidx_if_unshared(batch, scope, target_sid, item.data, remaining);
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

    auto src_avus_opt = detail::fetch_attached_avus(*impl_, src_sid);
    if (!src_avus_opt) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to read source AVU metadata");
    }
    const auto& src_avus = *src_avus_opt;
    if (src_avus.empty()) {
        return SUCCESS();
    }
    auto dst_avus_opt = detail::fetch_attached_avus(*impl_, dst_sid);
    if (!dst_avus_opt) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to read destination AVU metadata");
    }
    const auto& dst_avus = *dst_avus_opt;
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

    auto res_opt = impl_->rpc_execute_multi_read(impl_->local_cluster(), ops);
    if (!res_opt) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to inspect AVUs via MultiRead");
    }
    const auto& res = *res_opt;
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
            if (auto mb = detail::make_validated_buffer(pay_r.bytes)) {
                const avu a = deserialize_avu(mb->view());
                if (a.id != 0) batch.del_raw(index_key_id(EntityType::Metadata, a.id));
                batch.del_raw(detail::index_key_avu_entry(a.attribute, a.value, msid));
            }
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
        auto res_opt = impl_->rpc_execute_multi_read(impl_->local_cluster(), ops);
        if (!res_opt) {
            return ERROR(SYS_LIBRARY_ERROR, "Failed to read ACL target payloads via MultiRead");
        }
        const auto& res = *res_opt;
        for (size_t i = 0; i < target_sids.size() && i < res.size(); ++i) {
            if (res[i].found && !res[i].bytes.empty()) {
                if (auto tb = detail::make_validated_buffer(res[i].bytes)) {
                    target_ids[i] = tb->view().try_get_i64(0, "id"_hk).value_or(0);
                }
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

irods::error CatalogStore::set_resource_access(std::string_view user_name,
                                               std::string_view zone,
                                               std::string_view resc_name,
                                               std::string_view level) {
    const std::string canon_level = detail::canonical_access_level(level);
    if (canon_level == "inherit" || canon_level == "noinherit") {
        return ERROR(CAT_INVALID_ARGUMENT, "Inheritance applies only to collections");
    }

    const snowflake_id_t user_sid = resolve_user(user_name, zone);
    if (user_sid == 0) {
        return ERROR(CAT_INVALID_USER, "User/group not found: " + std::string(user_name));
    }

    snowflake_id_t resc_sid = 0;
    if (auto err = resolve_resource_name(resc_name, resc_sid); !err.ok()) {
        return err;
    }

    int64_t user_irods_id = 0;
    int64_t resc_irods_id = 0;
    if (canon_level != "null") {
        if (auto ubuf = impl_->rpc_get_node_payload(impl_->local_cluster(), user_sid)) {
            user_irods_id = ubuf->view().try_get_i64(0, "id"_hk).value_or(0);
        }
        if (auto rbuf = impl_->rpc_get_node_payload(impl_->local_cluster(), resc_sid)) {
            resc_irods_id = rbuf->view().try_get_i64(0, "id"_hk).value_or(0);
        }
    }

    const snowflake_id_t acc_sid =
        detail::make_access_sid(impl_->local_cluster(), resc_sid, user_sid);
    const std::string ahex = format_hex64(acc_sid);
    morphekvg::MutationBatch batch;

    if (canon_level == "null") {
        batch.del_edge(resc_sid, "HAS_ACCESS", 1.0, acc_sid);
        batch.del_edge(acc_sid, "GRANTED_TO", 1.0, user_sid);
        batch.del_node(acc_sid);
        batch.del_raw(index_key_type_entry(EntityType::Access, acc_sid));
    } else {
        const std::string now = detail::now_epoch_string();
        morphe::Buffer abuf;
        abuf.init_object();
        abuf.set_str(0, "l"_hk, canon_level);
        abuf.set_i64(0, "user_id"_hk, user_irods_id);
        abuf.set_i64(0, "oid"_hk, resc_irods_id);
        abuf.set_str(0, "t"_hk, "access_type");
        abuf.set_str(0, "mt"_hk, now);

        batch.put_node(acc_sid, abuf);
        batch.put_raw(index_key_type_entry(EntityType::Access, acc_sid), ahex);
        batch.add_edge(resc_sid, "HAS_ACCESS", 1.0, acc_sid);
        batch.add_edge(acc_sid, "GRANTED_TO", 1.0, user_sid);
    }

    if (!impl_->commit_batch(batch)) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to set resource ACL");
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
    auto ures_opt = impl_->rpc_execute_multi_read(impl_->local_cluster(), uops);
    if (!ures_opt) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to read user/group info for permission check");
    }
    const auto& ures = *ures_opt;
    if (ures.empty() || !ures[0].found || ures[0].bytes.empty()) {
        return ERROR(CAT_INVALID_USER, "User not found");
    }
    {
        auto ub = detail::make_validated_buffer(ures[0].bytes);
        if (!ub) {
            return ERROR(SYS_LIBRARY_ERROR, "Corrupt user payload during permission check");
        }
        const auto utype = ub->view().try_get_str(0, "t"_hk).value_or("");
        const auto uzone = ub->view().try_get_str(0, "z"_hk).value_or("");
        const std::string local_zone = impl_->local_zone();
        if (utype == "rodsadmin" && (uzone.empty() || uzone == local_zone)) {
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

    auto check_direct_on_target = [&](snowflake_id_t tsid, bool& matched) -> irods::error {
        matched = false;
        std::vector<morphekvg::GraphReadOp> aops;
        aops.reserve(principals.size());
        for (snowflake_id_t psid : principals) {
            const snowflake_id_t acc_sid =
                detail::make_access_sid(impl_->local_cluster(), tsid, psid);
            aops.push_back({morphekvg::GraphReadKind::NodePayload, acc_sid, "", -999999.0, 1});
        }
        auto ares_opt = impl_->rpc_execute_multi_read(impl_->local_cluster(), aops);
        if (!ares_opt) {
            return ERROR(SYS_LIBRARY_ERROR, "Failed to read ACL entries via MultiRead");
        }
        for (const auto& r : *ares_opt) {
            if (!r.found || r.bytes.empty()) continue;
            auto ab = detail::make_validated_buffer(r.bytes);
            if (!ab) continue;
            const auto lvl = ab->view().try_get_str(0, "l"_hk).value_or("");
            if (detail::access_level_rank(lvl) >= required_rank) {
                matched = true;
                return SUCCESS();
            }
        }
        return SUCCESS();
    };

    bool direct_ok = false;
    if (auto derr = check_direct_on_target(target_sid, direct_ok); !derr.ok()) {
        return derr;
    }
    if (direct_ok) {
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
        auto pres_opt = impl_->rpc_execute_multi_read(impl_->local_cluster(), pops);
        if (!pres_opt) {
            return ERROR(SYS_LIBRARY_ERROR, "Failed to traverse parent collections for ACL check");
        }
        const auto& pres = *pres_opt;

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
            bool inh_ok = false;
            if (auto ierr = check_direct_on_target(parent_sid, inh_ok); !ierr.ok()) {
                return ierr;
            }
            if (inh_ok) {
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
    auto res_opt = impl_->rpc_execute_multi_read(impl_->local_cluster(), ops);
    if (!res_opt) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to read collection ACLs via MultiRead");
    }
    const auto& res = *res_opt;

    std::vector<std::pair<std::string, snowflake_id_t>> acc_users;
    std::vector<morphekvg::GraphReadOp> uops;
    for (size_t i = 0; i < acc_sids.size(); ++i) {
        const auto& pr = res[i * 2];
        const auto& ur = res[i * 2 + 1];
        if (!pr.found || pr.bytes.empty() || ur.neighbors.empty()) continue;
        auto ab = detail::make_validated_buffer(pr.bytes);
        if (!ab) continue;
        const std::string lvl(ab->view().try_get_str(0, "l"_hk).value_or(""));
        const snowflake_id_t usid = ur.neighbors.front();
        acc_users.emplace_back(lvl, usid);
        uops.push_back({morphekvg::GraphReadKind::NodePayload, usid, "", -999999.0, 1});
    }

    auto ures_opt = impl_->rpc_execute_multi_read(impl_->local_cluster(), uops);
    if (!ures_opt) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to read ACL users via MultiRead");
    }
    const auto& ures = *ures_opt;
    out_acls.reserve(acc_users.size());
    for (size_t i = 0; i < acc_users.size() && i < ures.size(); ++i) {
        if (!ures[i].found || ures[i].bytes.empty()) continue;
        auto ub = detail::make_validated_buffer(ures[i].bytes);
        if (!ub) continue;
        const user u = deserialize_user(ub->view());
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

    const std::string zero_le = pack_u64_le(0);
    morphekvg::MutationBatch batch;
    batch.put_node(sid, buf);
    batch.put_raw(index_key_id(EntityType::Ticket, ticket_id), hex);
    batch.put_raw(index_key_ticket_str(ticket_string), hex);
    batch.put_raw(index_key_type_entry(EntityType::Ticket, sid), hex);
    batch.put_raw(detail::ticket_counter_uc_key(sid), zero_le);
    batch.put_raw(detail::ticket_counter_wfc_key(sid), zero_le);
    batch.put_raw(detail::ticket_counter_wbc_key(sid), zero_le);
    if (target_sid != 0) batch.add_edge(sid, "FOR_OBJECT", 1.0, target_sid);
    if (user_sid != 0) batch.add_edge(sid, "OWNED_BY", 1.0, user_sid);

    if (!impl_->commit_batch(batch, /*emit_trace=*/false)) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to create ticket");
    }
    bool index_verified = true;
    if (dendron::trace::enabled()) [[unlikely]] {
        index_verified = impl_->rpc_get_raw_key(
            impl_->local_cluster(), index_key_ticket_str(ticket_string)).has_value();
    }
    impl_->trace_create_ticket(index_verified);
    return SUCCESS();
}

irods::error CatalogStore::delete_ticket(std::string_view ticket_string,
                                         std::string_view calling_user,
                                         bool is_admin) {
    const snowflake_id_t sid = resolve_ticket_sid(*this, *impl_, ticket_string);
    if (sid == 0) {
        return ERROR(CAT_TICKET_INVALID, "Ticket not found: " + std::string(ticket_string));
    }
    std::lock_guard<std::mutex> sync_lk(impl_->ticket_sync_mu);
    auto buf_opt = impl_->rpc_get_node_payload(impl_->local_cluster(), sid);
    if (!buf_opt) {
        return ERROR(CAT_TICKET_INVALID, "Ticket payload missing");
    }
    const std::string owner(buf_opt->view().try_get_str(0, "un"_hk).value_or(""));
    if (!is_admin && (calling_user.empty() || owner.empty() || calling_user != owner)) {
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
    batch.del_raw(detail::ticket_counter_uc_key(sid));
    batch.del_raw(detail::ticket_counter_wfc_key(sid));
    batch.del_raw(detail::ticket_counter_wbc_key(sid));

    if (!impl_->commit_batch(batch, /*emit_trace=*/false)) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to delete ticket");
    }
    impl_->purge_ticket_session_files(sid);
    bool index_verified = true;
    if (dendron::trace::enabled()) [[unlikely]] {
        index_verified = !impl_->rpc_get_raw_key(
            impl_->local_cluster(), index_key_ticket_str(tstr)).has_value();
    }
    impl_->trace_delete_ticket(index_verified);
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

    TicketSyncRequirements sync_req{};
    sync_req.emit_trace = true;
    return cas_sync_ticket_node(
        *impl_,
        sid,
        sync_req,
        [&](morphe::Buffer& buf) -> irods::error {
            const std::string owner(buf.view().try_get_str(0, "un"_hk).value_or(""));
            if (!is_admin && (calling_user.empty() || owner.empty() || calling_user != owner)) {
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
                if (arg2.empty() || arg2.find(',') != std::string_view::npos) {
                    return ERROR(CAT_INVALID_ARGUMENT,
                                 "Ticket restriction value cannot be empty or contain ','");
                }
                const bool is_add = (op == "add");
                if (arg1 == "host") {
                    edit_csv_field("h"_hk, is_add, arg2);
                } else if (arg1 == "user") {
                    edit_csv_field("au"_hk, is_add, arg2);
                } else if (arg1 == "group") {
                    edit_csv_field("ag"_hk, is_add, arg2);
                } else {
                    return ERROR(CAT_INVALID_ARGUMENT,
                                 "Unknown ticket restriction type: " + std::string(arg1));
                }
            } else if (op == "uses") {
                auto v = detail::parse_i64_dec(arg1);
                if (!v || *v < 0) return ERROR(CAT_INVALID_ARGUMENT, "Invalid uses limit");
                buf.set_i64(0, "ul"_hk, *v);
            } else if (op == "write-file") {
                auto v = detail::parse_i64_dec(arg1);
                if (!v || *v < 0) return ERROR(CAT_INVALID_ARGUMENT, "Invalid write-file limit");
                buf.set_i64(0, "wfl"_hk, *v);
            } else if (op == "write-byte") {
                auto v = detail::parse_i64_dec(arg1);
                if (!v || *v < 0) return ERROR(CAT_INVALID_ARGUMENT, "Invalid write-byte limit");
                buf.set_i64(0, "wbl"_hk, *v);
            } else if (op == "expire") {
                if (!arg1.empty() && !parse_ticket_expiry_epoch(arg1).has_value()) {
                    return ERROR(CAT_INVALID_ARGUMENT,
                                 "Invalid ticket expiration timestamp: " + std::string(arg1));
                }
                buf.set_str(0, "ex"_hk, arg1);
            } else {
                return ERROR(CAT_INVALID_ARGUMENT, "Unknown ticket modify op: " + std::string(op));
            }
            return SUCCESS();
        });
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

    // 1. Expiry check (supports numeric epoch seconds AND iRODS YYYY-MM-DD.HH:MM:SS UTC; fail closed)
    if (const auto ex_sv = bv.try_get_str(0, "ex"_hk); ex_sv && !ex_sv->empty()) {
        const auto ex_ts = parse_ticket_expiry_epoch(*ex_sv);
        if (!ex_ts) {
            return ERROR(CAT_TICKET_EXPIRED, "Unparseable ticket expiration timestamp");
        }
        if (*ex_ts > 0 && detail::now_epoch_i64() > *ex_ts) {
            return ERROR(CAT_TICKET_EXPIRED, "Ticket has expired");
        }
    }

    // 2. Uses limit check (prefer live atomic counter when present; Z3-verified Telos guard)
    const int64_t ul = bv.try_get_i64(0, "ul"_hk).value_or(0);
    const int64_t payload_uc = bv.try_get_i64(0, "uc"_hk).value_or(0);
    const int64_t uc =
        read_atomic_counter(*impl_, detail::ticket_counter_uc_key(sid)).value_or(payload_uc);
    if (kernels::ticket_check_uses(uc, ul) < 0) {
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

    // 5. Group restrictions (batched via 1 MultiRead)
    const auto groups = detail::split_csv(bv.try_get_str(0, "ag"_hk).value_or(""));
    if (!groups.empty()) {
        const snowflake_id_t usid = resolve_user(client_user, "");
        bool in_allowed_group = false;
        if (usid != 0) {
            const auto g_sids = impl_->rpc_get_neighbors(impl_->local_cluster(), usid, "MEMBER_OF");
            if (!g_sids.empty()) {
                std::vector<morphekvg::GraphReadOp> gops;
                gops.reserve(g_sids.size());
                for (uint64_t gsid : g_sids) {
                    gops.push_back({morphekvg::GraphReadKind::NodePayload, gsid, "", -999999.0, 1});
                }
                auto gres_opt = impl_->rpc_execute_multi_read(impl_->local_cluster(), gops);
                if (!gres_opt) {
                    return ERROR(SYS_LIBRARY_ERROR, "Failed to read user groups for ticket validation");
                }
                for (const auto& gr : *gres_opt) {
                    if (!gr.found || gr.bytes.empty()) continue;
                    auto gb = detail::make_validated_buffer(gr.bytes);
                    if (!gb) continue;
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
    const int req_rank = detail::access_level_rank(access_type);
    if (req_rank <= 0) {
        return ERROR(CAT_INVALID_ARGUMENT, "Invalid access type for ticket check");
    }
    const bool wants_write = (req_rank > detail::access_level_rank("read_object"));
    if (wants_write && ttype != "write") {
        return ERROR(CAT_NO_ACCESS_PERMISSION, "Read-only ticket cannot grant write access");
    }

    const snowflake_id_t ticket_target_sid =
        static_cast<snowflake_id_t>(bv.try_get_i64(0, "tsid"_hk).value_or(0));
    if (obj_sid == 0 || ticket_target_sid == 0) {
        return ERROR(CAT_NO_ACCESS_PERMISSION, "Invalid object or ticket target SID");
    }
    if (obj_sid != ticket_target_sid) {
        // For collection tickets, verify containment strictly via graph ancestry edges
        // (IN_COLLECTION -> CHILD_OF chain, bounded depth 128), NEVER creation-time `tp` path!
        const std::string ot(bv.try_get_str(0, "ot"_hk).value_or(""));
        bool inside = false;
        if (ot == "collection") {
            snowflake_id_t cur = obj_sid;
            std::unordered_set<snowflake_id_t> visited;
            visited.insert(cur);
            for (int depth = 0; depth < 128; ++depth) {
                std::vector<morphekvg::GraphReadOp> pops(2);
                pops[0] = {morphekvg::GraphReadKind::OutNeighbors, cur, "IN_COLLECTION", -999999.0, 4};
                pops[1] = {morphekvg::GraphReadKind::OutNeighbors, cur, "CHILD_OF", -999999.0, 4};
                auto pres_opt = impl_->rpc_execute_multi_read(impl_->local_cluster(), pops);
                if (!pres_opt) {
                    return ERROR(SYS_LIBRARY_ERROR,
                                 "Failed to verify collection ancestry for ticket check");
                }
                const auto& pres = *pres_opt;
                snowflake_id_t parent_sid = 0;
                if (!pres[0].neighbors.empty()) {
                    parent_sid = pres[0].neighbors.front();
                } else if (!pres[1].neighbors.empty()) {
                    parent_sid = pres[1].neighbors.front();
                }
                if (parent_sid == 0) {
                    break;
                }
                if (parent_sid == ticket_target_sid) {
                    inside = true;
                    break;
                }
                if (!visited.insert(parent_sid).second) {
                    break;
                }
                cur = parent_sid;
            }
        }
        if (!inside) {
            return ERROR(CAT_NO_ACCESS_PERMISSION, "Ticket does not cover target object");
        }
    }

    if (wants_write) {
        const int64_t wfl = bv.try_get_i64(0, "wfl"_hk).value_or(0);
        const int64_t payload_wfc = bv.try_get_i64(0, "wfc"_hk).value_or(0);
        const int64_t wfc =
            read_atomic_counter(*impl_, detail::ticket_counter_wfc_key(sid)).value_or(payload_wfc);
        if (kernels::ticket_check_write_files(wfc, wfl) < 0) {
            return ERROR(CAT_TICKET_WRITE_USES_EXCEEDED, "Ticket write-file limit exceeded");
        }
        const int64_t wbl = bv.try_get_i64(0, "wbl"_hk).value_or(0);
        const int64_t payload_wbc = bv.try_get_i64(0, "wbc"_hk).value_or(0);
        const int64_t wbc =
            read_atomic_counter(*impl_, detail::ticket_counter_wbc_key(sid)).value_or(payload_wbc);
        if (kernels::ticket_check_write_bytes(wbc, 1, wbl) < 0) {
            return ERROR(CAT_TICKET_WRITE_BYTES_EXCEEDED, "Ticket write-byte limit exceeded");
        }
    }
    return SUCCESS();
}

irods::error CatalogStore::update_ticket_write_bytes(std::string_view ticket_str,
                                                     snowflake_id_t /*obj_sid*/,
                                                     int64_t bytes) {
    if (bytes < 0) {
        return ERROR(CAT_INVALID_ARGUMENT, "Ticket write bytes cannot be negative");
    }
    const snowflake_id_t sid = resolve_ticket_sid(*this, *impl_, ticket_str);
    if (sid == 0) {
        return ERROR(CAT_TICKET_INVALID, "Ticket not found");
    }
    auto buf_opt = impl_->rpc_get_node_payload(impl_->local_cluster(), sid);
    if (!buf_opt) {
        return ERROR(CAT_TICKET_INVALID, "Ticket payload missing");
    }
    const int64_t wbl = buf_opt->view().try_get_i64(0, "wbl"_hk).value_or(0);
    const int64_t payload_wbc = buf_opt->view().try_get_i64(0, "wbc"_hk).value_or(0);
    const std::string wbc_key = detail::ticket_counter_wbc_key(sid);

    if (wbl < 0) {
        return ERROR(CAT_TICKET_WRITE_BYTES_EXCEEDED, "Invalid ticket write-byte limit");
    }
    if (bytes == 0) {
        const int64_t cur_wbc = read_atomic_counter(*impl_, wbc_key).value_or(payload_wbc);
        if (kernels::ticket_check_write_bytes(cur_wbc, 0, wbl) < 0) {
            return ERROR(CAT_TICKET_WRITE_BYTES_EXCEEDED, "Ticket write-byte limit exceeded");
        }
        return SUCCESS();
    }
    if (wbl > 0 && bytes > wbl) {
        return ERROR(CAT_TICKET_WRITE_BYTES_EXCEEDED, "Ticket write-byte limit exceeded");
    }

    const CasCounterResult cas_res = cas_advance_counter(
        *impl_,
        sid,
        wbc_key,
        "wbc"_hk,
        bytes,
        [&](int64_t cur_wbc) noexcept {
            return kernels::ticket_check_write_bytes(cur_wbc, bytes, wbl);
        });
    if (cas_res.status == CasCounterStatus::Deleted) {
        return ERROR(CAT_TICKET_INVALID, cas_res.msg);
    }
    if (cas_res.status == CasCounterStatus::LimitExceeded) {
        return ERROR(CAT_TICKET_WRITE_BYTES_EXCEEDED, "Ticket write-byte limit exceeded");
    }
    if (cas_res.status != CasCounterStatus::Ok) {
        return ERROR(SYS_LIBRARY_ERROR, cas_res.msg);
    }
    const int64_t new_wbc = cas_res.new_val;

    // Synchronize the ticket node payload via cross-client CAS (zero resurrection/regression)
    {
        TicketSyncRequirements sync_req{};
        sync_req.require_wbc = true;
        sync_req.min_wbc = new_wbc;
        sync_req.emit_trace = false;
        auto sync_err = cas_sync_ticket_node(
            *impl_,
            sid,
            sync_req,
            [](morphe::Buffer&) -> irods::error { return SUCCESS(); });
        if (!sync_err.ok()) {
            if (sync_err.code() != CAT_TICKET_INVALID) {
                cas_rollback_counter(*impl_, wbc_key, bytes);
            }
            return sync_err;
        }
    }
    impl_->trace_record_write_bytes(new_wbc);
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
    const int64_t ul = buf_opt->view().try_get_i64(0, "ul"_hk).value_or(0);
    const int64_t wfl = buf_opt->view().try_get_i64(0, "wfl"_hk).value_or(0);
    const std::string ttype(buf_opt->view().try_get_str(0, "t"_hk).value_or("read"));
    if (ul < 0) {
        return ERROR(CAT_TICKET_USES_EXCEEDED, "Invalid ticket uses limit");
    }

    const std::string uc_key = detail::ticket_counter_uc_key(sid);
    const std::string wfc_key = detail::ticket_counter_wfc_key(sid);

    std::string sess_key;
    bool should_record_session_file = false;
    int64_t new_wfc = 0;

    // RAII guard ensures in-flight session claim is released on any early error/rejection
    struct SessionClaimGuard {
        CatalogImpl* impl = nullptr;
        std::string* key = nullptr;
        bool active = false;

        void commit() {
            if (!active) return;
            {
                std::lock_guard<std::mutex> lk(impl->ticket_session_mu);
                impl->ticket_session_inflight.erase(*key);
                impl->ticket_session_files.insert(*key);
            }
            impl->ticket_session_cv.notify_all();
            active = false;
        }

        ~SessionClaimGuard() {
            if (!active) return;
            {
                std::lock_guard<std::mutex> lk(impl->ticket_session_mu);
                impl->ticket_session_inflight.erase(*key);
            }
            impl->ticket_session_cv.notify_all();
        }
    } session_claim{impl_.get(), &sess_key, false};

    // Advance wfc BEFORE uc for write tickets on a first-in-session file so an exhausted
    // write-file limit never creates transient CAT_TICKET_USES_EXCEEDED pressure on callers.
    if (ttype == "write" && data_id != 0) {
        sess_key = format_hex64(sid) + ":" + std::to_string(data_id);
        {
            std::unique_lock<std::mutex> lk(impl_->ticket_session_mu);
            impl_->ticket_session_cv.wait(lk, [&]() {
                return impl_->ticket_session_inflight.find(sess_key) ==
                       impl_->ticket_session_inflight.end();
            });
            if (impl_->ticket_session_files.find(sess_key) == impl_->ticket_session_files.end()) {
                impl_->ticket_session_inflight.insert(sess_key);
                session_claim.active = true;
                should_record_session_file = true;
            }
        }
        if (should_record_session_file) {
            const CasCounterResult wfc_res = cas_advance_counter(
                *impl_,
                sid,
                wfc_key,
                "wfc"_hk,
                1,
                [&](int64_t cur_wfc) noexcept {
                    return kernels::ticket_check_write_files(cur_wfc, wfl);
                });
            if (wfc_res.status == CasCounterStatus::Deleted) {
                purge_deleted_ticket_counters(*impl_, sid);
                return ERROR(CAT_TICKET_INVALID, wfc_res.msg);
            }
            if (wfc_res.status == CasCounterStatus::LimitExceeded) {
                return ERROR(CAT_TICKET_WRITE_USES_EXCEEDED, "Ticket write-file limit exceeded");
            }
            if (wfc_res.status != CasCounterStatus::Ok) {
                return ERROR(SYS_LIBRARY_ERROR, wfc_res.msg);
            }
            new_wfc = wfc_res.new_val;
        }
    }

    const CasCounterResult uc_res = cas_advance_counter(
        *impl_,
        sid,
        uc_key,
        "uc"_hk,
        1,
        [&](int64_t cur_uc) noexcept {
            return kernels::ticket_check_uses(cur_uc, ul);
        });
    if (uc_res.status != CasCounterStatus::Ok) {
        if (uc_res.status == CasCounterStatus::Deleted) {
            purge_deleted_ticket_counters(*impl_, sid);
            return ERROR(CAT_TICKET_INVALID, uc_res.msg);
        }
        if (should_record_session_file) {
            cas_rollback_counter(*impl_, wfc_key, 1);
        }
        if (uc_res.status == CasCounterStatus::LimitExceeded) {
            return ERROR(CAT_TICKET_USES_EXCEEDED, "Ticket uses limit exceeded");
        }
        return ERROR(SYS_LIBRARY_ERROR, uc_res.msg);
    }
    const int64_t new_uc = uc_res.new_val;

    // Synchronize the ticket node payload via cross-client CAS (zero resurrection/regression)
    {
        TicketSyncRequirements sync_req{};
        sync_req.require_uc = true;
        sync_req.min_uc = new_uc;
        sync_req.require_wfc = should_record_session_file;
        sync_req.min_wfc = new_wfc;
        sync_req.emit_trace = false;
        auto sync_err = cas_sync_ticket_node(
            *impl_,
            sid,
            sync_req,
            [](morphe::Buffer&) -> irods::error { return SUCCESS(); });
        if (!sync_err.ok()) {
            if (sync_err.code() != CAT_TICKET_INVALID) {
                cas_rollback_counter(*impl_, uc_key, 1);
                if (should_record_session_file) {
                    cas_rollback_counter(*impl_, wfc_key, 1);
                }
            }
            return sync_err;
        }
    }
    session_claim.commit();
    impl_->trace_use_ticket(new_uc);
    if (should_record_session_file) {
        impl_->trace_record_write_file(new_wfc);
    }
    return SUCCESS();
}

void CatalogStore::reset_ticket_session_state() {
    std::lock_guard<std::mutex> lk(impl_->ticket_session_mu);
    impl_->ticket_session_files.clear();
}

} // namespace irods::morphekvg_catalog
