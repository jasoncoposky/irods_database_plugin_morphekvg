#pragma once

#include "irods/morphekvg/binary_key.hpp"
#include "irods/morphekvg/catalog_models.hpp"
#include "irods/morphekvg/catalog_store.hpp"
#include "irods/morphekvg/dendron_query_compiler.hpp"
#include "irods/morphekvg/schema_tables.hpp"
#include "irods/morphekvg/telos_kernels.hpp"

#include "irods/rodsErrorTable.h"
#include "irods/rodsUser.h"

#include <dendron/trace_sink.hpp>
#include <morphe/morphe.hpp>
#include <morphekvg/mutation_batch.hpp>
#include <morphekvg/property_index.hpp>
#include <morphekvg/remote_client.hpp>
#include <morphekvg/rpc_protocol.hpp>
#include <xxhash.h>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace irods::morphekvg_catalog {

namespace detail {

inline constexpr size_t kMultiReadChunkSize = 256;
inline constexpr size_t kMutationBatchChunkSize = 512;
inline constexpr int kCatalogSchemaVersion = 12;

[[nodiscard]] inline int64_t now_epoch_i64() noexcept {
    const auto now = std::chrono::system_clock::now();
    return std::chrono::duration_cast<std::chrono::seconds>(now.time_since_epoch()).count();
}

[[nodiscard]] inline std::string format_epoch_ts(int64_t sec) {
    if (sec < 0) sec = 0;
    std::string raw = std::to_string(sec);
    if (raw.size() < 11) {
        return std::string(11 - raw.size(), '0') + raw;
    }
    return raw;
}

[[nodiscard]] inline std::string now_epoch_string() {
    return format_epoch_ts(now_epoch_i64());
}

[[nodiscard]] inline std::string normalize_path(std::string_view p) {
    while (p.size() > 1 && p.back() == '/') {
        p.remove_suffix(1);
    }
    return std::string(p);
}

[[nodiscard]] inline std::pair<std::string, std::string> split_parent_and_leaf(
    std::string_view norm_path) {
    if (norm_path.empty() || norm_path == "/") {
        return {"", "/"};
    }
    const size_t pos = norm_path.rfind('/');
    if (pos == std::string_view::npos) {
        return {"", std::string(norm_path)};
    }
    if (pos == 0) {
        return {"/", std::string(norm_path.substr(1))};
    }
    return {std::string(norm_path.substr(0, pos)), std::string(norm_path.substr(pos + 1))};
}

[[nodiscard]] inline std::optional<uint64_t> parse_u64_dec(std::string_view sv) noexcept {
    if (sv.empty() || sv.front() < '0' || sv.front() > '9') {
        return std::nullopt;
    }
    uint64_t val = 0;
    const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), val, 10);
    if (ec != std::errc{} || ptr != sv.data() + sv.size()) {
        return std::nullopt;
    }
    return val;
}

[[nodiscard]] inline std::optional<int64_t> parse_i64_dec(std::string_view sv) noexcept {
    if (sv.empty()) {
        return std::nullopt;
    }
    int64_t val = 0;
    const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), val, 10);
    if (ec != std::errc{} || ptr != sv.data() + sv.size()) {
        return std::nullopt;
    }
    return val;
}

[[nodiscard]] inline std::optional<uint64_t> parse_sid_value(std::string_view sv) noexcept {
    if (sv.size() == 16) {
        uint64_t val = 0;
        const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + 16, val, 16);
        if (ec == std::errc{} && ptr == sv.data() + 16) {
            return val;
        }
    }
    if (sv.size() == 8) {
        return unpack_u64_le(sv);
    }
    return parse_u64_dec(sv);
}

[[nodiscard]] inline snowflake_id_t make_replica_sid(uint16_t cluster_id,
                                                     data_id_t data_id,
                                                     uint32_t repl_num) {
    return make_snowflake_id_from_key(
        cluster_id, EntityType::Replica,
        std::to_string(data_id) + ":" + std::to_string(repl_num));
}

