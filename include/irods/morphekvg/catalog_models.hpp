#pragma once

#include "irods/morphekvg/binary_key.hpp"

#include <morphe/morphe.hpp>

#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace irods::morphekvg_catalog {

struct data_object {
    data_id_t id = 0;
    coll_id_t coll_id = 0;
    std::string name;
    std::string coll_name;
    std::string full_path;
    std::string owner_name;
    std::string owner_zone;
    std::string type;
    uint64_t size = 0;
    std::string version;
    std::string mode;
    std::string expiry;
    std::string status;
    std::string checksum;
    std::string comments;
    std::string create_ts;
    std::string modify_ts;
};

struct replica {
    data_id_t data_id = 0;
    uint32_t replica_number = 0;
    resc_id_t resource_id = 0;
    std::string physical_path;
    std::string resc_hier;
    std::string status;
    std::string checksum;
    std::string modify_ts;
    std::string access_time;
    int64_t size = 0;
    std::string comments;
};

struct collection {
    coll_id_t id = 0;
    coll_id_t parent_id = 0;
    std::string name;
    std::string parent_name;
    std::string owner_name;
    std::string owner_zone;
    std::string inheritance;
    std::string type;
    std::string info1;
    std::string info2;
    std::string comments;
    std::string create_ts;
    std::string modify_ts;
};

struct user {
    user_id_t id = 0;
    std::string name;
    std::string zone;
    std::string type; // rodsuser, rodsadmin, rodsgroup, etc.
    std::string dn;
    std::string info;
    std::string comment;
    std::string create_ts;
    std::string modify_ts;
};

struct resource {
    resc_id_t id = 0;
    std::string name;
    std::string type;
    std::string location;
    std::string vault_path;
    std::string context;
    std::string comments;
    std::string free_space;
    int status = 0; // 0 = up, 1 = down
    std::string create_ts;
    std::string modify_ts;
};

struct avu {
    meta_id_t id = 0;
    std::string attribute;
    std::string value;
    std::string units;
    std::string create_ts;
    std::string modify_ts;
};

struct zone {
    zone_id_t id = 0;
    std::string name;
    std::string type;
    std::string connection;
    std::string comment;
    std::string create_ts;
    std::string modify_ts;
};

struct rule_exec {
    rule_id_t id = 0;
    std::string name;
    std::string rei_file_path;
    std::string user_name;
    std::string address;
    std::string exec_time;
    std::string frequency;
    std::string priority{"5"};
    std::string last_exec_time;
    std::string status;
    std::string estimate;
    std::string notification_addr;
    std::string context;
    std::string lock_host;
    std::string lock_host_pid;
    std::string lock_time;
};

struct AclEntry {
    std::string user_name;
    std::string zone_name;
    std::string access_name;
    std::string user_type;
};

struct FederatedZone {
    std::string name;
    uint16_t cluster_id = 0;
    std::string endpoint;
};

struct CatalogConfig {
    std::vector<std::string> endpoints{"tcp://127.0.0.1:5555"};
    uint16_t local_cluster_id = 1;
    std::string local_zone_name = "tempZone";
    std::string admin_user = "rods";
    std::string default_resource = "demoResc";
    std::string default_resource_vault;
    int rpc_timeout_ms = 5000;
    bool enable_local_cache = false;
    std::vector<FederatedZone> federated_zones;
};

/// Zero-copy tabular result wrapper over flat-row Morphe buffers (`{"rows": [[...], ...]}`
/// or root-level `[[...], ...]`), with optional owned-vector fallback for in-process callers.
struct ResultSet {
    morphe::Buffer raw_buffer;
    std::vector<size_t> row_offsets;
    std::vector<std::string> columns;
    std::vector<std::vector<std::string>> rows;

    void clear() noexcept {
        raw_buffer.clear();
        row_offsets.clear();
        columns.clear();
        rows.clear();
    }

