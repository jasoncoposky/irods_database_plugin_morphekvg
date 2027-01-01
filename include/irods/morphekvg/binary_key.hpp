#pragma once

#include <morphekvg/morphekvg.hpp>
#include <xxhash.h>

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace irods::morphekvg_catalog {

/// All 13 iRODS catalog entity types represented as vertices in MorpheKVG.
enum class EntityType : uint8_t {
    Zone = 1,
    User = 2,
    Group = 3,
    Resource = 4,
    Collection = 5,
    DataObject = 6,
    Replica = 7,
    Metadata = 8,
    Access = 9,
    Token = 10,
    Rule = 11,
    SpecificQuery = 12,
    Ticket = 13,
};

/// 64-bit Federated Snowflake ID: [16-bit cluster_id | 48-bit local hash].
using snowflake_id_t = uint64_t;

/// Strongly-named numeric iRODS entity ID aliases.
using data_id_t = uint64_t;
using coll_id_t = uint64_t;
using user_id_t = uint64_t;
using resc_id_t = uint64_t;
using zone_id_t = uint64_t;
using meta_id_t = uint64_t;
using rule_id_t = uint64_t;
using ticket_id_t = uint64_t;

/// Pack a 64-bit unsigned integer into an 8-byte little-endian string.
[[nodiscard]] inline std::string pack_u64_le(uint64_t value) {
    std::string out(8, '\0');
    out[0] = static_cast<char>(value & 0xFFu);
    out[1] = static_cast<char>((value >> 8) & 0xFFu);
    out[2] = static_cast<char>((value >> 16) & 0xFFu);
    out[3] = static_cast<char>((value >> 24) & 0xFFu);
    out[4] = static_cast<char>((value >> 32) & 0xFFu);
    out[5] = static_cast<char>((value >> 40) & 0xFFu);
    out[6] = static_cast<char>((value >> 48) & 0xFFu);
    out[7] = static_cast<char>((value >> 56) & 0xFFu);
    return out;
}

/// Unpack an 8-byte little-endian string back into a 64-bit unsigned integer.
[[nodiscard]] inline std::optional<uint64_t> unpack_u64_le(std::string_view bytes) noexcept {
    if (bytes.size() != 8) {
        return std::nullopt;
    }
    const auto* p = reinterpret_cast<const uint8_t*>(bytes.data());
    return (static_cast<uint64_t>(p[0])) |
           (static_cast<uint64_t>(p[1]) << 8) |
           (static_cast<uint64_t>(p[2]) << 16) |
           (static_cast<uint64_t>(p[3]) << 24) |
           (static_cast<uint64_t>(p[4]) << 32) |
           (static_cast<uint64_t>(p[5]) << 40) |
           (static_cast<uint64_t>(p[6]) << 48) |
           (static_cast<uint64_t>(p[7]) << 56);
}

/// Format a 64-bit unsigned integer as fixed 16-char lowercase hexadecimal.
[[nodiscard]] inline std::string format_hex64(uint64_t value) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out(16, '0');
    for (int i = 15; i >= 0; --i) {
        out[static_cast<size_t>(i)] = kHex[value & 0xFu];
        value >>= 4;
    }
    return out;
}

/// Deterministically derive a 16-bit cluster ID from a zone name.
[[nodiscard]] inline uint16_t calculate_cluster_id(std::string_view zone_name) noexcept {
    return static_cast<uint16_t>(XXH32(zone_name.data(), zone_name.size(), 0) & 0xFFFFu);
}