[[nodiscard]] inline snowflake_id_t make_access_sid(uint16_t cluster_id,
                                                    snowflake_id_t target_sid,
                                                    snowflake_id_t user_sid) {
    return make_snowflake_id_from_key(
        cluster_id, EntityType::Access,
        format_hex64(target_sid) + ":" + format_hex64(user_sid));
}

[[nodiscard]] inline snowflake_id_t make_scoped_sid(uint16_t cluster_id,
                                                    std::string_view ns,
                                                    std::string_view key) {
    std::string combined;
    combined.reserve(ns.size() + 1 + key.size());
    combined.append(ns);
    combined.push_back(':');
    combined.append(key);
    return make_snowflake_id_from_key(cluster_id, EntityType::Token, combined);
}

[[nodiscard]] inline std::string index_key_coll_parent_name(std::string_view parent_path,
                                                            std::string_view leaf_name) {
    const std::string joined = normalize_join_path(parent_path, leaf_name);
    std::string out;
    out.reserve(18 + joined.size());
    out.append("idx:Collection:pn:");
    out.append(joined);
    return out;
}

[[nodiscard]] inline std::string index_key_avu_entry(std::string_view attr,
                                                     std::string_view val,
                                                     snowflake_id_t meta_sid) {
    std::string out = index_key_avu_av(attr, val);
    out.push_back(':');
    out.append(format_hex64(meta_sid));
    return out;
}

[[nodiscard]] inline std::string ticket_counter_uc_key(snowflake_id_t sid) {
    std::string out;
    out.reserve(7 + 16);
    out.append("tkt:uc:");
    out.append(format_hex64(sid));
    return out;
}

[[nodiscard]] inline std::string ticket_counter_wfc_key(snowflake_id_t sid) {
    std::string out;
    out.reserve(8 + 16);
    out.append("tkt:wfc:");
    out.append(format_hex64(sid));
    return out;
}

[[nodiscard]] inline std::string ticket_counter_wbc_key(snowflake_id_t sid) {
    std::string out;
    out.reserve(8 + 16);
    out.append("tkt:wbc:");
    out.append(format_hex64(sid));
    return out;
}

[[nodiscard]] inline std::optional<EntityType> parse_avu_entity_type(std::string_view t) noexcept {
    if (t == "-d" || t == "d" || t == "D") return EntityType::DataObject;
    if (t == "-C" || t == "-c" || t == "C" || t == "c") return EntityType::Collection;
    if (t == "-u" || t == "u" || t == "U") return EntityType::User;
    if (t == "-R" || t == "-r" || t == "R" || t == "r") return EntityType::Resource;
    if (t == "-Z" || t == "-z" || t == "Z" || t == "z") return EntityType::Zone;
    const std::string up = compiler::ascii_to_upper(t);
    if (up == "DATA" || up == "DATAOBJECT" || up == "DATA_OBJECT") return EntityType::DataObject;
    if (up == "COLL" || up == "COLLECTION") return EntityType::Collection;
    if (up == "USER" || up == "GROUP") return EntityType::User;
    if (up == "RESC" || up == "RESOURCE") return EntityType::Resource;
    if (up == "ZONE") return EntityType::Zone;
    return parse_entity_type(t);
}

// ============================================================================
// Exact MorpheKVG PropertyIndex Key Synthesis (matches PropertyIndex bit-for-bit)
// ============================================================================

[[nodiscard]] inline std::string pidx_build_prefix(uint32_t kind,
                                                   std::string_view scope,
                                                   std::string_view attr) {
    if (scope.empty() || attr.empty()) {
        return {};
    }
    char stack_buf[256];
    const int64_t n = morphekvg::telos_abi::morphekvg_pidx_build_prefix(
        kind,
        morphekvg::as_slice(scope),
        morphekvg::as_slice(attr),
        morphekvg::as_mut_slice(stack_buf, sizeof(stack_buf)));
    if (n > 0) {
        return std::string(stack_buf, static_cast<size_t>(n));
    }
    const size_t cap = scope.size() + attr.size() + 32;
    std::string out(cap, '\0');
    const int64_t m = morphekvg::telos_abi::morphekvg_pidx_build_prefix(
        kind,
        morphekvg::as_slice(scope),
        morphekvg::as_slice(attr),
        morphekvg::as_mut_slice(out.data(), out.size()));
    if (m <= 0) {
        return {};
    }
    out.resize(static_cast<size_t>(m));
    return out;
}

