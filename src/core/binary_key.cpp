#include "irods/morphekvg/binary_key.hpp"

#include <array>
#include <cstring>
#include <vector>

namespace irods::morphekvg_catalog {

namespace {

constexpr unsigned char to_lower_ascii(unsigned char c) noexcept {
    return (c >= static_cast<unsigned char>('A') && c <= static_cast<unsigned char>('Z'))
               ? static_cast<unsigned char>(c - static_cast<unsigned char>('A') + static_cast<unsigned char>('a'))
               : c;
}

bool iequals(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        const auto ca = static_cast<unsigned char>(a[i]);
        const auto cb = static_cast<unsigned char>(b[i]);
        if (to_lower_ascii(ca) != to_lower_ascii(cb)) {
            return false;
        }
    }
    return true;
}

} // namespace

snowflake_id_t make_snowflake_id_from_key(
    uint16_t cluster_id,
    EntityType type,
    std::string_view key) {
    constexpr size_t kHeaderSize = 2;
    constexpr size_t kStackBufSize = 128;
    const size_t total_size = kHeaderSize + key.size();

    uint64_t hash = 0;
    if (total_size <= kStackBufSize) {
        std::array<uint8_t, kStackBufSize> stack_buf{};
        stack_buf[0] = 0x01u;
        stack_buf[1] = static_cast<uint8_t>(type);
        if (!key.empty()) {
            std::memcpy(stack_buf.data() + kHeaderSize, key.data(), key.size());
        }
        hash = XXH3_64bits(stack_buf.data(), total_size);
    } else {
        std::vector<uint8_t> heap_buf(total_size);
        heap_buf[0] = 0x01u;
        heap_buf[1] = static_cast<uint8_t>(type);
        std::memcpy(heap_buf.data() + kHeaderSize, key.data(), key.size());
        hash = XXH3_64bits(heap_buf.data(), total_size);
    }
    return morphekvg::FederationID::pack(cluster_id, hash);
}

std::optional<EntityType> parse_entity_type(std::string_view name) noexcept {
    if (iequals(name, "Zone"))          return EntityType::Zone;
    if (iequals(name, "User"))          return EntityType::User;
    if (iequals(name, "Group"))         return EntityType::Group;
    if (iequals(name, "Resource"))      return EntityType::Resource;
    if (iequals(name, "Collection"))    return EntityType::Collection;
    if (iequals(name, "DataObject"))    return EntityType::DataObject;
    if (iequals(name, "Replica"))       return EntityType::Replica;
    if (iequals(name, "Metadata"))      return EntityType::Metadata;
    if (iequals(name, "Access"))        return EntityType::Access;
    if (iequals(name, "Token"))         return EntityType::Token;
    if (iequals(name, "Rule"))          return EntityType::Rule;
    if (iequals(name, "SpecificQuery")) return EntityType::SpecificQuery;
    if (iequals(name, "Ticket"))        return EntityType::Ticket;
    return std::nullopt;
}

} // namespace irods::morphekvg_catalog