/// Deterministically construct a 64-bit Federated Snowflake ID from (cluster_id, EntityType, irods_id).
/// Hashes a fixed 10-byte buffer [0x00 domain_tag | u8 entity_type | u64_le irods_id] via XXH3_64bits,
/// guaranteeing endianness independence, domain separation from string-keyed IDs, and distinct IDs
/// across EntityTypes even for equal numeric IDs.
[[nodiscard]] inline snowflake_id_t make_snowflake_id(
    uint16_t cluster_id,
    EntityType type,
    uint64_t irods_id) noexcept {
    std::array<uint8_t, 10> buf{};
    buf[0] = 0x00u;
    buf[1] = static_cast<uint8_t>(type);
    buf[2] = static_cast<uint8_t>(irods_id & 0xFFu);
    buf[3] = static_cast<uint8_t>((irods_id >> 8) & 0xFFu);
    buf[4] = static_cast<uint8_t>((irods_id >> 16) & 0xFFu);
    buf[5] = static_cast<uint8_t>((irods_id >> 24) & 0xFFu);
    buf[6] = static_cast<uint8_t>((irods_id >> 32) & 0xFFu);
    buf[7] = static_cast<uint8_t>((irods_id >> 40) & 0xFFu);
    buf[8] = static_cast<uint8_t>((irods_id >> 48) & 0xFFu);
    buf[9] = static_cast<uint8_t>((irods_id >> 56) & 0xFFu);
    const uint64_t hash = XXH3_64bits(buf.data(), buf.size());
    return morphekvg::FederationID::pack(cluster_id, hash);
}

/// Deterministically construct a 64-bit Federated Snowflake ID from (cluster_id, EntityType, string key).
[[nodiscard]] snowflake_id_t make_snowflake_id_from_key(
    uint16_t cluster_id,
    EntityType type,
    std::string_view key);

/// Extract the 16-bit cluster ID from a Snowflake ID.
[[nodiscard]] inline uint16_t extract_cluster_id(snowflake_id_t id) noexcept {
    return morphekvg::FederationID::get_cluster(id);
}

/// Extract the 48-bit local node hash from a Snowflake ID.
[[nodiscard]] inline uint64_t extract_local_hash(snowflake_id_t id) noexcept {
    return morphekvg::FederationID::get_local_hash(id);
}

/// Return the canonical string name of an EntityType.
[[nodiscard]] constexpr std::string_view entity_type_name(EntityType type) noexcept {
    switch (type) {
        case EntityType::Zone:          return "Zone";
        case EntityType::User:          return "User";
        case EntityType::Group:         return "Group";
        case EntityType::Resource:      return "Resource";
        case EntityType::Collection:    return "Collection";
        case EntityType::DataObject:    return "DataObject";
        case EntityType::Replica:       return "Replica";
        case EntityType::Metadata:      return "Metadata";
        case EntityType::Access:        return "Access";
        case EntityType::Token:         return "Token";
        case EntityType::Rule:          return "Rule";
        case EntityType::SpecificQuery: return "SpecificQuery";
        case EntityType::Ticket:        return "Ticket";
    }
    return "Unknown";
}

/// Parse a canonical EntityType name (case-insensitive). Returns std::nullopt on unrecognized input.
[[nodiscard]] std::optional<EntityType> parse_entity_type(std::string_view name) noexcept;

// ============================================================================
// Canonical Secondary Index Key Builders (shared by compiler & catalog)
// ============================================================================

namespace detail {

[[nodiscard]] inline std::string normalize_join_path(std::string_view coll_path,
                                                     std::string_view leaf_name) {
    while (coll_path.size() > 1 && coll_path.back() == '/') {
        coll_path.remove_suffix(1);
    }
    if (coll_path.empty()) {
        return std::string(leaf_name);
    }
    std::string out;
    if (coll_path == "/") {
        out.reserve(1 + leaf_name.size());
        out.push_back('/');
        out.append(leaf_name);
        return out;
    }
    out.reserve(coll_path.size() + 1 + leaf_name.size());
    out.append(coll_path);
    out.push_back('/');
    out.append(leaf_name);
    return out;
}

} // namespace detail

/// Exact numeric ID index key: "idx:<Entity>:id:<irods_id>"
[[nodiscard]] inline std::string index_key_id(EntityType type, uint64_t irods_id) {
    const std::string_view tname = entity_type_name(type);
    const std::string id_str = std::to_string(irods_id);
    std::string out;
    out.reserve(4 + tname.size() + 4 + id_str.size());
    out.append("idx:");
    out.append(tname);
    out.append(":id:");
    out.append(id_str);
    return out;
}

