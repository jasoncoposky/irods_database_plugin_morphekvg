#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>

namespace irods::morphekvg_catalog::compiler {

/// Mapping from an iRODS GenQuery1/GenQuery2 column to a MorpheKVG graph entity & field key.
struct GraphMap {
    std::string_view entity_type;
    std::string_view field_key;
    bool is_numeric = false;
};

/// Single directed edge hop in a multi-hop graph traversal route.
struct PathStep {
    enum class Direction : uint8_t {
        Out = 0,
        In = 1,
    };

    Direction dir = Direction::Out;
    std::string_view edge_label;
    std::string_view target_type;
};

/// Locale-independent ASCII-only uppercasing helper (transforms only 'a'..'z').
[[nodiscard]] std::string ascii_to_upper(std::string_view input);

/// Complete GenQuery1 integer column ID (`COL_*`) -> `GraphMap` table.
[[nodiscard]] const std::unordered_map<int, GraphMap>& column_id_map() noexcept;

/// Complete GenQuery2 column name (~270+ columns) -> `GraphMap` table.
[[nodiscard]] const std::unordered_map<std::string_view, GraphMap>& column_name_map() noexcept;

/// Complete DML / SQL table / alias -> canonical MorpheKVG entity type map.
[[nodiscard]] const std::unordered_map<std::string_view, std::string_view>& dml_entity_map() noexcept;

/// Case-insensitive (ASCII-only) lookup of a GenQuery2 column name.
[[nodiscard]] const GraphMap* resolve_column(std::string_view col_name) noexcept;

/// Lookup of a GenQuery1 integer `COL_*` ID.
[[nodiscard]] const GraphMap* resolve_column_id(int col_id) noexcept;

/// Case-insensitive (ASCII-only) lookup mapping SQL table or logical entity name
/// (e.g. `R_DATA_MAIN`, `DATA_OBJECT`, `Collection`) to canonical MorpheKVG entity type.
/// Returns empty `std::string_view` if unrecognized.
[[nodiscard]] std::string_view resolve_dml_entity(std::string_view raw_entity) noexcept;

/// Returns the shortest directed multi-hop graph route from `src` entity type to `dst` entity type.
/// Returns an empty span if `src == dst` or no route exists.
[[nodiscard]] std::span<const PathStep> find_route(std::string_view src,
                                                   std::string_view dst) noexcept;

/// Maps an AVU metadata column name (`META_DATA_*`, `META_COLL_*`, `META_USER_*`, `META_RESC_*`,
/// `META_ZONE_*`) to its target catalog entity type (`DataObject`, `Collection`, `User`,
/// `Resource`, `Zone`). Returns empty `std::string_view` if not an AVU column.
[[nodiscard]] std::string_view avu_target_entity_for_column(std::string_view col_name) noexcept;

/// Maps a DML column name (GenQuery2 column name or raw SQL column name) for `entity_type`
/// to its canonical MorpheKVG node property key.
[[nodiscard]] std::string map_dml_column(std::string_view entity_type,
                                         std::string_view col_name);

} // namespace irods::morphekvg_catalog::compiler