    void bind_buffer(morphe::Buffer&& buf, std::vector<std::string> col_names = {}) {
        using namespace morphe::literals;
        raw_buffer = std::move(buf);
        row_offsets.clear();
        rows.clear();
        columns = std::move(col_names);

        if (raw_buffer.size() < morphe::config::node_size) {
            return;
        }
        const morphe::BufferView bv = raw_buffer.view();
        morphe::PackedNodeLayout root{};
        std::memcpy(&root, bv.data(), sizeof(root));
        const morphe::NodeView root_nv(&root);

        std::optional<size_t> rows_arr_ofs;
        if (root_nv.type() == morphe::Type::Object) {
            rows_arr_ofs = bv.try_get_arr(0, "rows"_hk);
        } else if (root_nv.type() == morphe::Type::Array) {
            rows_arr_ofs = 0;
        }

        if (!rows_arr_ofs) {
            return;
        }
        const uint32_t nrows = bv.arr_size(*rows_arr_ofs);
        const size_t max_possible_rows = bv.size() / morphe::config::node_size;
        if (nrows > max_possible_rows) {
            return;
        }
        row_offsets.reserve(nrows);
        for (uint32_t i = 0; i < nrows; ++i) {
            if (auto r_ofs = bv.arr_try_get_arr(*rows_arr_ofs, i)) {
                row_offsets.push_back(*r_ofs);
            }
        }
    }

    [[nodiscard]] size_t row_count() const noexcept {
        return !row_offsets.empty() ? row_offsets.size() : rows.size();
    }

    [[nodiscard]] bool empty() const noexcept {
        return row_count() == 0;
    }

    [[nodiscard]] size_t col_count() const noexcept {
        if (!columns.empty()) {
            return columns.size();
        }
        if (!row_offsets.empty()) {
            return raw_buffer.view().arr_size(row_offsets[0]);
        }
        if (!rows.empty()) {
            return rows[0].size();
        }
        return 0;
    }

    [[nodiscard]] std::string_view get_field(size_t row, size_t col_idx) const noexcept {
        if (col_idx > std::numeric_limits<uint32_t>::max()) {
            return {};
        }
        if (row < row_offsets.size()) {
            const morphe::BufferView bv = raw_buffer.view();
            if (auto sv = bv.arr_try_get_str(row_offsets[row], static_cast<uint32_t>(col_idx))) {
                return *sv;
            }
            return {};
        }
        if (row < rows.size() && col_idx < rows[row].size()) {
            return rows[row][col_idx];
        }
        return {};
    }

    [[nodiscard]] std::string_view get_field(size_t row, std::string_view col_name) const noexcept {
        for (size_t i = 0; i < columns.size(); ++i) {
            if (columns[i] == col_name) {
                return get_field(row, i);
            }
        }
        return {};
    }
};

// ============================================================================
// Morphe (Lite3) Serialization / Deserialization Helpers
// ============================================================================

[[nodiscard]] inline morphe::Buffer serialize_data_object(const data_object& obj) {
    using namespace morphe::literals;
    morphe::Buffer buf;
    buf.init_object();
    buf.set_i64(0, "id"_hk, static_cast<int64_t>(obj.id));
    buf.set_i64(0, "cid"_hk, static_cast<int64_t>(obj.coll_id));
    buf.set_str(0, "n"_hk, obj.name);
    buf.set_str(0, "pn"_hk, obj.coll_name);
    buf.set_str(0, "fp"_hk, obj.full_path);
    buf.set_str(0, "own"_hk, obj.owner_name);
    buf.set_str(0, "oz"_hk, obj.owner_zone);
    buf.set_str(0, "t"_hk, obj.type);
    buf.set_i64(0, "sz"_hk, static_cast<int64_t>(obj.size));
    buf.set_str(0, "v"_hk, obj.version);
    buf.set_str(0, "m"_hk, obj.mode);
    buf.set_str(0, "exp"_hk, obj.expiry);
    buf.set_str(0, "st"_hk, obj.status);
    buf.set_str(0, "cs"_hk, obj.checksum);
    buf.set_str(0, "c"_hk, obj.comments);
    buf.set_str(0, "ct"_hk, obj.create_ts);
    buf.set_str(0, "mt"_hk, obj.modify_ts);
    return buf;
}