[[nodiscard]] inline std::string pidx_str_key(std::string_view scope,
                                              std::string_view attr,
                                              std::string_view val,
                                              std::string_view entity_hex) {
    std::string k = pidx_build_prefix(0, scope, attr);
    if (k.empty()) return {};
    k.reserve(k.size() + val.size() + 1 + entity_hex.size());
    k.append(val);
    k.push_back(':');
    k.append(entity_hex);
    return k;
}

[[nodiscard]] inline std::string pidx_num_key(std::string_view scope,
                                              std::string_view attr,
                                              double num_val,
                                              std::string_view entity_hex) {
    std::string k = pidx_build_prefix(1, scope, attr);
    if (k.empty()) return {};
    const std::string hex16 = morphekvg::PropertyIndex::encode_sortable_double(num_val);
    k.reserve(k.size() + hex16.size() + 1 + entity_hex.size());
    k.append(hex16);
    k.push_back(':');
    k.append(entity_hex);
    return k;
}

[[nodiscard]] inline std::string pidx_unit_key(std::string_view scope,
                                               std::string_view attr,
                                               std::string_view unit,
                                               std::string_view entity_hex) {
    if (unit.empty()) return {};
    std::string k = pidx_build_prefix(2, scope, attr);
    if (k.empty()) return {};
    k.reserve(k.size() + unit.size() + 1 + entity_hex.size());
    k.append(unit);
    k.push_back(':');
    k.append(entity_hex);
    return k;
}

inline void append_avu_pidx_puts(morphekvg::MutationBatch& batch,
                                 std::string_view scope,
                                 std::string_view attr,
                                 std::string_view val,
                                 std::string_view unit,
                                 snowflake_id_t target_sid) {
    if (scope.empty() || attr.empty() || target_sid == 0) {
        return;
    }
    const std::string entity_hex = format_hex64(target_sid);
    if (const std::string sk = pidx_str_key(scope, attr, val, entity_hex); !sk.empty()) {
        batch.put_raw(sk, "{}");
    }
    if (const auto num = try_parse_strict_double(val)) {
        if (const std::string nk = pidx_num_key(scope, attr, *num, entity_hex); !nk.empty()) {
            batch.put_raw(nk, "{}");
        }
    }
    if (!unit.empty()) {
        if (const std::string uk = pidx_unit_key(scope, attr, unit, entity_hex); !uk.empty()) {
            batch.put_raw(uk, "{}");
        }
    }
}

[[nodiscard]] inline bool is_valid_lite3_object(std::span<const uint8_t> bytes) noexcept {
    if (bytes.data() == nullptr || bytes.size() < morphe::config::node_size) {
        return false;
    }
    morphe::PackedNodeLayout root{};
    std::memcpy(&root, bytes.data(), sizeof(root));
    const morphe::NodeView nv(&root);
    return nv.type() == morphe::Type::Object &&
           nv.key_count() <= morphe::config::node_key_count &&
           nv.size() <= bytes.size();
}

[[nodiscard]] inline bool is_valid_lite3_object(std::string_view bytes) noexcept {
    return is_valid_lite3_object(std::span<const uint8_t>(
        reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size()));
}

[[nodiscard]] inline bool is_valid_lite3_object(morphe::BufferView bv) noexcept {
    return is_valid_lite3_object(std::span<const uint8_t>(bv.data(), bv.size()));
}

[[nodiscard]] inline std::optional<morphe::Buffer> make_validated_buffer(std::string_view bytes) {
    if (!is_valid_lite3_object(bytes)) {
        return std::nullopt;
    }
    return morphe::Buffer(reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size());
}