/// Exact name index key: "idx:<Entity>:n:<name>"
[[nodiscard]] inline std::string index_key_name(EntityType type, std::string_view name) {
    const std::string_view tname = entity_type_name(type);
    std::string out;
    out.reserve(4 + tname.size() + 3 + name.size());
    out.append("idx:");
    out.append(tname);
    out.append(":n:");
    out.append(name);
    return out;
}

/// Type-scan prefix key: "idx:type:<Entity>:"
[[nodiscard]] inline std::string index_key_type_prefix(EntityType type) {
    const std::string_view tname = entity_type_name(type);
    std::string out;
    out.reserve(9 + tname.size() + 1);
    out.append("idx:type:");
    out.append(tname);
    out.push_back(':');
    return out;
}

/// Type-scan entry key: "idx:type:<Entity>:<hex16(sid)>"
[[nodiscard]] inline std::string index_key_type_entry(EntityType type, snowflake_id_t sid) {
    std::string out = index_key_type_prefix(type);
    out.append(format_hex64(sid));
    return out;
}

/// Collection path index key: "idx:Collection:path:<full_path>"
[[nodiscard]] inline std::string index_key_coll_path(std::string_view full_path) {
    while (full_path.size() > 1 && full_path.back() == '/') {
        full_path.remove_suffix(1);
    }
    std::string out;
    out.reserve(20 + full_path.size());
    out.append("idx:Collection:path:");
    out.append(full_path);
    return out;
}

/// DataObject exact composite path key: "idx:DataObject:path:<coll_path>/<data_name>"
[[nodiscard]] inline std::string index_key_data_path(std::string_view coll_path,
                                                     std::string_view data_name) {
    const std::string joined = detail::normalize_join_path(coll_path, data_name);
    std::string out;
    out.reserve(20 + joined.size());
    out.append("idx:DataObject:path:");
    out.append(joined);
    return out;
}

/// DataObject parent+name subtree scan key: "idx:DataObject:pn:<coll_path>/<data_name>"
[[nodiscard]] inline std::string index_key_data_parent_name(std::string_view coll_path,
                                                            std::string_view data_name) {
    const std::string joined = detail::normalize_join_path(coll_path, data_name);
    std::string out;
    out.reserve(18 + joined.size());
    out.append("idx:DataObject:pn:");
    out.append(joined);
    return out;
}

/// AVU attribute scan prefix (length-prefixed to prevent separator injection):
/// "idx:Metadata:av:<attr.size()>:<attr>\x1f"
[[nodiscard]] inline std::string index_key_avu_attr_prefix(std::string_view attr) {
    const std::string len_str = std::to_string(attr.size());
    std::string out;
    out.reserve(16 + len_str.size() + 1 + attr.size() + 1);
    out.append("idx:Metadata:av:");
    out.append(len_str);
    out.push_back(':');
    out.append(attr);
    out.push_back('\x1f');
    return out;
}

/// AVU attribute+value secondary index key (length-prefixed to prevent separator injection):
/// "idx:Metadata:av:<attr.size()>:<attr>\x1f<value>"
[[nodiscard]] inline std::string index_key_avu_av(std::string_view attr,
                                                  std::string_view value) {
    const std::string len_str = std::to_string(attr.size());
    std::string out;
    out.reserve(16 + len_str.size() + 1 + attr.size() + 1 + value.size());
    out.append("idx:Metadata:av:");
    out.append(len_str);
    out.push_back(':');
    out.append(attr);
    out.push_back('\x1f');
    out.append(value);
    return out;
}

/// Ticket string lookup index key: "idx:Ticket:str:<ticket_str>"
[[nodiscard]] inline std::string index_key_ticket_str(std::string_view ticket_str) {
    std::string out;
    out.reserve(15 + ticket_str.size());
    out.append("idx:Ticket:str:");
    out.append(ticket_str);
    return out;
}

/// MorpheKVG PropertyIndex scope name for AVUs attached to a target entity type: "avu:<Entity>"
[[nodiscard]] inline std::string avu_property_scope(EntityType target_type) {
    const std::string_view tname = entity_type_name(target_type);
    std::string out;
    out.reserve(4 + tname.size());
    out.append("avu:");
    out.append(tname);
    return out;
}

} // namespace irods::morphekvg_catalog