[[nodiscard]] inline data_object deserialize_data_object(morphe::BufferView bv) {
    using namespace morphe::literals;
    data_object obj;
    if (bv.size() < morphe::config::node_size) return obj;
    if (auto v = bv.try_get_i64(0, "id"_hk))  obj.id = static_cast<data_id_t>(*v);
    if (auto v = bv.try_get_i64(0, "cid"_hk)) obj.coll_id = static_cast<coll_id_t>(*v);
    if (auto v = bv.try_get_str(0, "n"_hk))   obj.name.assign(*v);
    if (auto v = bv.try_get_str(0, "pn"_hk))  obj.coll_name.assign(*v);
    if (auto v = bv.try_get_str(0, "fp"_hk))  obj.full_path.assign(*v);
    if (auto v = bv.try_get_str(0, "own"_hk)) obj.owner_name.assign(*v);
    if (auto v = bv.try_get_str(0, "oz"_hk))  obj.owner_zone.assign(*v);
    if (auto v = bv.try_get_str(0, "t"_hk))   obj.type.assign(*v);
    if (auto v = bv.try_get_i64(0, "sz"_hk))  obj.size = static_cast<uint64_t>(*v);
    if (auto v = bv.try_get_str(0, "v"_hk))   obj.version.assign(*v);
    if (auto v = bv.try_get_str(0, "m"_hk))   obj.mode.assign(*v);
    if (auto v = bv.try_get_str(0, "exp"_hk)) obj.expiry.assign(*v);
    if (auto v = bv.try_get_str(0, "st"_hk))  obj.status.assign(*v);
    if (auto v = bv.try_get_str(0, "cs"_hk))  obj.checksum.assign(*v);
    if (auto v = bv.try_get_str(0, "c"_hk))   obj.comments.assign(*v);
    if (auto v = bv.try_get_str(0, "ct"_hk))  obj.create_ts.assign(*v);
    if (auto v = bv.try_get_str(0, "mt"_hk))  obj.modify_ts.assign(*v);
    return obj;
}

[[nodiscard]] inline morphe::Buffer serialize_replica(const replica& repl) {
    using namespace morphe::literals;
    morphe::Buffer buf;
    buf.init_object();
    buf.set_i64(0, "did"_hk, static_cast<int64_t>(repl.data_id));
    buf.set_i64(0, "rn"_hk, static_cast<int64_t>(repl.replica_number));
    buf.set_i64(0, "rid"_hk, static_cast<int64_t>(repl.resource_id));
    buf.set_str(0, "pp"_hk, repl.physical_path);
    buf.set_str(0, "rh"_hk, repl.resc_hier);
    buf.set_str(0, "st"_hk, repl.status);
    buf.set_str(0, "cs"_hk, repl.checksum);
    buf.set_str(0, "mt"_hk, repl.modify_ts);
    buf.set_str(0, "at"_hk, repl.access_time);
    buf.set_i64(0, "sz"_hk, repl.size);
    buf.set_str(0, "c"_hk, repl.comments);
    return buf;
}

[[nodiscard]] inline replica deserialize_replica(morphe::BufferView bv) {
    using namespace morphe::literals;
    replica repl;
    if (bv.size() < morphe::config::node_size) return repl;
    if (auto v = bv.try_get_i64(0, "did"_hk)) repl.data_id = static_cast<data_id_t>(*v);
    if (auto v = bv.try_get_i64(0, "rn"_hk))  repl.replica_number = static_cast<uint32_t>(*v);
    if (auto v = bv.try_get_i64(0, "rid"_hk)) repl.resource_id = static_cast<resc_id_t>(*v);
    if (auto v = bv.try_get_str(0, "pp"_hk))  repl.physical_path.assign(*v);
    if (auto v = bv.try_get_str(0, "rh"_hk))  repl.resc_hier.assign(*v);
    if (auto v = bv.try_get_str(0, "st"_hk))  repl.status.assign(*v);
    if (auto v = bv.try_get_str(0, "cs"_hk))  repl.checksum.assign(*v);
    if (auto v = bv.try_get_str(0, "mt"_hk))  repl.modify_ts.assign(*v);
    if (auto v = bv.try_get_str(0, "at"_hk))  repl.access_time.assign(*v);
    if (auto v = bv.try_get_i64(0, "sz"_hk))  repl.size = *v;
    if (auto v = bv.try_get_str(0, "c"_hk))   repl.comments.assign(*v);
    return repl;
}

[[nodiscard]] inline morphe::Buffer serialize_collection(const collection& coll) {
    using namespace morphe::literals;
    morphe::Buffer buf;
    buf.init_object();
    buf.set_i64(0, "id"_hk, static_cast<int64_t>(coll.id));
    buf.set_i64(0, "pid"_hk, static_cast<int64_t>(coll.parent_id));
    buf.set_str(0, "n"_hk, coll.name);
    buf.set_str(0, "pn"_hk, coll.parent_name);
    buf.set_str(0, "own"_hk, coll.owner_name);
    buf.set_str(0, "oz"_hk, coll.owner_zone);
    buf.set_str(0, "inh"_hk, coll.inheritance);
    buf.set_str(0, "t"_hk, coll.type);
    buf.set_str(0, "i1"_hk, coll.info1);
    buf.set_str(0, "i2"_hk, coll.info2);
    buf.set_str(0, "c"_hk, coll.comments);
    buf.set_str(0, "ct"_hk, coll.create_ts);
    buf.set_str(0, "mt"_hk, coll.modify_ts);
    return buf;
}