inline void append_avu_pidx_dels(morphekvg::MutationBatch& batch,
                                 std::string_view scope,
                                 std::string_view attr,
                                 std::string_view val,
                                 std::string_view unit,
                                 snowflake_id_t target_sid) {
    if (scope.empty() || attr.empty() || target_sid == 0) {
        return;
    }
    const std::string entity_hex = format_hex64(target_sid);
    if (const std::string sk = pidx_str_key(scope, attr, val, entity_hex); !sk.empty()) {
        batch.del_raw(sk);
    }
    if (const auto num = try_parse_strict_double(val)) {
        if (const std::string nk = pidx_num_key(scope, attr, *num, entity_hex); !nk.empty()) {
            batch.del_raw(nk);
        }
    }
    if (!unit.empty()) {
        if (const std::string uk = pidx_unit_key(scope, attr, unit, entity_hex); !uk.empty()) {
            batch.del_raw(uk);
        }
    }
}

inline void remove_pidx_if_unshared(morphekvg::MutationBatch& batch,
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
        if (const std::string sk = pidx_str_key(scope, removed.attribute, removed.value, entity_hex);
            !sk.empty()) {
            batch.del_raw(sk);
        }
    }
    if (rem_num.has_value() && !share_num) {
        if (const std::string nk = pidx_num_key(scope, removed.attribute, *rem_num, entity_hex);
            !nk.empty()) {
            batch.del_raw(nk);
        }
    }
    if (!removed.units.empty() && !share_unit) {
        if (const std::string uk = pidx_unit_key(scope, removed.attribute, removed.units, entity_hex);
            !uk.empty()) {
            batch.del_raw(uk);
        }
    }
}

// ============================================================================
// ACL & CSV Helpers
// ============================================================================

[[nodiscard]] inline std::string canonical_access_level(std::string_view level) {
    std::string low;
    low.reserve(level.size());
    for (char c : level) {
        if (c >= 'A' && c <= 'Z') {
            low.push_back(static_cast<char>(c + ('a' - 'A')));
        } else if (c == ' ') {
            low.push_back('_');
        } else {
            low.push_back(c);
        }
    }
    if (low == "read") return "read_object";
    if (low == "write" || low == "modify") return "modify_object";
    if (low == "own" || low == "owner") return "own";
    if (low == "null" || low == "none" || low.empty()) return "null";
    return low;
}

[[nodiscard]] inline int access_level_rank(std::string_view level) {
    const std::string c = canonical_access_level(level);
    int64_t raw_rank = 0;
    if (c == "null") {
        raw_rank = 0;
    } else if (c == "read_metadata") {
        raw_rank = 1010;
    } else if (c == "read_object" || c == "read") {
        raw_rank = 1050;
    } else if (c == "create_metadata" || c == "modify_metadata" || c == "delete_metadata") {
        raw_rank = 1080;
    } else if (c == "create_object" || c == "modify_object" || c == "delete_object" ||
               c == "write") {
        raw_rank = 1120;
    } else if (c == "own") {
        raw_rank = 1200;
    } else if (const auto num = parse_i64_dec(c)) {
        raw_rank = *num;
    } else {
        raw_rank = 0;
    }
    return static_cast<int>(kernels::normalize_access_rank(raw_rank));
}

[[nodiscard]] inline std::vector<std::string> split_csv(std::string_view s) {
    std::vector<std::string> out;
    if (s.empty()) return out;
    size_t start = 0;
    while (start <= s.size()) {
        const size_t comma = s.find(',', start);
        const std::string_view part =
            (comma == std::string_view::npos) ? s.substr(start) : s.substr(start, comma - start);
        if (!part.empty()) {
            out.emplace_back(part);
        }
        if (comma == std::string_view::npos) break;
        start = comma + 1;
    }
    return out;
}

[[nodiscard]] inline std::string join_csv(const std::vector<std::string>& items) {
    std::string out;
    for (size_t i = 0; i < items.size(); ++i) {
        if (i > 0) out.push_back(',');
        out.append(items[i]);
    }
    return out;
}

inline void make_empty_rows_buffer(morphe::Buffer& out) {
    using namespace morphe::literals;
    out.clear();
    out.init_object();
    (void)out.set_arr(0, "rows"_hk);
}

