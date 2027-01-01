#include "irods/morphekvg/binary_key.hpp"

#include <cctype>
#include <string>

namespace irods::morphekvg_catalog {

namespace {

bool iequals(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        const auto ca = static_cast<unsigned char>(a[i]);
        const auto cb = static_cast<unsigned char>(b[i]);
        if (std::tolower(ca) != std::tolower(cb)) {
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
    std::string buf;
    buf.reserve(1 + key.size());
    buf.push_back(static_cast<char>(static_cast<uint8_t>(type)));
    buf.append(key);
    const uint64_t hash = XXH3_64bits(buf.data(), buf.size());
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