[[nodiscard]] inline collection deserialize_collection(morphe::BufferView bv) {
    using namespace morphe::literals;
    collection coll;
    if (bv.size() < morphe::config::node_size) return coll;
    if (auto v = bv.try_get_i64(0, "id"_hk))  coll.id = static_cast<coll_id_t>(*v);
    if (auto v = bv.try_get_i64(0, "pid"_hk)) coll.parent_id = static_cast<coll_id_t>(*v);
    if (auto v = bv.try_get_str(0, "n"_hk))   coll.name.assign(*v);
    if (auto v = bv.try_get_str(0, "pn"_hk))  coll.parent_name.assign(*v);
    if (auto v = bv.try_get_str(0, "own"_hk)) coll.owner_name.assign(*v);
    if (auto v = bv.try_get_str(0, "oz"_hk))  coll.owner_zone.assign(*v);
    if (auto v = bv.try_get_str(0, "inh"_hk)) coll.inheritance.assign(*v);
    if (auto v = bv.try_get_str(0, "t"_hk))   coll.type.assign(*v);
    if (auto v = bv.try_get_str(0, "i1"_hk))  coll.info1.assign(*v);
    if (auto v = bv.try_get_str(0, "i2"_hk))  coll.info2.assign(*v);
    if (auto v = bv.try_get_str(0, "c"_hk))   coll.comments.assign(*v);
    if (auto v = bv.try_get_str(0, "ct"_hk))  coll.create_ts.assign(*v);
    if (auto v = bv.try_get_str(0, "mt"_hk))  coll.modify_ts.assign(*v);
    return coll;
}

[[nodiscard]] inline morphe::Buffer serialize_user(const user& u) {
    using namespace morphe::literals;
    morphe::Buffer buf;
    buf.init_object();
    buf.set_i64(0, "id"_hk, static_cast<int64_t>(u.id));
    buf.set_str(0, "n"_hk, u.name);
    buf.set_str(0, "z"_hk, u.zone);
    buf.set_str(0, "t"_hk, u.type);
    buf.set_str(0, "dn"_hk, u.dn);
    buf.set_str(0, "i"_hk, u.info);
    buf.set_str(0, "c"_hk, u.comment);
    buf.set_str(0, "ct"_hk, u.create_ts);
    buf.set_str(0, "mt"_hk, u.modify_ts);
    return buf;
}

[[nodiscard]] inline user deserialize_user(morphe::BufferView bv) {
    using namespace morphe::literals;
    user u;
    if (bv.size() < morphe::config::node_size) return u;
    if (auto v = bv.try_get_i64(0, "id"_hk)) u.id = static_cast<user_id_t>(*v);
    if (auto v = bv.try_get_str(0, "n"_hk))  u.name.assign(*v);
    if (auto v = bv.try_get_str(0, "z"_hk))  u.zone.assign(*v);
    if (auto v = bv.try_get_str(0, "t"_hk))  u.type.assign(*v);
    if (auto v = bv.try_get_str(0, "dn"_hk)) u.dn.assign(*v);
    if (auto v = bv.try_get_str(0, "i"_hk))  u.info.assign(*v);
    if (auto v = bv.try_get_str(0, "c"_hk))  u.comment.assign(*v);
    if (auto v = bv.try_get_str(0, "ct"_hk)) u.create_ts.assign(*v);
    if (auto v = bv.try_get_str(0, "mt"_hk)) u.modify_ts.assign(*v);
    return u;
}

[[nodiscard]] inline morphe::Buffer serialize_resource(const resource& r) {
    using namespace morphe::literals;
    morphe::Buffer buf;
    buf.init_object();
    buf.set_i64(0, "id"_hk, static_cast<int64_t>(r.id));
    buf.set_str(0, "n"_hk, r.name);
    buf.set_str(0, "t"_hk, r.type);
    buf.set_str(0, "loc"_hk, r.location);
    buf.set_str(0, "vp"_hk, r.vault_path);
    buf.set_str(0, "ctx"_hk, r.context);
    buf.set_str(0, "c"_hk, r.comments);
    buf.set_str(0, "fs"_hk, r.free_space);
    buf.set_i64(0, "st"_hk, static_cast<int64_t>(r.status));
    buf.set_str(0, "ct"_hk, r.create_ts);
    buf.set_str(0, "mt"_hk, r.modify_ts);
    return buf;
}