// ============================================================================
// Thread-Local Path & Query Caches (invalidated by atomic write_generation)
// ============================================================================

struct PathCacheEntry {
    snowflake_id_t sid = 0;
    EntityType type = EntityType::Collection;
};

[[nodiscard]] std::optional<PathCacheEntry> tl_path_cache_get(uint64_t instance_id,
                                                              uint16_t cluster_id,
                                                              uint64_t gen,
                                                              std::string_view path);
void tl_path_cache_put(uint64_t instance_id,
                       uint16_t cluster_id,
                       uint64_t gen,
                       std::string_view path,
                       PathCacheEntry entry);

[[nodiscard]] std::optional<morphe::Buffer> tl_query_cache_get(uint64_t instance_id,
                                                               uint16_t cluster_id,
                                                               uint64_t gen,
                                                               std::string_view key);
void tl_query_cache_put(uint64_t instance_id,
                        uint16_t cluster_id,
                        uint64_t gen,
                        std::string_view key,
                        const morphe::Buffer& value);

void tl_caches_clear();

} // namespace detail

// ============================================================================
// CatalogImpl (shared pImpl across all 5 catalog translation units)
// ============================================================================

class CatalogImpl {
public:
    explicit CatalogImpl(CatalogConfig config);
    ~CatalogImpl();

    CatalogConfig cfg;
    mutable std::shared_mutex zone_mu;
    uint64_t instance_id = 0;
    std::unique_ptr<morphekvg::RemoteClient> client;
    std::atomic<bool> connected{false};
    std::atomic<uint64_t> rpc_count{0};
    compiler::DendronQueryCompiler query_compiler;

    std::mutex ticket_session_mu;
    std::condition_variable ticket_session_cv;
    std::unordered_set<std::string> ticket_session_files;
    std::unordered_set<std::string> ticket_session_inflight;
    std::mutex ticket_sync_mu;

    void purge_ticket_session_files(snowflake_id_t sid) {
        const std::string prefix = format_hex64(sid) + ":";
        std::lock_guard<std::mutex> lk(ticket_session_mu);
        for (auto it = ticket_session_files.begin(); it != ticket_session_files.end();) {
            if (it->rfind(prefix, 0) == 0) {
                it = ticket_session_files.erase(it);
            } else {
                ++it;
            }
        }
    }

    // Zero-overhead Specular NDJSON trace state (touched ONLY when dendron::trace::enabled())
    struct SpecularTraceState {
        std::mutex mu;
        int64_t uses = 0;
        int64_t write_files = 0;
        int64_t write_bytes = 0;
        int64_t seq = 0;
        int64_t prev_seq = 0;
        int64_t batch_version = 0;
        int64_t index_version = 0;
        bool ticket_active = false;
    } specular_trace;

    void emit_specular_locked(std::string_view action) noexcept {
        char json_buf[320];
        const int n = std::snprintf(
            json_buf,
            sizeof(json_buf),
            "{\"uses\":%lld,\"writeFiles\":%lld,\"writeBytes\":%lld,\"seq\":%lld,"
            "\"prevSeq\":%lld,\"batchVersion\":%lld,\"indexVersion\":%lld,\"ticketActive\":%s}",
            static_cast<long long>(specular_trace.uses),
            static_cast<long long>(specular_trace.write_files),
            static_cast<long long>(specular_trace.write_bytes),
            static_cast<long long>(specular_trace.seq),
            static_cast<long long>(specular_trace.prev_seq),
            static_cast<long long>(specular_trace.batch_version),
            static_cast<long long>(specular_trace.index_version),
            specular_trace.ticket_active ? "true" : "false");
        if (n > 0 && static_cast<size_t>(n) < sizeof(json_buf)) {
            dendron::trace::emit("CatalogConcurrency",
                                 "agent1",
                                 action,
                                 std::string_view(json_buf, static_cast<size_t>(n)));
        }
    }

    void trace_create_ticket(bool index_verified) noexcept {
        if (!dendron::trace::enabled()) [[likely]] {
            return;
        }
        std::lock_guard<std::mutex> lk(specular_trace.mu);
        specular_trace.ticket_active = true;
        specular_trace.uses = 0;
        specular_trace.write_files = 0;
        specular_trace.write_bytes = 0;
        ++specular_trace.batch_version;
        if (index_verified) {
            ++specular_trace.index_version;
        }
        emit_specular_locked("CreateTicket");
    }

    void trace_use_ticket(int64_t new_uses) noexcept {
        if (!dendron::trace::enabled()) [[likely]] {
            return;
        }
        std::lock_guard<std::mutex> lk(specular_trace.mu);
        specular_trace.uses = new_uses;
        emit_specular_locked("UseTicket");
    }

    void trace_record_write_file(int64_t new_write_files) noexcept {
        if (!dendron::trace::enabled()) [[likely]] {
            return;
        }
        std::lock_guard<std::mutex> lk(specular_trace.mu);
        specular_trace.write_files = new_write_files;
        emit_specular_locked("RecordWriteFile");
    }

    void trace_record_write_bytes(int64_t new_write_bytes) noexcept {
        if (!dendron::trace::enabled()) [[likely]] {
            return;
        }
        std::lock_guard<std::mutex> lk(specular_trace.mu);
        specular_trace.write_bytes = new_write_bytes;
        emit_specular_locked("RecordWriteBytes");
    }

    void trace_commit_batch(bool index_verified) noexcept {
        if (!dendron::trace::enabled()) [[likely]] {
            return;
        }
        std::lock_guard<std::mutex> lk(specular_trace.mu);
        ++specular_trace.batch_version;
        if (index_verified) {
            ++specular_trace.index_version;
        }
        emit_specular_locked("CommitBatch");
    }

    void trace_atomic_incr_seq(int64_t observed_seq) noexcept {
        if (!dendron::trace::enabled()) [[likely]] {
            return;
        }
        std::lock_guard<std::mutex> lk(specular_trace.mu);
        specular_trace.prev_seq = specular_trace.seq;
        specular_trace.seq = observed_seq;
        emit_specular_locked("AtomicIncrSeq");
    }

    void trace_delete_ticket(bool index_verified) noexcept {
        if (!dendron::trace::enabled()) [[likely]] {
            return;
        }
        std::lock_guard<std::mutex> lk(specular_trace.mu);
        specular_trace.ticket_active = false;
        specular_trace.uses = 0;
        specular_trace.write_files = 0;
        specular_trace.write_bytes = 0;
        ++specular_trace.batch_version;
        if (index_verified) {
            ++specular_trace.index_version;
        }
        emit_specular_locked("DeleteTicket");
    }

    [[nodiscard]] std::string local_zone() const {
        std::shared_lock<std::shared_mutex> lk(zone_mu);
        return cfg.local_zone_name;
    }

    void set_local_zone(std::string_view new_zone) {
        std::unique_lock<std::shared_mutex> lk(zone_mu);
        cfg.local_zone_name.assign(new_zone);
    }

    // ---- Tracked RemoteClient RPC wrappers ----

    [[nodiscard]] bool rpc_health(uint32_t cid) {
        if (!client) return false;
        rpc_count.fetch_add(1, std::memory_order_relaxed);
        return client->health(cid);
    }

    [[nodiscard]] std::optional<morphe::Buffer> rpc_get_node_payload(uint32_t cid, uint64_t vid) {
        if (!client) return std::nullopt;
        rpc_count.fetch_add(1, std::memory_order_relaxed);
        auto buf = client->get_node_payload(cid, vid);
        if (buf && !detail::is_valid_lite3_object(buf->view())) {
            return std::nullopt;
        }
        return buf;
    }

    [[nodiscard]] std::optional<std::string> rpc_get_node_payload_raw(uint32_t cid, uint64_t vid) {
        if (!client) return std::nullopt;
        rpc_count.fetch_add(1, std::memory_order_relaxed);
        return client->get_node_payload_raw(cid, vid);
    }

    [[nodiscard]] bool rpc_put_node(uint32_t cid, uint64_t vid, std::string_view payload) {
        if (!client) return false;
        rpc_count.fetch_add(1, std::memory_order_relaxed);
        return client->put_node(cid, vid, payload);
    }