[[nodiscard]] inline resource deserialize_resource(morphe::BufferView bv) {
    using namespace morphe::literals;
    resource r;
    if (bv.size() < morphe::config::node_size) return r;
    if (auto v = bv.try_get_i64(0, "id"_hk))  r.id = static_cast<resc_id_t>(*v);
    if (auto v = bv.try_get_str(0, "n"_hk))   r.name.assign(*v);
    if (auto v = bv.try_get_str(0, "t"_hk))   r.type.assign(*v);
    if (auto v = bv.try_get_str(0, "loc"_hk)) r.location.assign(*v);
    if (auto v = bv.try_get_str(0, "vp"_hk))  r.vault_path.assign(*v);
    if (auto v = bv.try_get_str(0, "ctx"_hk)) r.context.assign(*v);
    if (auto v = bv.try_get_str(0, "c"_hk))   r.comments.assign(*v);
    if (auto v = bv.try_get_str(0, "fs"_hk))  r.free_space.assign(*v);
    if (auto v = bv.try_get_i64(0, "st"_hk))  r.status = static_cast<int>(*v);
    if (auto v = bv.try_get_str(0, "ct"_hk))  r.create_ts.assign(*v);
    if (auto v = bv.try_get_str(0, "mt"_hk))  r.modify_ts.assign(*v);
    return r;
}

/// Strict, locale-independent decimal double parser for catalog values & literals.
/// Rejects empty strings, leading/trailing whitespace, leading '+', C99 hex floats
/// (`0x`/`0X`), non-finite values (`NaN`/`Inf`), and out-of-range values.
[[nodiscard]] inline std::optional<double> try_parse_strict_double(std::string_view sv) noexcept {
    if (sv.empty()) {
        return std::nullopt;
    }
    const char first = sv.front();
    if (first == '+' || first == ' ' || first == '\t' || first == '\n' ||
        first == '\r' || first == '\f' || first == '\v') {
        return std::nullopt;
    }
    const std::string_view body = (first == '-') ? sv.substr(1) : sv;
    if (body.size() >= 2 && body[0] == '0' && (body[1] == 'x' || body[1] == 'X')) {
        return std::nullopt;
    }
    double val = 0.0;
    const auto [ptr, ec] =
        std::from_chars(sv.data(), sv.data() + sv.size(), val, std::chars_format::general);
    if (ec != std::errc{} || ptr != sv.data() + sv.size() || !std::isfinite(val)) {
        return std::nullopt;
    }
    return val;
}

[[nodiscard]] inline morphe::Buffer serialize_avu(const avu& m) {
    using namespace morphe::literals;
    morphe::Buffer buf;
    buf.init_object();
    buf.set_i64(0, "id"_hk, static_cast<int64_t>(m.id));
    buf.set_str(0, "a"_hk, m.attribute);
    buf.set_str(0, "v"_hk, m.value);
    if (const auto num = try_parse_strict_double(m.value)) {
        buf.set_f64(0, "vn"_hk, *num);
    }
    buf.set_str(0, "u"_hk, m.units);
    buf.set_str(0, "ct"_hk, m.create_ts);
    buf.set_str(0, "mt"_hk, m.modify_ts);
    return buf;
}

[[nodiscard]] inline avu deserialize_avu(morphe::BufferView bv) {
    using namespace morphe::literals;
    avu m;
    if (bv.size() < morphe::config::node_size) return m;
    if (auto v = bv.try_get_i64(0, "id"_hk)) m.id = static_cast<meta_id_t>(*v);
    if (auto v = bv.try_get_str(0, "a"_hk))  m.attribute.assign(*v);
    if (auto v = bv.try_get_str(0, "v"_hk))  m.value.assign(*v);
    if (auto v = bv.try_get_str(0, "u"_hk))  m.units.assign(*v);
    if (auto v = bv.try_get_str(0, "ct"_hk)) m.create_ts.assign(*v);
    if (auto v = bv.try_get_str(0, "mt"_hk)) m.modify_ts.assign(*v);
    return m;
}