    [[nodiscard]] bool rpc_del_node(uint32_t cid, uint64_t vid) {
        if (!client) return false;
        rpc_count.fetch_add(1, std::memory_order_relaxed);
        return client->del_node(cid, vid);
    }

    [[nodiscard]] bool rpc_execute_batch(uint32_t cid, const morphekvg::MutationBatch& batch) {
        if (!client) return false;
        if (batch.empty()) return true;
        rpc_count.fetch_add(1, std::memory_order_relaxed);
        return client->execute_batch(cid, batch);
    }

    [[nodiscard]] std::vector<uint64_t> rpc_get_neighbors(uint32_t cid,
                                                          uint64_t src,
                                                          std::string_view label,
                                                          double min_weight = -999999.0) {
        if (!client) return {};
        rpc_count.fetch_add(1, std::memory_order_relaxed);
        return client->get_neighbors(cid, src, label, min_weight);
    }

    [[nodiscard]] std::vector<uint64_t> rpc_get_in_neighbors(uint32_t cid,
                                                             uint64_t dst,
                                                             std::string_view label) {
        if (!client) return {};
        rpc_count.fetch_add(1, std::memory_order_relaxed);
        return client->get_in_neighbors(cid, dst, label);
    }

    [[nodiscard]] std::optional<std::string> rpc_get_raw_key(uint32_t cid, std::string_view key) {
        if (!client) return std::nullopt;
        rpc_count.fetch_add(1, std::memory_order_relaxed);
        return client->get_raw_key(cid, key);
    }

    [[nodiscard]] std::vector<std::pair<std::string, std::string>> rpc_get_prefix_entries(
        uint32_t cid,
        std::string_view prefix,
        size_t limit = 100000) {
        if (!client) return {};
        rpc_count.fetch_add(1, std::memory_order_relaxed);
        return client->get_prefix_entries(cid, prefix, limit);
    }

    [[nodiscard]] std::vector<std::string> rpc_scan_property_index(
        uint32_t cid,
        std::string_view scope,
        const morphekvg::PropertyQuery& q,
        size_t limit = 100000) {
        if (!client) return {};
        rpc_count.fetch_add(1, std::memory_order_relaxed);
        return client->scan_property_index(cid, scope, q, limit);
    }

    [[nodiscard]] int64_t rpc_atomic_incr(uint32_t cid, std::string_view key, int64_t delta = 1) {
        if (!client) {
            throw std::runtime_error("CatalogStore is not connected");
        }
        rpc_count.fetch_add(1, std::memory_order_relaxed);
        return client->atomic_incr(cid, key, delta);
    }

    [[nodiscard]] std::optional<std::vector<morphekvg::GraphReadResult>> rpc_execute_multi_read(
        uint32_t cid,
        std::span<const morphekvg::GraphReadOp> ops) {
        std::vector<morphekvg::GraphReadResult> all;
        if (!client) {
            return std::nullopt;
        }
        if (ops.empty()) {
            return all;
        }
        all.reserve(ops.size());
        for (size_t i = 0; i < ops.size(); i += detail::kMultiReadChunkSize) {
            const size_t n = std::min(detail::kMultiReadChunkSize, ops.size() - i);
            rpc_count.fetch_add(1, std::memory_order_relaxed);
            auto part = client->execute_multi_read(cid, ops.subspan(i, n));
            if (part.size() != n) {
                return std::nullopt;
            }
            for (auto& r : part) {
                all.push_back(std::move(r));
            }
        }
        return all;
    }

    [[nodiscard]] morphe::Buffer rpc_execute_dendron_query(
        uint32_t cid,
        morphe::BufferView envelope,
        morphekvg::RpcStatus* out_status = nullptr) {
        if (!client) {
            if (out_status) *out_status = morphekvg::RpcStatus::InternalError;
            return {};
        }
        rpc_count.fetch_add(1, std::memory_order_relaxed);
        return client->execute_dendron_query(cid, envelope, out_status);
    }

    // ---- Shared Commit / Batch Flushing ----

    struct TraceProbe {
        bool has_raw = false;
        bool expect_present = true;
        std::string raw_key;
        bool has_node = false;
        uint64_t node_id = 0;
    };

    [[nodiscard]] TraceProbe capture_trace_probe(const morphekvg::MutationBatch& batch) const {
        TraceProbe probe;
        const size_t n = batch.size();
        for (size_t i = n; i > 0; --i) {
            const auto item = batch.get(i - 1);
            if ((item.op == morphekvg::MutationOp::PutRaw ||
                 item.op == morphekvg::MutationOp::CasRaw) &&
                !item.key.empty()) {
                probe.has_raw = true;
                probe.expect_present = true;
                probe.raw_key.assign(item.key);
                return probe;
            }
            if (item.op == morphekvg::MutationOp::DelRaw && !item.key.empty()) {
                probe.has_raw = true;
                probe.expect_present = false;
                probe.raw_key.assign(item.key);
                return probe;
            }
            if (!probe.has_node &&
                (item.op == morphekvg::MutationOp::PutNode ||
                 item.op == morphekvg::MutationOp::DelNode) &&
                item.src != 0) {
                probe.has_node = true;
                probe.expect_present = (item.op == morphekvg::MutationOp::PutNode);
                probe.node_id = item.src;
            }
        }
        return probe;
    }

    [[nodiscard]] bool verify_trace_probe(const TraceProbe& probe) {
        if (probe.has_raw) {
            const auto raw = rpc_get_raw_key(cfg.local_cluster_id, probe.raw_key);
            return probe.expect_present ? raw.has_value() : !raw.has_value();
        }
        if (probe.has_node) {
            const auto node = rpc_get_node_payload_raw(cfg.local_cluster_id, probe.node_id);
            return probe.expect_present ? node.has_value() : !node.has_value();
        }
        return true;
    }

    [[nodiscard]] bool commit_batch(morphekvg::MutationBatch& batch, bool emit_trace = true) {
        if (batch.empty()) {
            return true;
        }
        const bool want_trace = emit_trace && dendron::trace::enabled();
        TraceProbe probe;
        if (want_trace) [[unlikely]] {
            probe = capture_trace_probe(batch);
        }
        const bool ok = rpc_execute_batch(cfg.local_cluster_id, batch);
        batch.clear();
        if (ok) {
            CatalogStore::bump_write_generation();
            if (want_trace) [[unlikely]] {
                trace_commit_batch(verify_trace_probe(probe));
            }
        }
        return ok;
    }

    [[nodiscard]] bool flush_if_chunk_full(morphekvg::MutationBatch& batch,
                                           size_t chunk_limit = detail::kMutationBatchChunkSize,
                                           bool emit_trace = true) {
        if (batch.size() < chunk_limit) {
            return true;
        }
        return commit_batch(batch, emit_trace);
    }

    [[nodiscard]] uint16_t local_cluster() const noexcept {
        return cfg.local_cluster_id;
    }

    [[nodiscard]] snowflake_id_t make_local_id(EntityType type, uint64_t irods_id) const noexcept {
        return make_snowflake_id(cfg.local_cluster_id, type, irods_id);
    }
};

namespace detail {

struct AttachedAvu {
    snowflake_id_t meta_sid = 0;
    avu data;
};

[[nodiscard]] inline std::optional<std::vector<AttachedAvu>> fetch_attached_avus(
    CatalogImpl& impl,
    snowflake_id_t target_sid) {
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
    auto res_opt = impl.rpc_execute_multi_read(impl.local_cluster(), ops);
    if (!res_opt) {
        return std::nullopt;
    }
    const auto& res = *res_opt;
    out.reserve(meta_sids.size());
    for (size_t i = 0; i < meta_sids.size(); ++i) {
        if (res[i].found && !res[i].bytes.empty()) {
            if (auto mb = make_validated_buffer(res[i].bytes)) {
                out.push_back(AttachedAvu{meta_sids[i], deserialize_avu(mb->view())});
            }
        }
    }
    return out;
}

} // namespace detail

} // namespace irods::morphekvg_catalog