[[nodiscard]] inline morphe::Buffer serialize_zone(const zone& z) {
    using namespace morphe::literals;
    morphe::Buffer buf;
    buf.init_object();
    buf.set_i64(0, "id"_hk, static_cast<int64_t>(z.id));
    buf.set_str(0, "n"_hk, z.name);
    buf.set_str(0, "t"_hk, z.type);
    buf.set_str(0, "conn"_hk, z.connection);
    buf.set_str(0, "c"_hk, z.comment);
    buf.set_str(0, "ct"_hk, z.create_ts);
    buf.set_str(0, "mt"_hk, z.modify_ts);
    return buf;
}

[[nodiscard]] inline zone deserialize_zone(morphe::BufferView bv) {
    using namespace morphe::literals;
    zone z;
    if (bv.size() < morphe::config::node_size) return z;
    if (auto v = bv.try_get_i64(0, "id"_hk))   z.id = static_cast<zone_id_t>(*v);
    if (auto v = bv.try_get_str(0, "n"_hk))    z.name.assign(*v);
    if (auto v = bv.try_get_str(0, "t"_hk))    z.type.assign(*v);
    if (auto v = bv.try_get_str(0, "conn"_hk)) z.connection.assign(*v);
    if (auto v = bv.try_get_str(0, "c"_hk))    z.comment.assign(*v);
    if (auto v = bv.try_get_str(0, "ct"_hk))   z.create_ts.assign(*v);
    if (auto v = bv.try_get_str(0, "mt"_hk))   z.modify_ts.assign(*v);
    return z;
}

[[nodiscard]] inline morphe::Buffer serialize_rule_exec(const rule_exec& re) {
    using namespace morphe::literals;
    morphe::Buffer buf;
    buf.init_object();
    buf.set_i64(0, "id"_hk, static_cast<int64_t>(re.id));
    buf.set_str(0, "n"_hk, re.name);
    buf.set_str(0, "rfp"_hk, re.rei_file_path);
    buf.set_str(0, "un"_hk, re.user_name);
    buf.set_str(0, "addr"_hk, re.address);
    buf.set_str(0, "et"_hk, re.exec_time);
    buf.set_str(0, "freq"_hk, re.frequency);
    buf.set_str(0, "pri"_hk, re.priority);
    buf.set_str(0, "let"_hk, re.last_exec_time);
    buf.set_str(0, "st"_hk, re.status);
    buf.set_str(0, "est"_hk, re.estimate);
    buf.set_str(0, "na"_hk, re.notification_addr);
    buf.set_str(0, "ctx"_hk, re.context);
    buf.set_str(0, "lh"_hk, re.lock_host);
    buf.set_str(0, "lhp"_hk, re.lock_host_pid);
    buf.set_str(0, "lt"_hk, re.lock_time);
    return buf;
}

[[nodiscard]] inline rule_exec deserialize_rule_exec(morphe::BufferView bv) {
    using namespace morphe::literals;
    rule_exec re;
    if (bv.size() < morphe::config::node_size) return re;
    if (auto v = bv.try_get_i64(0, "id"_hk))   re.id = static_cast<rule_id_t>(*v);
    if (auto v = bv.try_get_str(0, "n"_hk))    re.name.assign(*v);
    if (auto v = bv.try_get_str(0, "rfp"_hk))  re.rei_file_path.assign(*v);
    if (auto v = bv.try_get_str(0, "un"_hk))   re.user_name.assign(*v);
    if (auto v = bv.try_get_str(0, "addr"_hk)) re.address.assign(*v);
    if (auto v = bv.try_get_str(0, "et"_hk))   re.exec_time.assign(*v);
    if (auto v = bv.try_get_str(0, "freq"_hk)) re.frequency.assign(*v);
    if (auto v = bv.try_get_str(0, "pri"_hk))  re.priority.assign(*v);
    if (auto v = bv.try_get_str(0, "let"_hk))  re.last_exec_time.assign(*v);
    if (auto v = bv.try_get_str(0, "st"_hk))   re.status.assign(*v);
    if (auto v = bv.try_get_str(0, "est"_hk))  re.estimate.assign(*v);
    if (auto v = bv.try_get_str(0, "na"_hk))   re.notification_addr.assign(*v);
    if (auto v = bv.try_get_str(0, "ctx"_hk))  re.context.assign(*v);
    if (auto v = bv.try_get_str(0, "lh"_hk))   re.lock_host.assign(*v);
    if (auto v = bv.try_get_str(0, "lhp"_hk))  re.lock_host_pid.assign(*v);
    if (auto v = bv.try_get_str(0, "lt"_hk))   re.lock_time.assign(*v);
    return re;
}

} // namespace irods::morphekvg_catalog
