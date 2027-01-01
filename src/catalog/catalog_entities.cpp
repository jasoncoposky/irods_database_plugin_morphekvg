#include "catalog_internal.hpp"

#include <cerrno>
#include <fcntl.h>
#include <limits>
#include <set>
#include <stdexcept>
#include <sys/random.h>
#include <unistd.h>

namespace irods::morphekvg_catalog {

using namespace morphe::literals;

namespace {

std::string generate_random_hex_token(size_t bytes = 16) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::vector<uint8_t> raw(bytes, 0);

    size_t filled = 0;
    bool use_urandom_fallback = false;
    while (filled < bytes) {
        const ssize_t n = ::getrandom(raw.data() + filled, bytes - filled, 0);
        if (n > 0) {
            filled += static_cast<size_t>(n);
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            use_urandom_fallback = true;
            break;
        }
    }

    if (use_urandom_fallback) {
        const int fd = ::open("/dev/urandom", O_RDONLY | O_CLOEXEC);
        if (fd < 0) {
            throw std::runtime_error("CSPRNG failure: getrandom and /dev/urandom both unavailable");
        }
        while (filled < bytes) {
            const ssize_t n = ::read(fd, raw.data() + filled, bytes - filled);
            if (n > 0) {
                filled += static_cast<size_t>(n);
            } else if (n < 0 && errno == EINTR) {
                continue;
            } else {
                ::close(fd);
                throw std::runtime_error("CSPRNG failure: short read from /dev/urandom");
            }
        }
        ::close(fd);
    }

    std::string out;
    out.reserve(bytes * 2);
    for (uint8_t b : raw) {
        out.push_back(kHex[(b >> 4) & 0xFu]);
        out.push_back(kHex[b & 0xFu]);
    }
    return out;
}

bool constant_time_equals(std::string_view a, std::string_view b) noexcept {
    const size_t max_len = std::max(a.size(), b.size());
    volatile unsigned char diff = static_cast<unsigned char>(a.size() != b.size());
    for (size_t i = 0; i < max_len; ++i) {
        const unsigned char ca = (i < a.size()) ? static_cast<unsigned char>(a[i]) : 0u;
        const unsigned char cb = (i < b.size()) ? static_cast<unsigned char>(b[i]) : 0u;
        diff = static_cast<unsigned char>(diff | static_cast<unsigned char>(ca ^ cb));
    }
    return diff == 0u;
}

std::string strip_child_from_list(std::string_view cur_ch, std::string_view child_name) {
    std::string rebuilt;
    size_t pos = 0;
    while (pos <= cur_ch.size()) {
        const size_t semi = cur_ch.find(';', pos);
        const std::string_view tok =
            (semi == std::string_view::npos) ? cur_ch.substr(pos)
                                             : cur_ch.substr(pos, semi - pos);
        const size_t brace = tok.find('{');
        const std::string_view tok_name = (brace == std::string_view::npos) ? tok : tok.substr(0, brace);
        if (!tok.empty() && tok_name != child_name) {
            if (!rebuilt.empty()) rebuilt.push_back(';');
            rebuilt.append(tok);
        }
        if (semi == std::string_view::npos) break;
        pos = semi + 1;
    }
    return rebuilt;
}

bool has_child_in_list(std::string_view cur_ch, std::string_view child_name) {
    size_t pos = 0;
    while (pos <= cur_ch.size()) {
        const size_t semi = cur_ch.find(';', pos);
        const std::string_view tok =
            (semi == std::string_view::npos) ? cur_ch.substr(pos)
                                             : cur_ch.substr(pos, semi - pos);
        const size_t brace = tok.find('{');
        const std::string_view tok_name = (brace == std::string_view::npos) ? tok : tok.substr(0, brace);
        if (!tok.empty() && tok_name == child_name) {
            return true;
        }
        if (semi == std::string_view::npos) break;
        pos = semi + 1;
    }
    return false;
}

irods::error stage_delete_attached_meta_and_access(CatalogImpl& impl,
                                                   morphekvg::MutationBatch& batch,
                                                   snowflake_id_t owner_sid,
                                                   EntityType owner_et,
                                                   const std::vector<uint64_t>& meta_sids,
                                                   const std::vector<uint64_t>& acc_sids) {
    if (meta_sids.empty() && acc_sids.empty()) {
        return SUCCESS();
    }
    std::vector<morphekvg::GraphReadOp> ops;
    ops.reserve(meta_sids.size() + acc_sids.size());
    for (uint64_t msid : meta_sids) {
        ops.push_back({morphekvg::GraphReadKind::NodePayload, msid, "", -999999.0, 1});
    }
    for (uint64_t asid : acc_sids) {
        ops.push_back({morphekvg::GraphReadKind::OutNeighbors, asid, "GRANTED_TO", -999999.0, 16});
    }
    auto res_opt = impl.rpc_execute_multi_read(impl.local_cluster(), ops);
    if (!res_opt) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to read attached AVUs/ACLs via MultiRead");
    }
    const auto& res = *res_opt;

    const std::string scope = avu_property_scope(owner_et);
    size_t idx = 0;
    for (uint64_t msid : meta_sids) {
        batch.del_edge(owner_sid, "HAS_METADATA", 1.0, msid);
        batch.del_node(msid);
        batch.del_raw(index_key_type_entry(EntityType::Metadata, msid));
        if (res[idx].found && !res[idx].bytes.empty()) {
            if (auto mb = detail::make_validated_buffer(res[idx].bytes)) {
                const avu a = deserialize_avu(mb->view());
                if (a.id != 0) batch.del_raw(index_key_id(EntityType::Metadata, a.id));
                batch.del_raw(detail::index_key_avu_entry(a.attribute, a.value, msid));
                detail::append_avu_pidx_dels(batch, scope, a.attribute, a.value, a.units, owner_sid);
            }
        }
        ++idx;
    }

    for (uint64_t asid : acc_sids) {
        batch.del_edge(owner_sid, "HAS_ACCESS", 1.0, asid);
        for (uint64_t usid : res[idx].neighbors) {
            batch.del_edge(asid, "GRANTED_TO", 1.0, usid);
        }
        batch.del_node(asid);
        batch.del_raw(index_key_type_entry(EntityType::Access, asid));
        ++idx;
    }
    return SUCCESS();
}

void set_or_update_str_field(morphe::Buffer& buf, std::string_view key, std::string_view val) {
    buf.set_str(0, morphe::HashedKey(key), val);
}

void set_or_update_i64_field(morphe::Buffer& buf, std::string_view key, int64_t val) {
    buf.set_i64(0, morphe::HashedKey(key), val);
}

std::string map_prop_key(std::string_view entity, std::string_view prop) {
    // Allow direct short keys OR canonical GenQuery2 / human property names
    const std::string low = [&] {
        std::string s;
        s.reserve(prop.size());
        for (char c : prop) {
            s.push_back((c >= 'A' && c <= 'Z') ? static_cast<char>(c + ('a' - 'A')) : c);
        }
        return s;
    }();

    if (entity == "Zone") {
        if (low == "n" || low == "name" || low == "zone_name") return "n";
        if (low == "t" || low == "type" || low == "zone_type") return "t";
        if (low == "conn" || low == "connection" || low == "conn_str" || low == "zone_conn_string") return "conn";
        if (low == "c" || low == "comment" || low == "comments" || low == "zone_comment") return "c";
        if (low == "mt" || low == "modify_ts") return "mt";
    } else if (entity == "User") {
        if (low == "t" || low == "type" || low == "user_type") return "t";
        if (low == "i" || low == "info" || low == "user_info") return "i";
        if (low == "c" || low == "comment" || low == "comments" || low == "user_comment") return "c";
        if (low == "dn" || low == "user_dn") return "dn";
        if (low == "z" || low == "zone" || low == "user_zone") return "z";
        if (low == "mt" || low == "modify_ts") return "mt";
    } else if (entity == "Resource") {
        if (low == "n" || low == "name" || low == "resc_name") return "n";
        if (low == "t" || low == "type" || low == "resc_type_name") return "t";
        if (low == "loc" || low == "location" || low == "host" || low == "resc_loc") return "loc";
        if (low == "vp" || low == "vault_path" || low == "path" || low == "resc_vault_path") return "vp";
        if (low == "ctx" || low == "context" || low == "resc_context") return "ctx";
        if (low == "c" || low == "comment" || low == "comments" || low == "resc_comment") return "c";
        if (low == "i" || low == "info" || low == "resc_info") return "i";
        if (low == "fs" || low == "free_space" || low == "resc_free_space") return "fs";
        if (low == "fst" || low == "free_space_time") return "fst";
        if (low == "st" || low == "status" || low == "resc_status") return "st";
        if (low == "p" || low == "parent" || low == "resc_parent") return "p";
        if (low == "pc" || low == "parent_context" || low == "resc_parent_context") return "pc";
        if (low == "ch" || low == "children" || low == "resc_children") return "ch";
        if (low == "cl" || low == "class" || low == "resc_class_name") return "cl";
        if (low == "mt" || low == "modify_ts") return "mt";
    } else if (entity == "Collection") {
        if (low == "inh" || low == "inheritance" || low == "coll_inheritance") return "inh";
        if (low == "t" || low == "type" || low == "coll_type") return "t";
        if (low == "i1" || low == "info1" || low == "info_1" || low == "coll_info1") return "i1";
        if (low == "i2" || low == "info2" || low == "info_2" || low == "coll_info2") return "i2";
        if (low == "c" || low == "comment" || low == "comments" || low == "coll_comments") return "c";
        if (low == "own" || low == "owner" || low == "owner_name" || low == "coll_owner_name") return "own";
        if (low == "oz" || low == "owner_zone" || low == "coll_owner_zone") return "oz";
        if (low == "mt" || low == "modify_ts" || low == "coll_modify_time") return "mt";
    } else if (entity == "DataObject") {
        if (low == "t" || low == "type" || low == "data_type_name") return "t";
        if (low == "sz" || low == "size" || low == "data_size") return "sz";
        if (low == "v" || low == "version" || low == "data_version") return "v";
        if (low == "m" || low == "mode" || low == "data_mode") return "m";
        if (low == "exp" || low == "expiry" || low == "data_expiry") return "exp";
        if (low == "st" || low == "status" || low == "data_status") return "st";
        if (low == "cs" || low == "checksum" || low == "data_checksum") return "cs";
        if (low == "c" || low == "comment" || low == "comments" || low == "data_comments") return "c";
        if (low == "own" || low == "owner" || low == "owner_name" || low == "data_owner_name") return "own";
        if (low == "oz" || low == "owner_zone" || low == "data_owner_zone") return "oz";
        if (low == "mt" || low == "modify_ts" || low == "data_modify_time") return "mt";
    } else if (entity == "Replica") {
        if (low == "pp" || low == "physical_path" || low == "data_path" || low == "path") return "pp";
        if (low == "rh" || low == "resc_hier" || low == "data_resc_hier") return "rh";
        if (low == "st" || low == "status" || low == "repl_status" || low == "data_repl_status" ||
            low == "data_is_dirty") return "st";
        if (low == "cs" || low == "checksum" || low == "data_checksum") return "cs";
        if (low == "mt" || low == "modify_ts" || low == "data_modify_time") return "mt";
        if (low == "at" || low == "access_time" || low == "data_access_time") return "at";
        if (low == "sz" || low == "size" || low == "data_size") return "sz";
        if (low == "rid" || low == "resc_id" || low == "resource_id" || low == "data_resc_id") return "rid";
        if (low == "c" || low == "comment" || low == "comments" || low == "data_comments") return "c";
    }
    return compiler::map_dml_column(entity, prop);
}

std::pair<std::string, std::string> split_user_and_zone(std::string_view user_name,
                                                        std::string_view zone,
                                                        std::string_view default_zone) {
    const size_t hash_pos = user_name.find('#');
    if (hash_pos != std::string_view::npos) {
        std::string u(user_name.substr(0, hash_pos));
        std::string z(user_name.substr(hash_pos + 1));
        if (z.empty()) z.assign(zone.empty() ? default_zone : zone);
        return {std::move(u), std::move(z)};
    }
    return {std::string(user_name), std::string(zone.empty() ? default_zone : zone)};
}

} // namespace

// ============================================================================
// Zones
// ============================================================================

irods::error CatalogStore::register_zone(const zone& z_in) {
    if (z_in.name.empty()) {
        return ERROR(CAT_INVALID_ARGUMENT, "Zone name cannot be empty");
    }
    if (resolve_id_from_index(EntityType::Zone, "n", z_in.name) != 0) {
        return ERROR(CATALOG_ALREADY_HAS_ITEM_BY_THAT_NAME, "Zone already exists: " + z_in.name);
    }

    zone z = z_in;
    if (z.id == 0) {
        auto err = get_next_sequence_value("zone_id", z.id);
        if (!err.ok()) return err;
    }
    const std::string now = detail::now_epoch_string();
    if (z.create_ts.empty()) z.create_ts = now;
    if (z.modify_ts.empty()) z.modify_ts = now;
    if (z.type.empty()) z.type = "remote";

    const snowflake_id_t sid = make_id(EntityType::Zone, z.id);
    const std::string hex = format_hex64(sid);
    const morphe::Buffer payload = serialize_zone(z);

    morphekvg::MutationBatch batch;
    batch.put_node(sid, payload);
    batch.put_raw(index_key_id(EntityType::Zone, z.id), hex);
    batch.put_raw(index_key_name(EntityType::Zone, z.name), hex);
    batch.put_raw(index_key_type_entry(EntityType::Zone, sid), hex);
    if (!impl_->commit_batch(batch)) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to commit zone registration");
    }
    return SUCCESS();
}

irods::error CatalogStore::modify_zone(std::string_view name,
                                       std::string_view prop,
                                       std::string_view value) {
    const snowflake_id_t sid = resolve_id_from_index(EntityType::Zone, "n", name);
    if (sid == 0) {
        return ERROR(CAT_NO_ROWS_FOUND, "Zone not found: " + std::string(name));
    }
    auto buf_opt = impl_->rpc_get_node_payload(impl_->local_cluster(), sid);
    if (!buf_opt) {
        return ERROR(CAT_NO_ROWS_FOUND, "Zone node payload missing");
    }
    morphe::Buffer buf = std::move(*buf_opt);
    const std::string key = map_prop_key("Zone", prop);
    const std::string hex = format_hex64(sid);

    morphekvg::MutationBatch batch;
    if (key == "n") {
        if (value.empty()) {
            return ERROR(CAT_INVALID_ARGUMENT, "New zone name cannot be empty");
        }
        if (value != name && resolve_id_from_index(EntityType::Zone, "n", value) != 0) {
            return ERROR(CATALOG_ALREADY_HAS_ITEM_BY_THAT_NAME,
                         "Zone already exists: " + std::string(value));
        }
        batch.del_raw(index_key_name(EntityType::Zone, name));
        batch.put_raw(index_key_name(EntityType::Zone, value), hex);
    }
    set_or_update_str_field(buf, key, value);
    buf.set_str(0, "mt"_hk, detail::now_epoch_string());
    batch.put_node(sid, buf);
    if (!impl_->commit_batch(batch)) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to modify zone");
    }
    return SUCCESS();
}

irods::error CatalogStore::delete_zone(std::string_view name) {
    const snowflake_id_t sid = resolve_id_from_index(EntityType::Zone, "n", name);
    if (sid == 0) {
        return ERROR(CAT_NO_ROWS_FOUND, "Zone not found: " + std::string(name));
    }
    auto buf_opt = impl_->rpc_get_node_payload(impl_->local_cluster(), sid);
    zone z = buf_opt ? deserialize_zone(buf_opt->view()) : zone{};

    std::vector<morphekvg::GraphReadOp> ops = {
        {morphekvg::GraphReadKind::OutNeighbors, sid, "HAS_METADATA", -999999.0, 10000},
        {morphekvg::GraphReadKind::OutNeighbors, sid, "HAS_ACCESS", -999999.0, 10000},
        {morphekvg::GraphReadKind::OutNeighbors, sid, "HAS_USER", -999999.0, 10000},
        {morphekvg::GraphReadKind::OutNeighbors, sid, "HAS_RESC", -999999.0, 10000},
        {morphekvg::GraphReadKind::OutNeighbors, sid, "HAS_RULE", -999999.0, 10000},
        {morphekvg::GraphReadKind::OutNeighbors, sid, "HAS_ROOT_COLL", -999999.0, 1000},
    };
    auto res_opt = impl_->rpc_execute_multi_read(impl_->local_cluster(), ops);
    if (!res_opt) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to read zone incident edges via MultiRead");
    }
    const auto& res = *res_opt;

    morphekvg::MutationBatch batch;
    auto cerr = stage_delete_attached_meta_and_access(
        *impl_, batch, sid, EntityType::Zone, res[0].neighbors, res[1].neighbors);
    if (!cerr.ok()) return cerr;

    for (uint64_t usid : res[2].neighbors) batch.del_edge(sid, "HAS_USER", 1.0, usid);
    for (uint64_t rsid : res[3].neighbors) batch.del_edge(sid, "HAS_RESC", 1.0, rsid);
    for (uint64_t rlsid : res[4].neighbors) batch.del_edge(sid, "HAS_RULE", 1.0, rlsid);
    for (uint64_t csid : res[5].neighbors) batch.del_edge(sid, "HAS_ROOT_COLL", 1.0, csid);

    batch.del_node(sid);
    if (z.id != 0) {
        batch.del_raw(index_key_id(EntityType::Zone, z.id));
    }
    batch.del_raw(index_key_name(EntityType::Zone, name));
    batch.del_raw(index_key_type_entry(EntityType::Zone, sid));
    if (!impl_->commit_batch(batch)) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to delete zone");
    }
    return SUCCESS();
}

irods::error CatalogStore::rename_local_zone(std::string_view old_name, std::string_view new_name) {
    if (old_name.empty() || new_name.empty()) {
        return ERROR(CAT_INVALID_ARGUMENT, "Zone names cannot be empty");
    }
    if (old_name == new_name) {
        return SUCCESS();
    }
    auto err = modify_zone(old_name, "name", new_name);
    if (!err.ok()) return err;

    const std::string old_root = "/" + std::string(old_name);
    const std::string new_root = "/" + std::string(new_name);
    if (resolve_id_from_index(EntityType::Collection, "path", old_root) != 0) {
        auto rerr = rename_collection(old_root, new_root);
        if (!rerr.ok()) return rerr;
    }

    // Update `z` + `idx:User:n:<name>#<new_zone>` (and Group index) on all local users/groups
    auto user_entries = impl_->rpc_get_prefix_entries(impl_->local_cluster(),
                                                      index_key_type_prefix(EntityType::User));
    if (!user_entries.empty()) {
        std::vector<snowflake_id_t> usids;
        std::vector<morphekvg::GraphReadOp> uops;
        usids.reserve(user_entries.size());
        uops.reserve(user_entries.size());
        for (const auto& [_, v] : user_entries) {
            if (auto sid = detail::parse_sid_value(v); sid && *sid != 0) {
                usids.push_back(*sid);
                uops.push_back({morphekvg::GraphReadKind::NodePayload, *sid, "", -999999.0, 1});
            }
        }
        auto ures_opt = impl_->rpc_execute_multi_read(impl_->local_cluster(), uops);
        if (!ures_opt) {
            return ERROR(SYS_LIBRARY_ERROR, "Failed to read users during zone rename");
        }
        const auto& ures = *ures_opt;
        const std::string now = detail::now_epoch_string();
        morphekvg::MutationBatch batch;

        for (size_t i = 0; i < usids.size(); ++i) {
            if (!ures[i].found || ures[i].bytes.empty()) continue;
            auto ub_opt = detail::make_validated_buffer(ures[i].bytes);
            if (!ub_opt) continue;
            morphe::Buffer ub = std::move(*ub_opt);
            const user u = deserialize_user(ub.view());
            if (u.zone != old_name || u.name.empty()) continue;

            ub.set_str(0, "z"_hk, new_name);
            ub.set_str(0, "mt"_hk, now);

            const std::string uhex = format_hex64(usids[i]);
            batch.put_node(usids[i], ub);
            batch.del_raw(index_key_name(EntityType::User, u.name + "#" + std::string(old_name)));
            batch.put_raw(index_key_name(EntityType::User, u.name + "#" + std::string(new_name)), uhex);
            if (u.type == "rodsgroup") {
                batch.del_raw(index_key_name(EntityType::Group, u.name + "#" + std::string(old_name)));
                batch.put_raw(index_key_name(EntityType::Group, u.name + "#" + std::string(new_name)), uhex);
            }
            if (!impl_->flush_if_chunk_full(batch)) {
                return ERROR(SYS_LIBRARY_ERROR, "Failed flushing user zone update batch");
            }
        }
        if (!impl_->commit_batch(batch)) {
            return ERROR(SYS_LIBRARY_ERROR, "Failed committing user zone updates");
        }
    }

    if (impl_->local_zone() == old_name) {
        impl_->set_local_zone(new_name);
    }
    return SUCCESS();
}

// ============================================================================
// Users, Groups & Authentication
// ============================================================================

irods::error CatalogStore::register_user(const user& usr_in, user_id_t& out_id) {
    if (usr_in.name.empty()) {
        return ERROR(CAT_INVALID_ARGUMENT, "User name cannot be empty");
    }
    user u = usr_in;
    const std::string local_zone = impl_->local_zone();
    if (u.zone.empty()) {
        u.zone = local_zone;
    }
    if (u.type.empty()) {
        u.type = "rodsuser";
    }
    if (resolve_user(u.name, u.zone) != 0) {
        return ERROR(CATALOG_ALREADY_HAS_ITEM_BY_THAT_NAME,
                     "User already exists: " + u.name + "#" + u.zone);
    }

    if (u.id == 0) {
        auto err = get_next_sequence_value("user_id", u.id);
        if (!err.ok()) return err;
    }
    out_id = u.id;

    const std::string now = detail::now_epoch_string();
    if (u.create_ts.empty()) u.create_ts = now;
    if (u.modify_ts.empty()) u.modify_ts = now;

    const bool is_group = (u.type == "rodsgroup");
    const EntityType primary_type = is_group ? EntityType::Group : EntityType::User;
    const snowflake_id_t sid = make_id(primary_type, u.id);
    const std::string hex = format_hex64(sid);
    const std::string qualified = u.name + "#" + u.zone;
    const bool is_local = (u.zone == local_zone);

    const morphe::Buffer payload = serialize_user(u);
    const snowflake_id_t zone_sid = get_zone_id(u.zone);

    morphekvg::MutationBatch batch;
    batch.put_node(sid, payload);
    batch.put_raw(index_key_id(EntityType::User, u.id), hex);
    batch.put_raw(index_key_name(EntityType::User, qualified), hex);
    if (is_local) {
        batch.put_raw(index_key_name(EntityType::User, u.name), hex);
    }
    batch.put_raw(index_key_type_entry(EntityType::User, sid), hex);

    if (is_group) {
        batch.put_raw(index_key_id(EntityType::Group, u.id), hex);
        batch.put_raw(index_key_name(EntityType::Group, qualified), hex);
        if (is_local) {
            batch.put_raw(index_key_name(EntityType::Group, u.name), hex);
        }
        batch.put_raw(index_key_type_entry(EntityType::Group, sid), hex);
    }

    if (zone_sid != 0) {
        batch.add_edge(zone_sid, "HAS_USER", 1.0, sid);
    }
    if (!impl_->commit_batch(batch)) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to register user");
    }
    return SUCCESS();
}

snowflake_id_t CatalogStore::resolve_user(std::string_view user_name, std::string_view zone) {
    if (user_name.empty()) {
        return 0;
    }
    const std::string local_zone = impl_->local_zone();
    const auto [uname, zname] = split_user_and_zone(user_name, zone, local_zone);
    const std::string qualified = uname + "#" + zname;
    if (const snowflake_id_t sid = resolve_id_from_index(EntityType::User, "n", qualified); sid != 0) {
        return sid;
    }
    if (zname == local_zone) {
        if (const snowflake_id_t sid = resolve_id_from_index(EntityType::User, "n", uname); sid != 0) {
            return sid;
        }
    }
    if (const snowflake_id_t gsid = resolve_id_from_index(EntityType::Group, "n", qualified); gsid != 0) {
        return gsid;
    }
    if (zname == local_zone) {
        return resolve_id_from_index(EntityType::Group, "n", uname);
    }
    return 0;
}

irods::error CatalogStore::modify_user(std::string_view user_name,
                                       std::string_view prop,
                                       std::string_view value,
                                       std::string_view zone) {
    const snowflake_id_t sid = resolve_user(user_name, zone);
    if (sid == 0) {
        return ERROR(CAT_INVALID_USER, "User not found: " + std::string(user_name));
    }

    const std::string low_prop = compiler::ascii_to_upper(prop);
    if (low_prop == "PASSWORD") {
        morphe::Buffer pw_buf;
        pw_buf.init_object();
        pw_buf.set_str(0, "pw"_hk, value);
        pw_buf.set_i64(0, "exp"_hk, 0);
        morphekvg::MutationBatch batch;
        batch.put_raw("auth:pw:" + format_hex64(sid),
                      std::string_view(reinterpret_cast<const char*>(pw_buf.data()), pw_buf.size()));
        if (!impl_->commit_batch(batch)) {
            return ERROR(SYS_LIBRARY_ERROR, "Failed to update user password");
        }
        return SUCCESS();
    }

    auto buf_opt = impl_->rpc_get_node_payload(impl_->local_cluster(), sid);
    if (!buf_opt) {
        return ERROR(CAT_INVALID_USER, "User payload missing");
    }
    morphe::Buffer buf = std::move(*buf_opt);
    const user old_u = deserialize_user(buf.view());
    const std::string key = map_prop_key("User", prop);
    if (key == "id" || key == "n") {
        return ERROR(CAT_INVALID_ARGUMENT, "Modifying user ID or name is not permitted");
    }

    const std::string local_zone = impl_->local_zone();
    const std::string hex = format_hex64(sid);
    morphekvg::MutationBatch batch;

    if (key == "z") {
        if (value.empty()) {
            return ERROR(CAT_INVALID_ARGUMENT, "User zone cannot be empty");
        }
        if (value != old_u.zone) {
            if (resolve_user(old_u.name, value) != 0) {
                return ERROR(CATALOG_ALREADY_HAS_ITEM_BY_THAT_NAME,
                             "User already exists in target zone: " + old_u.name + "#" + std::string(value));
            }
            const bool is_grp = (old_u.type == "rodsgroup");
            const std::string old_qual = old_u.name + "#" + old_u.zone;
            const std::string new_qual = old_u.name + "#" + std::string(value);
            batch.del_raw(index_key_name(EntityType::User, old_qual));
            if (old_u.zone == local_zone) batch.del_raw(index_key_name(EntityType::User, old_u.name));
            batch.put_raw(index_key_name(EntityType::User, new_qual), hex);
            if (value == local_zone) batch.put_raw(index_key_name(EntityType::User, old_u.name), hex);
            if (is_grp) {
                batch.del_raw(index_key_name(EntityType::Group, old_qual));
                if (old_u.zone == local_zone) batch.del_raw(index_key_name(EntityType::Group, old_u.name));
                batch.put_raw(index_key_name(EntityType::Group, new_qual), hex);
                if (value == local_zone) batch.put_raw(index_key_name(EntityType::Group, old_u.name), hex);
            }
            const auto old_zones = impl_->rpc_get_in_neighbors(impl_->local_cluster(), sid, "HAS_USER");
            for (uint64_t oz : old_zones) batch.del_edge(oz, "HAS_USER", 1.0, sid);
            if (const snowflake_id_t nz = get_zone_id(value); nz != 0) {
                batch.add_edge(nz, "HAS_USER", 1.0, sid);
            }
        }
    } else if (key == "t") {
        const bool was_grp = (old_u.type == "rodsgroup");
        const bool now_grp = (value == "rodsgroup");
        if (was_grp != now_grp) {
            const std::string qual = old_u.name + "#" + old_u.zone;
            if (now_grp) {
                if (old_u.id != 0) batch.put_raw(index_key_id(EntityType::Group, old_u.id), hex);
                batch.put_raw(index_key_name(EntityType::Group, qual), hex);
                if (old_u.zone == local_zone) batch.put_raw(index_key_name(EntityType::Group, old_u.name), hex);
                batch.put_raw(index_key_type_entry(EntityType::Group, sid), hex);
            } else {
                if (old_u.id != 0) batch.del_raw(index_key_id(EntityType::Group, old_u.id));
                batch.del_raw(index_key_name(EntityType::Group, qual));
                if (old_u.zone == local_zone) batch.del_raw(index_key_name(EntityType::Group, old_u.name));
                batch.del_raw(index_key_type_entry(EntityType::Group, sid));
            }
        }
    }

    set_or_update_str_field(buf, key, value);
    buf.set_str(0, "mt"_hk, detail::now_epoch_string());

    batch.put_node(sid, buf);
    if (!impl_->commit_batch(batch)) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to modify user");
    }
    return SUCCESS();
}

irods::error CatalogStore::delete_user(std::string_view user_name, std::string_view zone) {
    const snowflake_id_t sid = resolve_user(user_name, zone);
    if (sid == 0) {
        return ERROR(CAT_INVALID_USER, "User not found: " + std::string(user_name));
    }
    auto buf_opt = impl_->rpc_get_node_payload(impl_->local_cluster(), sid);
    const user u = buf_opt ? deserialize_user(buf_opt->view()) : user{};
    const std::string hex = format_hex64(sid);
    const std::string qualified = u.name + "#" + u.zone;
    const bool is_group = (u.type == "rodsgroup");

    // Fetch group memberships, zone link, and session tokens
    const auto groups = impl_->rpc_get_neighbors(impl_->local_cluster(), sid, "MEMBER_OF");
    const auto members = is_group
                             ? impl_->rpc_get_in_neighbors(impl_->local_cluster(), sid, "MEMBER_OF")
                             : std::vector<uint64_t>{};
    const auto zones = impl_->rpc_get_in_neighbors(impl_->local_cluster(), sid, "HAS_USER");
    const auto meta_sids = impl_->rpc_get_neighbors(impl_->local_cluster(), sid, "HAS_METADATA");
    const auto sess_entries = impl_->rpc_get_prefix_entries(impl_->local_cluster(), "auth:sess:" + hex + ":");

    morphekvg::MutationBatch batch;
    for (uint64_t gsid : groups) batch.del_edge(sid, "MEMBER_OF", 1.0, gsid);
    for (uint64_t msid : members) batch.del_edge(msid, "MEMBER_OF", 1.0, sid);
    for (uint64_t zsid : zones) batch.del_edge(zsid, "HAS_USER", 1.0, sid);

    if (!meta_sids.empty()) {
        auto merr = stage_delete_attached_meta_and_access(
            *impl_, batch, sid, EntityType::User, meta_sids, {});
        if (!merr.ok()) return merr;
    }

    const std::string local_zone = impl_->local_zone();
    batch.del_node(sid);
    if (u.id != 0) batch.del_raw(index_key_id(EntityType::User, u.id));
    if (!u.name.empty()) {
        batch.del_raw(index_key_name(EntityType::User, qualified));
        if (u.zone == local_zone) {
            batch.del_raw(index_key_name(EntityType::User, u.name));
        }
    }
    batch.del_raw(index_key_type_entry(EntityType::User, sid));
    if (is_group) {
        if (u.id != 0) batch.del_raw(index_key_id(EntityType::Group, u.id));
        if (!u.name.empty()) {
            batch.del_raw(index_key_name(EntityType::Group, qualified));
            if (u.zone == local_zone) {
                batch.del_raw(index_key_name(EntityType::Group, u.name));
            }
        }
        batch.del_raw(index_key_type_entry(EntityType::Group, sid));
    }
    batch.del_raw("auth:pw:" + hex);
    batch.del_raw("auth:tpw:" + hex);
    for (const auto& [sk, _] : sess_entries) {
        batch.del_raw(sk);
    }

    if (!impl_->commit_batch(batch)) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to delete user");
    }
    return SUCCESS();
}

irods::error CatalogStore::check_auth(std::string_view user_name,
                                      std::string_view zone,
                                      int& out_priv) {
    out_priv = 0;
    const snowflake_id_t sid = resolve_user(user_name, zone);
    if (sid == 0) {
        return ERROR(CAT_INVALID_USER, "User not found: " + std::string(user_name));
    }
    auto buf_opt = impl_->rpc_get_node_payload(impl_->local_cluster(), sid);
    if (!buf_opt) {
        return ERROR(CAT_INVALID_USER, "User payload missing");
    }
    const user u = deserialize_user(buf_opt->view());
    const bool is_local = (u.zone.empty() || u.zone == impl_->local_zone());
    const bool is_admin = (u.type == "rodsadmin");
    if (is_local) {
        out_priv = is_admin ? LOCAL_PRIV_USER_AUTH : LOCAL_USER_AUTH;
    } else {
        out_priv = is_admin ? REMOTE_PRIV_USER_AUTH : REMOTE_USER_AUTH;
    }
    return SUCCESS();
}

irods::error CatalogStore::get_user_password_and_priv(std::string_view user_name,
                                                      std::string_view zone,
                                                      std::string& out_pw,
                                                      int& out_priv) {
    out_pw.clear();
    out_priv = 0;
    auto err = check_auth(user_name, zone, out_priv);
    if (!err.ok()) return err;

    const snowflake_id_t sid = resolve_user(user_name, zone);
    const std::string hex = format_hex64(sid);
    auto raw = impl_->rpc_get_raw_key(impl_->local_cluster(), "auth:pw:" + hex);
    if (!raw) {
        return SUCCESS();
    }
    auto pb = detail::make_validated_buffer(*raw);
    if (!pb) {
        return ERROR(SYS_LIBRARY_ERROR, "Corrupt password record");
    }
    if (auto exp = pb->view().try_get_i64(0, "exp"_hk); exp && *exp > 0 && detail::now_epoch_i64() > *exp) {
        return ERROR(CAT_PASSWORD_EXPIRED, "Password has expired");
    }
    if (auto pw = pb->view().try_get_str(0, "pw"_hk)) {
        out_pw.assign(*pw);
    }
    return SUCCESS();
}

irods::error CatalogStore::check_auth_credentials(std::string_view user_name,
                                                  std::string_view zone,
                                                  std::string_view password,
                                                  bool& out_correct) {
    out_correct = false;
    const snowflake_id_t sid = resolve_user(user_name, zone);
    if (sid == 0) {
        return ERROR(CAT_INVALID_USER, "User not found: " + std::string(user_name));
    }
    const std::string hex = format_hex64(sid);
    const int64_t now = detail::now_epoch_i64();

    // Check primary password (constant-time comparison)
    if (auto raw = impl_->rpc_get_raw_key(impl_->local_cluster(), "auth:pw:" + hex)) {
        if (auto pb = detail::make_validated_buffer(*raw)) {
            const auto exp = pb->view().try_get_i64(0, "exp"_hk).value_or(0);
            const auto pw = pb->view().try_get_str(0, "pw"_hk);
            if (pw && constant_time_equals(*pw, password)) {
                if (exp > 0 && now > exp) {
                    return ERROR(CAT_PASSWORD_EXPIRED, "Password expired");
                }
                out_correct = true;
                return SUCCESS();
            }
        }
    }

    // Check temporary / limited password (constant-time comparison)
    if (auto raw = impl_->rpc_get_raw_key(impl_->local_cluster(), "auth:tpw:" + hex)) {
        if (auto pb = detail::make_validated_buffer(*raw)) {
            const auto exp = pb->view().try_get_i64(0, "exp"_hk).value_or(0);
            const auto pw = pb->view().try_get_str(0, "pw"_hk);
            if (pw && constant_time_equals(*pw, password)) {
                if (exp > 0 && now > exp) {
                    return ERROR(CAT_PASSWORD_EXPIRED, "Temporary password expired");
                }
                out_correct = true;
                return SUCCESS();
            }
        }
    }

    return SUCCESS();
}

irods::error CatalogStore::make_temp_password(std::string_view user_name,
                                              std::string_view zone,
                                              std::string& out_temp_pw) {
    return make_limited_password(user_name, zone, 3600, out_temp_pw);
}

irods::error CatalogStore::make_limited_password(std::string_view user_name,
                                                 std::string_view zone,
                                                 int ttl_seconds,
                                                 std::string& out_temp_pw) {
    if (ttl_seconds < 0) {
        return ERROR(CAT_INVALID_ARGUMENT, "Password TTL cannot be negative");
    }
    const snowflake_id_t sid = resolve_user(user_name, zone);
    if (sid == 0) {
        return ERROR(CAT_INVALID_USER, "User not found: " + std::string(user_name));
    }
    out_temp_pw = generate_random_hex_token(16);
    morphe::Buffer buf;
    buf.init_object();
    buf.set_str(0, "pw"_hk, out_temp_pw);
    const int64_t exp = (ttl_seconds > 0) ? (detail::now_epoch_i64() + ttl_seconds) : 0;
    buf.set_i64(0, "exp"_hk, exp);

    morphekvg::MutationBatch batch;
    batch.put_raw("auth:tpw:" + format_hex64(sid),
                  std::string_view(reinterpret_cast<const char*>(buf.data()), buf.size()));
    if (!impl_->commit_batch(batch)) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to store temporary password");
    }
    return SUCCESS();
}

irods::error CatalogStore::update_pam_password(std::string_view user_name,
                                               std::string_view zone,
                                               std::string_view new_pw,
                                               int ttl_seconds) {
    if (ttl_seconds < 0) {
        return ERROR(CAT_INVALID_ARGUMENT, "PAM password TTL cannot be negative");
    }
    const snowflake_id_t sid = resolve_user(user_name, zone);
    if (sid == 0) {
        return ERROR(CAT_INVALID_USER, "User not found: " + std::string(user_name));
    }
    morphe::Buffer buf;
    buf.init_object();
    buf.set_str(0, "pw"_hk, new_pw);
    const int64_t exp = (ttl_seconds > 0) ? (detail::now_epoch_i64() + ttl_seconds) : 0;
    buf.set_i64(0, "exp"_hk, exp);

    morphekvg::MutationBatch batch;
    batch.put_raw("auth:pw:" + format_hex64(sid),
                  std::string_view(reinterpret_cast<const char*>(buf.data()), buf.size()));
    if (!impl_->commit_batch(batch)) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to update PAM password");
    }
    return SUCCESS();
}

irods::error CatalogStore::remove_password(std::string_view user_name, std::string_view zone) {
    const snowflake_id_t sid = resolve_user(user_name, zone);
    if (sid == 0) {
        return ERROR(CAT_INVALID_USER, "User not found: " + std::string(user_name));
    }
    const std::string hex = format_hex64(sid);
    morphekvg::MutationBatch batch;
    batch.del_raw("auth:pw:" + hex);
    batch.del_raw("auth:tpw:" + hex);
    if (!impl_->commit_batch(batch)) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to remove password");
    }
    return SUCCESS();
}

irods::error CatalogStore::add_user_to_group(std::string_view user_name,
                                             std::string_view zone,
                                             std::string_view group_name) {
    const snowflake_id_t usid = resolve_user(user_name, zone);
    if (usid == 0) {
        return ERROR(CAT_INVALID_USER, "User not found: " + std::string(user_name));
    }
    const snowflake_id_t gsid = resolve_user(group_name, "");
    if (gsid == 0) {
        return ERROR(CAT_INVALID_USER, "Group not found: " + std::string(group_name));
    }
    morphekvg::MutationBatch batch;
    batch.add_edge(usid, "MEMBER_OF", 1.0, gsid);
    if (!impl_->commit_batch(batch)) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to add user to group");
    }
    return SUCCESS();
}

irods::error CatalogStore::remove_user_from_group(std::string_view user_name,
                                                  std::string_view zone,
                                                  std::string_view group_name) {
    const snowflake_id_t usid = resolve_user(user_name, zone);
    if (usid == 0) {
        return ERROR(CAT_INVALID_USER, "User not found: " + std::string(user_name));
    }
    const snowflake_id_t gsid = resolve_user(group_name, "");
    if (gsid == 0) {
        return ERROR(CAT_INVALID_USER, "Group not found: " + std::string(group_name));
    }
    morphekvg::MutationBatch batch;
    batch.del_edge(usid, "MEMBER_OF", 1.0, gsid);
    if (!impl_->commit_batch(batch)) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to remove user from group");
    }
    return SUCCESS();
}

irods::error CatalogStore::make_session_token(std::string_view user_name,
                                              std::string_view zone,
                                              std::string_view token,
                                              int ttl_seconds) {
    if (token.empty()) {
        return ERROR(CAT_INVALID_ARGUMENT, "Session token cannot be empty");
    }
    if (ttl_seconds < 0) {
        return ERROR(CAT_INVALID_ARGUMENT, "Session token TTL cannot be negative");
    }
    const snowflake_id_t sid = resolve_user(user_name, zone);
    if (sid == 0) {
        return ERROR(CAT_INVALID_USER, "User not found: " + std::string(user_name));
    }
    morphe::Buffer buf;
    buf.init_object();
    buf.set_str(0, "tok"_hk, token);
    const int64_t exp = (ttl_seconds > 0) ? (detail::now_epoch_i64() + ttl_seconds) : 0;
    buf.set_i64(0, "exp"_hk, exp);

    morphekvg::MutationBatch batch;
    batch.put_raw("auth:sess:" + format_hex64(sid) + ":" + std::string(token),
                  std::string_view(reinterpret_cast<const char*>(buf.data()), buf.size()));
    if (!impl_->commit_batch(batch)) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to store session token");
    }
    return SUCCESS();
}

irods::error CatalogStore::check_session_token(std::string_view user_name,
                                               std::string_view zone,
                                               std::string_view token,
                                               bool& out_valid) {
    out_valid = false;
    const snowflake_id_t sid = resolve_user(user_name, zone);
    if (sid == 0) {
        return ERROR(CAT_INVALID_USER, "User not found: " + std::string(user_name));
    }
    auto raw = impl_->rpc_get_raw_key(
        impl_->local_cluster(), "auth:sess:" + format_hex64(sid) + ":" + std::string(token));
    if (!raw) {
        return SUCCESS();
    }
    auto buf = detail::make_validated_buffer(*raw);
    if (!buf) {
        return SUCCESS();
    }
    const int64_t exp = buf->view().try_get_i64(0, "exp"_hk).value_or(0);
    if (exp > 0 && detail::now_epoch_i64() > exp) {
        return SUCCESS();
    }
    out_valid = true;
    return SUCCESS();
}

irods::error CatalogStore::remove_session_tokens(std::string_view user_name,
                                                 std::string_view zone,
                                                 bool expired_only) {
    std::string prefix = "auth:sess:";
    if (!user_name.empty()) {
        const snowflake_id_t sid = resolve_user(user_name, zone);
        if (sid == 0) {
            return ERROR(CAT_INVALID_USER, "User not found: " + std::string(user_name));
        }
        prefix += format_hex64(sid) + ":";
    }
    const auto entries = impl_->rpc_get_prefix_entries(impl_->local_cluster(), prefix);
    if (entries.empty()) {
        return SUCCESS();
    }
    const int64_t now = detail::now_epoch_i64();
    morphekvg::MutationBatch batch;
    size_t deleted = 0;
    for (const auto& [k, v] : entries) {
        if (expired_only) {
            auto buf = detail::make_validated_buffer(v);
            if (buf) {
                const int64_t exp = buf->view().try_get_i64(0, "exp"_hk).value_or(0);
                if (exp <= 0 || now <= exp) {
                    continue;
                }
            }
        }
        batch.del_raw(k);
        ++deleted;
    }
    if (deleted == 0) {
        return SUCCESS();
    }
    if (!impl_->commit_batch(batch)) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to remove session tokens");
    }
    return SUCCESS();
}

// ============================================================================
// Resources
// ============================================================================

irods::error CatalogStore::register_resource(const resource& resc_in, resc_id_t& out_id) {
    if (resc_in.name.empty()) {
        return ERROR(CAT_INVALID_RESOURCE_NAME, "Resource name cannot be empty");
    }
    if (resolve_id_from_index(EntityType::Resource, "n", resc_in.name) != 0) {
        return ERROR(CATALOG_ALREADY_HAS_ITEM_BY_THAT_NAME,
                     "Resource already exists: " + resc_in.name);
    }

    resource r = resc_in;
    if (r.id == 0) {
        auto err = get_next_sequence_value("resc_id", r.id);
        if (!err.ok()) return err;
    }
    out_id = r.id;

    const std::string now = detail::now_epoch_string();
    if (r.create_ts.empty()) r.create_ts = now;
    if (r.modify_ts.empty()) r.modify_ts = now;

    const snowflake_id_t sid = make_id(EntityType::Resource, r.id);
    const std::string hex = format_hex64(sid);
    morphe::Buffer payload = serialize_resource(r);
    payload.set_str(0, "z"_hk, impl_->local_zone());
    payload.set_str(0, "p"_hk, "");
    payload.set_str(0, "pc"_hk, "");
    payload.set_str(0, "ch"_hk, "");
    payload.set_i64(0, "obj_cnt"_hk, 0);

    const snowflake_id_t zone_sid = get_zone_id();

    morphekvg::MutationBatch batch;
    batch.put_node(sid, payload);
    batch.put_raw(index_key_id(EntityType::Resource, r.id), hex);
    batch.put_raw(index_key_name(EntityType::Resource, r.name), hex);
    batch.put_raw(index_key_type_entry(EntityType::Resource, sid), hex);
    if (zone_sid != 0) {
        batch.add_edge(zone_sid, "HAS_RESC", 1.0, sid);
    }
    if (!impl_->commit_batch(batch)) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to register resource");
    }
    return SUCCESS();
}

irods::error CatalogStore::resolve_resource_name(std::string_view name, snowflake_id_t& out_sid) {
    out_sid = resolve_id_from_index(EntityType::Resource, "n", name);
    if (out_sid == 0) {
        return ERROR(CAT_INVALID_RESOURCE, "Resource not found: " + std::string(name));
    }
    return SUCCESS();
}

irods::error CatalogStore::modify_resource(snowflake_id_t sid,
                                           std::string_view prop,
                                           std::string_view value) {
    if (sid == 0) {
        return ERROR(CAT_INVALID_RESOURCE, "Invalid resource SID");
    }
    auto buf_opt = impl_->rpc_get_node_payload(impl_->local_cluster(), sid);
    if (!buf_opt) {
        return ERROR(CAT_INVALID_RESOURCE, "Resource not found");
    }
    morphe::Buffer buf = std::move(*buf_opt);
    const std::string key = map_prop_key("Resource", prop);
    const std::string hex = format_hex64(sid);

    morphekvg::MutationBatch batch;
    if (key == "n") {
        const std::string old_name(buf.view().try_get_str(0, "n"_hk).value_or(""));
        if (value.empty()) {
            return ERROR(CAT_INVALID_RESOURCE_NAME, "New resource name cannot be empty");
        }
        if (value != old_name && resolve_id_from_index(EntityType::Resource, "n", value) != 0) {
            return ERROR(CATALOG_ALREADY_HAS_ITEM_BY_THAT_NAME,
                         "Resource already exists: " + std::string(value));
        }
        if (!old_name.empty()) {
            batch.del_raw(index_key_name(EntityType::Resource, old_name));
        }
        batch.put_raw(index_key_name(EntityType::Resource, value), hex);
        buf.set_str(0, "n"_hk, value);
    } else if (key == "st") {
        int64_t st_val = 0;
        if (value == "down" || value == "DOWN" || value == "1") {
            st_val = 1;
        } else if (value == "up" || value == "UP" || value == "0" || value.empty()) {
            st_val = 0;
        } else if (auto iv = detail::parse_i64_dec(value)) {
            st_val = *iv;
        }
        buf.set_i64(0, "st"_hk, st_val);
    } else {
        set_or_update_str_field(buf, key, value);
    }
    buf.set_str(0, "mt"_hk, detail::now_epoch_string());
    batch.put_node(sid, buf);
    if (!impl_->commit_batch(batch)) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to modify resource");
    }
    return SUCCESS();
}

irods::error CatalogStore::delete_resource(snowflake_id_t sid) {
    if (sid == 0) {
        return ERROR(CAT_INVALID_RESOURCE, "Invalid resource SID");
    }
    auto buf_opt = impl_->rpc_get_node_payload(impl_->local_cluster(), sid);
    if (!buf_opt) {
        return ERROR(CAT_INVALID_RESOURCE, "Resource not found");
    }
    const resource r = deserialize_resource(buf_opt->view());

    std::vector<morphekvg::GraphReadOp> ops = {
        {morphekvg::GraphReadKind::OutNeighbors, sid, "CHILD_OF", -999999.0, 16},
        {morphekvg::GraphReadKind::OutNeighbors, sid, "PARENT_OF", -999999.0, 1000},
        {morphekvg::GraphReadKind::InNeighbors, sid, "HAS_RESC", -999999.0, 16},
        {morphekvg::GraphReadKind::OutNeighbors, sid, "HAS_METADATA", -999999.0, 10000},
        {morphekvg::GraphReadKind::OutNeighbors, sid, "HAS_ACCESS", -999999.0, 10000},
    };
    auto res_opt = impl_->rpc_execute_multi_read(impl_->local_cluster(), ops);
    if (!res_opt) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to read resource edges via MultiRead");
    }
    const auto& res = *res_opt;
    const auto& parents = res[0].neighbors;
    const auto& children = res[1].neighbors;
    const auto& zones = res[2].neighbors;

    // Fetch parent and child payloads so we update their `ch` / `p` / `pc` fields cleanly
    std::vector<morphekvg::GraphReadOp> pc_ops;
    pc_ops.reserve(parents.size() + children.size());
    for (uint64_t p : parents) {
        pc_ops.push_back({morphekvg::GraphReadKind::NodePayload, p, "", -999999.0, 1});
    }
    for (uint64_t c : children) {
        pc_ops.push_back({morphekvg::GraphReadKind::NodePayload, c, "", -999999.0, 1});
    }
    std::vector<morphekvg::GraphReadResult> pc_res;
    if (!pc_ops.empty()) {
        auto pc_opt = impl_->rpc_execute_multi_read(impl_->local_cluster(), pc_ops);
        if (!pc_opt) {
            return ERROR(SYS_LIBRARY_ERROR, "Failed to read parent/child resources via MultiRead");
        }
        pc_res = std::move(*pc_opt);
    }

    const std::string now = detail::now_epoch_string();
    morphekvg::MutationBatch batch;

    size_t pc_idx = 0;
    for (uint64_t p : parents) {
        batch.del_edge(sid, "CHILD_OF", 1.0, p);
        batch.del_edge(p, "PARENT_OF", 1.0, sid);
        if (pc_res[pc_idx].found && !pc_res[pc_idx].bytes.empty()) {
            if (auto pb = detail::make_validated_buffer(pc_res[pc_idx].bytes)) {
                const std::string cur_ch(pb->view().try_get_str(0, "ch"_hk).value_or(""));
                pb->set_str(0, "ch"_hk, strip_child_from_list(cur_ch, r.name));
                pb->set_str(0, "mt"_hk, now);
                batch.put_node(p, *pb);
            }
        }
        ++pc_idx;
    }
    for (uint64_t c : children) {
        batch.del_edge(sid, "PARENT_OF", 1.0, c);
        batch.del_edge(c, "CHILD_OF", 1.0, sid);
        if (pc_res[pc_idx].found && !pc_res[pc_idx].bytes.empty()) {
            if (auto cb = detail::make_validated_buffer(pc_res[pc_idx].bytes)) {
                cb->set_str(0, "p"_hk, "");
                cb->set_str(0, "pc"_hk, "");
                cb->set_str(0, "mt"_hk, now);
                batch.put_node(c, *cb);
            }
        }
        ++pc_idx;
    }
    for (uint64_t z : zones) {
        batch.del_edge(z, "HAS_RESC", 1.0, sid);
    }

    auto cerr = stage_delete_attached_meta_and_access(
        *impl_, batch, sid, EntityType::Resource, res[3].neighbors, res[4].neighbors);
    if (!cerr.ok()) return cerr;

    batch.del_node(sid);
    if (r.id != 0) batch.del_raw(index_key_id(EntityType::Resource, r.id));
    if (!r.name.empty()) batch.del_raw(index_key_name(EntityType::Resource, r.name));
    batch.del_raw(index_key_type_entry(EntityType::Resource, sid));

    if (!impl_->commit_batch(batch)) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to delete resource");
    }
    return SUCCESS();
}

irods::error CatalogStore::add_child_resource(std::string_view parent_name,
                                              std::string_view child_name,
                                              std::string_view context) {
    snowflake_id_t parent_sid = 0;
    snowflake_id_t child_sid = 0;
    auto err = resolve_resource_name(parent_name, parent_sid);
    if (!err.ok()) return err;
    err = resolve_resource_name(child_name, child_sid);
    if (!err.ok()) return err;
    if (parent_sid == child_sid) {
        return ERROR(HIERARCHY_ERROR, "Resource cannot be its own child");
    }

    auto pbuf_opt = impl_->rpc_get_node_payload(impl_->local_cluster(), parent_sid);
    auto cbuf_opt = impl_->rpc_get_node_payload(impl_->local_cluster(), child_sid);
    if (!pbuf_opt || !cbuf_opt) {
        return ERROR(CAT_INVALID_RESOURCE, "Resource payload missing");
    }

    morphe::Buffer pbuf = std::move(*pbuf_opt);
    morphe::Buffer cbuf = std::move(*cbuf_opt);

    const std::string cur_children(pbuf.view().try_get_str(0, "ch"_hk).value_or(""));
    const auto existing_children = impl_->rpc_get_neighbors(impl_->local_cluster(), parent_sid, "PARENT_OF");
    if (std::find(existing_children.begin(), existing_children.end(), child_sid) != existing_children.end() ||
        has_child_in_list(cur_children, child_name)) {
        return ERROR(HIERARCHY_ERROR,
                     "Child resource '" + std::string(child_name) + "' is already linked to '" +
                         std::string(parent_name) + "'");
    }

    // Cycle detection: walk CHILD_OF ancestors from parent_sid (bounded depth 128)
    {
        snowflake_id_t cur = parent_sid;
        std::unordered_set<snowflake_id_t> visited;
        visited.insert(cur);
        for (int depth = 0; depth < 128; ++depth) {
            const auto anc = impl_->rpc_get_neighbors(impl_->local_cluster(), cur, "CHILD_OF");
            if (anc.empty()) break;
            const snowflake_id_t psid = anc.front();
            if (psid == child_sid) {
                return ERROR(HIERARCHY_ERROR, "Adding child resource would create a hierarchy cycle");
            }
            if (!visited.insert(psid).second) break;
            cur = psid;
        }
    }

    // Detach any previous parent of child_sid atomically in the same batch
    const auto old_parents = impl_->rpc_get_neighbors(impl_->local_cluster(), child_sid, "CHILD_OF");
    const std::string now = detail::now_epoch_string();
    morphekvg::MutationBatch batch;

    if (!old_parents.empty()) {
        std::vector<morphekvg::GraphReadOp> old_ops;
        old_ops.reserve(old_parents.size());
        for (uint64_t opsid : old_parents) {
            old_ops.push_back({morphekvg::GraphReadKind::NodePayload, opsid, "", -999999.0, 1});
        }
        auto old_res_opt = impl_->rpc_execute_multi_read(impl_->local_cluster(), old_ops);
        if (!old_res_opt) {
            return ERROR(SYS_LIBRARY_ERROR, "Failed to read previous parent resource via MultiRead");
        }
        const auto& old_res = *old_res_opt;
        for (size_t i = 0; i < old_parents.size(); ++i) {
            const uint64_t old_psid = old_parents[i];
            batch.del_edge(child_sid, "CHILD_OF", 1.0, old_psid);
            batch.del_edge(old_psid, "PARENT_OF", 1.0, child_sid);
            if (old_psid != parent_sid && old_res[i].found && !old_res[i].bytes.empty()) {
                if (auto old_pb = detail::make_validated_buffer(old_res[i].bytes)) {
                    const std::string old_ch(old_pb->view().try_get_str(0, "ch"_hk).value_or(""));
                    old_pb->set_str(0, "ch"_hk, strip_child_from_list(old_ch, child_name));
                    old_pb->set_str(0, "mt"_hk, now);
                    batch.put_node(old_psid, *old_pb);
                }
            }
        }
    }

    std::string entry(child_name);
    if (!context.empty()) {
        entry.push_back('{');
        entry.append(context);
        entry.push_back('}');
    }
    std::string next_children = cur_children.empty() ? entry : (cur_children + ";" + entry);

    pbuf.set_str(0, "ch"_hk, next_children);
    pbuf.set_str(0, "mt"_hk, now);

    const int64_t parent_id = pbuf.view().try_get_i64(0, "id"_hk).value_or(0);
    cbuf.set_str(0, "p"_hk, parent_id > 0 ? std::to_string(parent_id) : std::string(parent_name));
    cbuf.set_str(0, "pc"_hk, context);
    cbuf.set_str(0, "mt"_hk, now);

    batch.put_node(parent_sid, pbuf);
    batch.put_node(child_sid, cbuf);
    batch.add_edge(child_sid, "CHILD_OF", 1.0, parent_sid);
    batch.add_edge(parent_sid, "PARENT_OF", 1.0, child_sid);
    if (!impl_->commit_batch(batch)) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to link child resource");
    }
    return SUCCESS();
}

irods::error CatalogStore::remove_child_resource(std::string_view parent_name,
                                                 std::string_view child_name) {
    snowflake_id_t parent_sid = 0;
    snowflake_id_t child_sid = 0;
    auto err = resolve_resource_name(parent_name, parent_sid);
    if (!err.ok()) return err;
    err = resolve_resource_name(child_name, child_sid);
    if (!err.ok()) return err;

    auto pbuf_opt = impl_->rpc_get_node_payload(impl_->local_cluster(), parent_sid);
    auto cbuf_opt = impl_->rpc_get_node_payload(impl_->local_cluster(), child_sid);
    if (!pbuf_opt || !cbuf_opt) {
        return ERROR(CAT_INVALID_RESOURCE, "Resource payload missing");
    }
    morphe::Buffer pbuf = std::move(*pbuf_opt);
    morphe::Buffer cbuf = std::move(*cbuf_opt);

    // Strip child_name (with optional {ctx}) from semicolon-separated list
    const std::string cur_ch(pbuf.view().try_get_str(0, "ch"_hk).value_or(""));
    const std::string rebuilt = strip_child_from_list(cur_ch, child_name);

    const std::string now = detail::now_epoch_string();
    pbuf.set_str(0, "ch"_hk, rebuilt);
    pbuf.set_str(0, "mt"_hk, now);
    cbuf.set_str(0, "p"_hk, "");
    cbuf.set_str(0, "pc"_hk, "");
    cbuf.set_str(0, "mt"_hk, now);

    morphekvg::MutationBatch batch;
    batch.put_node(parent_sid, pbuf);
    batch.put_node(child_sid, cbuf);
    batch.del_edge(child_sid, "CHILD_OF", 1.0, parent_sid);
    batch.del_edge(parent_sid, "PARENT_OF", 1.0, child_sid);
    if (!impl_->commit_batch(batch)) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to unlink child resource");
    }
    return SUCCESS();
}

irods::error CatalogStore::get_hierarchy_for_resource(std::string_view name,
                                                      std::string& out_hier) {
    out_hier.clear();
    snowflake_id_t cur_sid = 0;
    auto err = resolve_resource_name(name, cur_sid);
    if (!err.ok()) return err;

    std::vector<std::string> chain;
    std::unordered_set<snowflake_id_t> seen;
    chain.emplace_back(name);
    seen.insert(cur_sid);

    for (int depth = 0; depth < 64; ++depth) {
        const auto parents = impl_->rpc_get_neighbors(impl_->local_cluster(), cur_sid, "CHILD_OF");
        if (parents.empty()) break;
        const snowflake_id_t psid = parents.front();
        if (!seen.insert(psid).second) break;
        auto pbuf = impl_->rpc_get_node_payload(impl_->local_cluster(), psid);
        if (!pbuf) break;
        const auto pname = pbuf->view().try_get_str(0, "n"_hk);
        if (!pname || pname->empty()) break;
        chain.emplace_back(*pname);
        cur_sid = psid;
    }

    std::reverse(chain.begin(), chain.end());
    for (size_t i = 0; i < chain.size(); ++i) {
        if (i > 0) out_hier.push_back(';');
        out_hier.append(chain[i]);
    }
    return SUCCESS();
}

irods::error CatalogStore::update_resource_object_count(resc_id_t resc_id, int delta) {
    const snowflake_id_t sid = resolve_id_from_index(EntityType::Resource, "id", std::to_string(resc_id));
    if (sid == 0) {
        return ERROR(CAT_INVALID_RESOURCE, "Resource not found for ID: " + std::to_string(resc_id));
    }
    morphekvg::MutationBatch batch;
    batch.inc_node_int(sid, "obj_cnt", static_cast<int64_t>(delta));
    if (!impl_->commit_batch(batch)) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to update resource object count");
    }
    return SUCCESS();
}

// ============================================================================
// Collections
// ============================================================================

irods::error CatalogStore::register_collection(const collection& coll_in, coll_id_t& out_id) {
    if (coll_in.name.empty()) {
        return ERROR(CAT_INVALID_ARGUMENT, "Collection name cannot be empty");
    }

    collection c = coll_in;
    c.name = detail::normalize_path(c.name);
    const auto [derived_parent, leaf] = detail::split_parent_and_leaf(c.name);
    if (c.parent_name.empty() && c.name != "/") {
        c.parent_name = derived_parent;
    }
    const std::string local_zone = impl_->local_zone();
    if (c.owner_zone.empty()) {
        c.owner_zone = local_zone;
    }
    if (c.inheritance.empty()) {
        c.inheritance = "0";
    }

    if (resolve_id_from_index(EntityType::Collection, "path", c.name) != 0) {
        return ERROR(CATALOG_ALREADY_HAS_ITEM_BY_THAT_NAME,
                     "Collection already exists: " + c.name);
    }

    snowflake_id_t parent_sid = 0;
    if (c.name != "/" && !c.parent_name.empty()) {
        parent_sid = resolve_id_from_index(EntityType::Collection, "path", c.parent_name);
        if (parent_sid != 0 && c.parent_id == 0) {
            if (auto pbuf = impl_->rpc_get_node_payload(impl_->local_cluster(), parent_sid)) {
                c.parent_id = static_cast<coll_id_t>(pbuf->view().try_get_i64(0, "id"_hk).value_or(0));
            }
        }
    }

    if (c.id == 0) {
        auto err = get_next_sequence_value("coll_id", c.id);
        if (!err.ok()) return err;
    }
    out_id = c.id;

    const std::string now = detail::now_epoch_string();
    if (c.create_ts.empty()) c.create_ts = now;
    if (c.modify_ts.empty()) c.modify_ts = now;

    const snowflake_id_t sid = make_id(EntityType::Collection, c.id);
    const std::string hex = format_hex64(sid);
    morphe::Buffer payload = serialize_collection(c);
    payload.set_i64(0, "mid"_hk, 0);

    morphekvg::MutationBatch batch;
    batch.put_node(sid, payload);
    batch.put_raw(index_key_id(EntityType::Collection, c.id), hex);
    batch.put_raw(index_key_name(EntityType::Collection, c.name), hex);
    batch.put_raw(index_key_coll_path(c.name), hex);
    if (c.name != "/") {
        batch.put_raw(detail::index_key_coll_parent_name(c.parent_name, leaf), hex);
    }
    batch.put_raw(index_key_type_entry(EntityType::Collection, sid), hex);

    if (parent_sid != 0) {
        batch.add_edge(sid, "CHILD_OF", 1.0, parent_sid);
        batch.add_edge(parent_sid, "PARENT_OF", 1.0, sid);
    }
    if (c.name == "/" || c.name == "/" + local_zone) {
        if (const snowflake_id_t zsid = get_zone_id(); zsid != 0) {
            batch.add_edge(zsid, "HAS_ROOT_COLL", 1.0, sid);
        }
    }

    if (!impl_->commit_batch(batch)) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to register collection");
    }
    return SUCCESS();
}

irods::error CatalogStore::modify_collection(coll_id_t coll_id,
                                             std::string_view prop,
                                             std::string_view value) {
    const snowflake_id_t sid = resolve_id_from_index(EntityType::Collection, "id", std::to_string(coll_id));
    if (sid == 0) {
        return ERROR(CAT_UNKNOWN_COLLECTION, "Collection not found for ID: " + std::to_string(coll_id));
    }
    auto buf_opt = impl_->rpc_get_node_payload(impl_->local_cluster(), sid);
    if (!buf_opt) {
        return ERROR(CAT_UNKNOWN_COLLECTION, "Collection payload missing");
    }
    morphe::Buffer buf = std::move(*buf_opt);
    const std::string key = map_prop_key("Collection", prop);
    if (key == "id" || key == "n" || key == "pn") {
        return ERROR(CAT_INVALID_ARGUMENT,
                     "Use rename_collection to modify collection path/parent");
    }
    set_or_update_str_field(buf, key, value);
    buf.set_str(0, "mt"_hk, detail::now_epoch_string());

    morphekvg::MutationBatch batch;
    batch.put_node(sid, buf);
    if (!impl_->commit_batch(batch)) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to modify collection");
    }
    return SUCCESS();
}

irods::error CatalogStore::rename_collection(std::string_view old_name, std::string_view new_name) {
    const std::string old_norm = detail::normalize_path(old_name);
    const std::string new_norm = detail::normalize_path(new_name);
    if (old_norm.empty() || new_norm.empty() || old_norm == "/" || new_norm == "/") {
        return ERROR(CAT_INVALID_ARGUMENT, "Invalid collection rename path");
    }
    if (old_norm == new_norm) {
        return SUCCESS();
    }
    if (new_norm.size() > old_norm.size() && new_norm.starts_with(old_norm) &&
        new_norm[old_norm.size()] == '/') {
        return ERROR(CAT_INVALID_ARGUMENT, "Cannot move a collection inside itself");
    }

    const snowflake_id_t root_sid = resolve_id_from_index(EntityType::Collection, "path", old_norm);
    if (root_sid == 0) {
        return ERROR(CAT_UNKNOWN_COLLECTION, "Collection not found: " + old_norm);
    }
    if (resolve_id_from_index(EntityType::Collection, "path", new_norm) != 0) {
        return ERROR(CATALOG_ALREADY_HAS_ITEM_BY_THAT_NAME,
                     "Destination collection already exists: " + new_norm);
    }

    const auto [new_root_parent, new_root_leaf] = detail::split_parent_and_leaf(new_norm);
    if (new_root_parent.empty() || new_root_leaf.empty()) {
        return ERROR(CAT_INVALID_ARGUMENT, "Invalid destination collection path: " + new_norm);
    }
    // Reject collision with an existing DataObject at the destination path
    if (auto existing_do = impl_->rpc_get_raw_key(
            impl_->local_cluster(), index_key_data_path(new_root_parent, new_root_leaf));
        existing_do && detail::parse_sid_value(*existing_do).value_or(0) != 0) {
        return ERROR(CATALOG_ALREADY_HAS_ITEM_BY_THAT_NAME,
                     "Destination path already exists as a data object: " + new_norm);
    }
    const snowflake_id_t new_parent_sid =
        resolve_id_from_index(EntityType::Collection, "path", new_root_parent);
    if (new_parent_sid == 0) {
        return ERROR(CAT_UNKNOWN_COLLECTION,
                     "Destination parent collection not found: " + new_root_parent);
    }

    // Fetch root + all descendant collections and data objects
    const std::string old_prefix = old_norm + "/";
    auto sub_colls = impl_->rpc_get_prefix_entries(impl_->local_cluster(),
                                                   "idx:Collection:path:" + old_prefix);
    auto sub_datas = impl_->rpc_get_prefix_entries(impl_->local_cluster(),
                                                   "idx:DataObject:pn:" + old_prefix);

    std::vector<snowflake_id_t> coll_sids;
    coll_sids.reserve(1 + sub_colls.size());
    coll_sids.push_back(root_sid);
    for (const auto& [_, v] : sub_colls) {
        if (auto sid = detail::parse_sid_value(v); sid && *sid != 0 && *sid != root_sid) {
            coll_sids.push_back(*sid);
        }
    }

    std::vector<snowflake_id_t> data_sids;
    data_sids.reserve(sub_datas.size());
    for (const auto& [_, v] : sub_datas) {
        if (auto sid = detail::parse_sid_value(v); sid && *sid != 0) {
            data_sids.push_back(*sid);
        }
    }

    std::vector<morphekvg::GraphReadOp> ops;
    ops.reserve(coll_sids.size() + data_sids.size());
    for (snowflake_id_t s : coll_sids) {
        morphekvg::GraphReadOp op;
        op.kind = morphekvg::GraphReadKind::NodePayload;
        op.node_id = s;
        ops.push_back(std::move(op));
    }
    for (snowflake_id_t s : data_sids) {
        morphekvg::GraphReadOp op;
        op.kind = morphekvg::GraphReadKind::NodePayload;
        op.node_id = s;
        ops.push_back(std::move(op));
    }
    auto res_opt = impl_->rpc_execute_multi_read(impl_->local_cluster(), ops);
    if (!res_opt) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to read subtree payloads for collection rename");
    }
    const auto& res = *res_opt;

    int64_t new_parent_irods_id = 0;
    if (auto pbuf = impl_->rpc_get_node_payload(impl_->local_cluster(), new_parent_sid)) {
        new_parent_irods_id = pbuf->view().try_get_i64(0, "id"_hk).value_or(0);
    }
    const auto old_parents = impl_->rpc_get_neighbors(impl_->local_cluster(), root_sid, "CHILD_OF");

    const std::string now = detail::now_epoch_string();
    morphekvg::MutationBatch batch;

    for (size_t i = 0; i < coll_sids.size(); ++i) {
        if (i >= res.size() || !res[i].found || res[i].bytes.empty()) continue;
        auto cb_opt = detail::make_validated_buffer(res[i].bytes);
        if (!cb_opt) continue;
        morphe::Buffer cb = std::move(*cb_opt);
        collection c = deserialize_collection(cb.view());
        const std::string old_cpath = c.name;
        if (old_cpath.size() < old_norm.size() || !old_cpath.starts_with(old_norm)) {
            continue;
        }
        const auto [old_p, old_leaf] = detail::split_parent_and_leaf(old_cpath);
        const std::string new_cpath =
            (old_cpath == old_norm) ? new_norm : (new_norm + old_cpath.substr(old_norm.size()));
        const auto [new_p, new_leaf] = detail::split_parent_and_leaf(new_cpath);

        cb.set_str(0, "n"_hk, new_cpath);
        cb.set_str(0, "pn"_hk, new_p);
        if (coll_sids[i] == root_sid && new_parent_irods_id > 0) {
            cb.set_i64(0, "pid"_hk, new_parent_irods_id);
        }
        cb.set_str(0, "mt"_hk, now);

        const std::string hex = format_hex64(coll_sids[i]);
        batch.put_node(coll_sids[i], cb);
        batch.del_raw(index_key_name(EntityType::Collection, old_cpath));
        batch.del_raw(index_key_coll_path(old_cpath));
        if (old_cpath != "/") {
            batch.del_raw(detail::index_key_coll_parent_name(old_p, old_leaf));
        }
        batch.put_raw(index_key_name(EntityType::Collection, new_cpath), hex);
        batch.put_raw(index_key_coll_path(new_cpath), hex);
        if (new_cpath != "/") {
            batch.put_raw(detail::index_key_coll_parent_name(new_p, new_leaf), hex);
        }

        if (coll_sids[i] == root_sid) {
            for (uint64_t op_sid : old_parents) {
                batch.del_edge(root_sid, "CHILD_OF", 1.0, op_sid);
                batch.del_edge(op_sid, "PARENT_OF", 1.0, root_sid);
            }
            batch.add_edge(root_sid, "CHILD_OF", 1.0, new_parent_sid);
            batch.add_edge(new_parent_sid, "PARENT_OF", 1.0, root_sid);
        }
        if (!impl_->flush_if_chunk_full(batch)) {
            return ERROR(SYS_LIBRARY_ERROR, "Failed to flush collection rename batch");
        }
    }

    for (size_t i = 0; i < data_sids.size(); ++i) {
        const size_t ri = coll_sids.size() + i;
        if (ri >= res.size() || !res[ri].found || res[ri].bytes.empty()) continue;
        auto db_opt = detail::make_validated_buffer(res[ri].bytes);
        if (!db_opt) continue;
        morphe::Buffer db = std::move(*db_opt);
        data_object d = deserialize_data_object(db.view());
        const std::string old_coll = d.coll_name;
        if (old_coll.size() < old_norm.size() || !old_coll.starts_with(old_norm)) {
            continue;
        }
        const std::string new_coll =
            (old_coll == old_norm) ? new_norm : (new_norm + old_coll.substr(old_norm.size()));
        const std::string new_fp = detail::normalize_join_path(new_coll, d.name);

        db.set_str(0, "pn"_hk, new_coll);
        db.set_str(0, "fp"_hk, new_fp);
        db.set_str(0, "mt"_hk, now);

        const std::string hex = format_hex64(data_sids[i]);
        batch.put_node(data_sids[i], db);
        batch.del_raw(index_key_data_path(old_coll, d.name));
        batch.del_raw(index_key_data_parent_name(old_coll, d.name));
        batch.put_raw(index_key_data_path(new_coll, d.name), hex);
        batch.put_raw(index_key_data_parent_name(new_coll, d.name), hex);

        if (!impl_->flush_if_chunk_full(batch)) {
            return ERROR(SYS_LIBRARY_ERROR, "Failed to flush data object rename batch");
        }
    }

    if (!impl_->commit_batch(batch)) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to commit collection rename");
    }
    CatalogStore::bump_write_generation();
    return SUCCESS();
}

irods::error CatalogStore::is_collection_empty(coll_id_t coll_id, bool& out_is_empty) {
    out_is_empty = false;
    const snowflake_id_t sid = resolve_id_from_index(EntityType::Collection, "id", std::to_string(coll_id));
    if (sid == 0) {
        return ERROR(CAT_UNKNOWN_COLLECTION, "Collection not found for ID: " + std::to_string(coll_id));
    }
    auto buf_opt = impl_->rpc_get_node_payload(impl_->local_cluster(), sid);
    if (!buf_opt) {
        return ERROR(CAT_UNKNOWN_COLLECTION, "Collection payload missing");
    }
    const collection c = deserialize_collection(buf_opt->view());
    const std::string dir_pfx = (c.name == "/") ? "/" : (c.name + "/");

    std::vector<morphekvg::GraphReadOp> ops(2);
    ops[0].kind = morphekvg::GraphReadKind::PrefixScan;
    ops[0].key_or_label = "idx:Collection:path:" + dir_pfx;
    ops[0].limit = 2;

    ops[1].kind = morphekvg::GraphReadKind::PrefixScan;
    ops[1].key_or_label = "idx:DataObject:pn:" + dir_pfx;
    ops[1].limit = 1;

    auto res_opt = impl_->rpc_execute_multi_read(impl_->local_cluster(), ops);
    if (!res_opt) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to check collection emptiness via MultiRead");
    }
    const auto& res = *res_opt;
    for (const auto& [k, v] : res[0].kv_entries) {
        if (auto sub_sid = detail::parse_sid_value(v); sub_sid && *sub_sid != sid) {
            out_is_empty = false;
            return SUCCESS();
        }
    }
    if (!res[1].kv_entries.empty()) {
        out_is_empty = false;
        return SUCCESS();
    }
    out_is_empty = true;
    return SUCCESS();
}

irods::error CatalogStore::delete_collection(coll_id_t coll_id,
                                             snowflake_id_t resolved_sid,
                                             std::string_view resolved_payload) {
    const snowflake_id_t sid =
        (resolved_sid != 0) ? resolved_sid
                            : resolve_id_from_index(EntityType::Collection, "id", std::to_string(coll_id));
    if (sid == 0) {
        return ERROR(CAT_UNKNOWN_COLLECTION, "Collection not found");
    }

    collection c;
    if (auto tmp = detail::make_validated_buffer(resolved_payload)) {
        c = deserialize_collection(tmp->view());
    } else {
        auto buf_opt = impl_->rpc_get_node_payload(impl_->local_cluster(), sid);
        if (!buf_opt) {
            return ERROR(CAT_UNKNOWN_COLLECTION, "Collection payload missing");
        }
        c = deserialize_collection(buf_opt->view());
    }

    bool empty = false;
    auto err = is_collection_empty(c.id != 0 ? c.id : coll_id, empty);
    if (!err.ok()) return err;
    if (!empty) {
        return ERROR(CAT_COLLECTION_NOT_EMPTY, "Collection is not empty: " + c.name);
    }

    // Fetch edges in one MultiRead
    std::vector<morphekvg::GraphReadOp> ops(5);
    ops[0] = {morphekvg::GraphReadKind::OutNeighbors, sid, "CHILD_OF", -999999.0, 16};
    ops[1] = {morphekvg::GraphReadKind::OutNeighbors, sid, "HAS_METADATA", -999999.0, 10000};
    ops[2] = {morphekvg::GraphReadKind::OutNeighbors, sid, "HAS_ACCESS", -999999.0, 10000};
    ops[3] = {morphekvg::GraphReadKind::InNeighbors, sid, "HAS_ROOT_COLL", -999999.0, 16};
    ops[4] = {morphekvg::GraphReadKind::InNeighbors, sid, "FOR_OBJECT", -999999.0, 1000};
    auto res_opt = impl_->rpc_execute_multi_read(impl_->local_cluster(), ops);
    if (!res_opt) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to read collection edges via MultiRead");
    }
    const auto& res = *res_opt;

    morphekvg::MutationBatch batch;
    for (uint64_t psid : res[0].neighbors) {
        batch.del_edge(sid, "CHILD_OF", 1.0, psid);
        batch.del_edge(psid, "PARENT_OF", 1.0, sid);
    }
    for (uint64_t zsid : res[3].neighbors) {
        batch.del_edge(zsid, "HAS_ROOT_COLL", 1.0, sid);
    }
    for (uint64_t tsid : res[4].neighbors) {
        batch.del_edge(tsid, "FOR_OBJECT", 1.0, sid);
    }

    auto cerr = stage_delete_attached_meta_and_access(
        *impl_, batch, sid, EntityType::Collection, res[1].neighbors, res[2].neighbors);
    if (!cerr.ok()) return cerr;

    const auto [p_path, leaf] = detail::split_parent_and_leaf(c.name);
    batch.del_node(sid);
    if (c.id != 0) batch.del_raw(index_key_id(EntityType::Collection, c.id));
    if (!c.name.empty()) {
        batch.del_raw(index_key_name(EntityType::Collection, c.name));
        batch.del_raw(index_key_coll_path(c.name));
        batch.del_raw("lquota:" + detail::normalize_path(c.name));
        if (c.name != "/") {
            batch.del_raw(detail::index_key_coll_parent_name(p_path, leaf));
        }
    }
    batch.del_raw(index_key_type_entry(EntityType::Collection, sid));

    if (!impl_->commit_batch(batch)) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to delete collection");
    }
    return SUCCESS();
}

irods::error CatalogStore::get_collection_subtree_ids(snowflake_id_t coll_sid,
                                                      std::vector<snowflake_id_t>& out_ids) {
    out_ids.clear();
    if (coll_sid == 0) {
        return ERROR(CAT_UNKNOWN_COLLECTION, "Invalid collection SID");
    }
    auto buf_opt = impl_->rpc_get_node_payload(impl_->local_cluster(), coll_sid);
    if (!buf_opt) {
        return ERROR(CAT_UNKNOWN_COLLECTION, "Collection not found");
    }
    const collection c = deserialize_collection(buf_opt->view());
    out_ids.push_back(coll_sid);

    const std::string pfx = (c.name == "/") ? "idx:Collection:path:/"
                                            : ("idx:Collection:path:" + c.name + "/");
    auto entries = impl_->rpc_get_prefix_entries(impl_->local_cluster(), pfx);
    out_ids.reserve(1 + entries.size());
    for (const auto& [_, v] : entries) {
        if (auto sid = detail::parse_sid_value(v); sid && *sid != 0 && *sid != coll_sid) {
            out_ids.push_back(*sid);
        }
    }
    return SUCCESS();
}

irods::error CatalogStore::get_child_collection_ids(snowflake_id_t parent_sid,
                                                    std::string_view parent_path,
                                                    std::vector<snowflake_id_t>& out_ids) {
    out_ids.clear();
    snowflake_id_t sid = parent_sid;
    if (sid == 0 && !parent_path.empty()) {
        sid = resolve_id_from_index(EntityType::Collection, "path",
                                    detail::normalize_path(parent_path));
    }
    if (sid == 0) {
        return ERROR(CAT_UNKNOWN_COLLECTION, "Parent collection not found");
    }
    out_ids = impl_->rpc_get_neighbors(impl_->local_cluster(), sid, "PARENT_OF");
    return SUCCESS();
}

// ============================================================================
// Data Objects & Replicas
// ============================================================================

irods::error CatalogStore::register_data_object(const data_object& obj_in,
                                                data_id_t& out_id,
                                                const replica* initial_repl,
                                                bool skip_existence_check) {
    if (obj_in.name.empty()) {
        return ERROR(CAT_INVALID_ARGUMENT, "Data object name cannot be empty");
    }

    data_object d = obj_in;
    snowflake_id_t coll_sid = 0;

    if (!d.coll_name.empty()) {
        d.coll_name = detail::normalize_path(d.coll_name);
        coll_sid = resolve_id_from_index(EntityType::Collection, "path", d.coll_name);
        if (coll_sid != 0 && d.coll_id == 0) {
            if (auto cbuf = impl_->rpc_get_node_payload(impl_->local_cluster(), coll_sid)) {
                d.coll_id = static_cast<coll_id_t>(cbuf->view().try_get_i64(0, "id"_hk).value_or(0));
            }
        }
    } else if (d.coll_id != 0) {
        coll_sid = resolve_id_from_index(EntityType::Collection, "id", std::to_string(d.coll_id));
        if (coll_sid != 0) {
            if (auto cbuf = impl_->rpc_get_node_payload(impl_->local_cluster(), coll_sid)) {
                d.coll_name.assign(cbuf->view().try_get_str(0, "n"_hk).value_or(""));
            }
        }
    }

    if (coll_sid == 0 || d.coll_name.empty()) {
        return ERROR(CAT_UNKNOWN_COLLECTION, "Parent collection not found for data object");
    }
    d.full_path = detail::normalize_join_path(d.coll_name, d.name);

    if (!skip_existence_check) {
        auto existing = impl_->rpc_get_raw_key(impl_->local_cluster(),
                                               index_key_data_path(d.coll_name, d.name));
        if (existing && detail::parse_sid_value(*existing).value_or(0) != 0) {
            return ERROR(CATALOG_ALREADY_HAS_ITEM_BY_THAT_NAME,
                         "Data object already exists: " + d.full_path);
        }
    }

    if (d.id == 0) {
        auto err = get_next_sequence_value("data_id", d.id);
        if (!err.ok()) return err;
    }
    out_id = d.id;

    const std::string now = detail::now_epoch_string();
    if (d.create_ts.empty()) d.create_ts = now;
    if (d.modify_ts.empty()) d.modify_ts = now;
    if (d.owner_zone.empty()) d.owner_zone = impl_->local_zone();
    if (d.type.empty()) d.type = "generic";
    if (initial_repl != nullptr && d.size == 0 && initial_repl->size > 0) {
        d.size = static_cast<uint64_t>(initial_repl->size);
    }

    const snowflake_id_t data_sid = make_id(EntityType::DataObject, d.id);
    const std::string hex = format_hex64(data_sid);
    morphe::Buffer payload = serialize_data_object(d);
    payload.set_i64(0, "mid"_hk, 0);

    morphekvg::MutationBatch batch;
    batch.put_node(data_sid, payload);
    batch.put_raw(index_key_id(EntityType::DataObject, d.id), hex);
    batch.put_raw(index_key_data_path(d.coll_name, d.name), hex);
    batch.put_raw(index_key_data_parent_name(d.coll_name, d.name), hex);
    batch.put_raw(index_key_type_entry(EntityType::DataObject, data_sid), hex);
    if (coll_sid != 0) {
        batch.add_edge(data_sid, "IN_COLLECTION", 1.0, coll_sid);
    }

    if (initial_repl != nullptr) {
        replica r = *initial_repl;
        r.data_id = d.id;
        if (r.modify_ts.empty()) r.modify_ts = now;
        if (r.status.empty()) r.status = "1";
        const snowflake_id_t repl_sid =
            detail::make_replica_sid(impl_->local_cluster(), r.data_id, r.replica_number);
        const std::string rhex = format_hex64(repl_sid);
        batch.put_node(repl_sid, serialize_replica(r));
        batch.put_raw(index_key_type_entry(EntityType::Replica, repl_sid), rhex);
        batch.add_edge(data_sid, "HAS_REPLICA", 1.0, repl_sid);

        if (r.resource_id != 0) {
            const snowflake_id_t resc_sid = make_id(EntityType::Resource, r.resource_id);
            batch.add_edge(repl_sid, "STORED_ON", 1.0, resc_sid);
        }
    }

    if (!impl_->commit_batch(batch)) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to register data object");
    }
    return SUCCESS();
}

irods::error CatalogStore::delete_data_object(data_id_t id) {
    const snowflake_id_t data_sid = resolve_id_from_index(EntityType::DataObject, "id", std::to_string(id));
    if (data_sid == 0) {
        return ERROR(CAT_NO_ROWS_FOUND, "Data object not found for ID: " + std::to_string(id));
    }

    // Fetch payload + all incident edges in 1 MultiRead
    std::vector<morphekvg::GraphReadOp> ops(6);
    ops[0] = {morphekvg::GraphReadKind::NodePayload, data_sid, "", -999999.0, 1};
    ops[1] = {morphekvg::GraphReadKind::OutNeighbors, data_sid, "IN_COLLECTION", -999999.0, 16};
    ops[2] = {morphekvg::GraphReadKind::OutNeighbors, data_sid, "HAS_REPLICA", -999999.0, 1000};
    ops[3] = {morphekvg::GraphReadKind::OutNeighbors, data_sid, "HAS_METADATA", -999999.0, 10000};
    ops[4] = {morphekvg::GraphReadKind::OutNeighbors, data_sid, "HAS_ACCESS", -999999.0, 10000};
    ops[5] = {morphekvg::GraphReadKind::InNeighbors, data_sid, "FOR_OBJECT", -999999.0, 1000};
    auto res_opt = impl_->rpc_execute_multi_read(impl_->local_cluster(), ops);
    if (!res_opt) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to read data object details via MultiRead");
    }
    const auto& res = *res_opt;
    if (res.empty() || !res[0].found || res[0].bytes.empty()) {
        return ERROR(CAT_NO_ROWS_FOUND, "Data object payload missing");
    }
    auto db_opt = detail::make_validated_buffer(res[0].bytes);
    if (!db_opt) {
        return ERROR(SYS_LIBRARY_ERROR, "Corrupt data object payload");
    }
    const data_object d = deserialize_data_object(db_opt->view());

    const auto& coll_sids = res[1].neighbors;
    const auto& repl_sids = res[2].neighbors;
    const auto& meta_sids = res[3].neighbors;
    const auto& acc_sids = res[4].neighbors;
    const auto& ticket_sids = res[5].neighbors;

    // Fetch secondary details (replica STORED_ON, metadata payloads, access GRANTED_TO) in 1 MultiRead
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
        auto sub_res_opt = impl_->rpc_execute_multi_read(impl_->local_cluster(), sub_ops);
        if (!sub_res_opt) {
            return ERROR(SYS_LIBRARY_ERROR, "Failed to read data object dependencies via MultiRead");
        }
        sub_res = std::move(*sub_res_opt);
    }

    morphekvg::MutationBatch batch;
    for (uint64_t csid : coll_sids) {
        batch.del_edge(data_sid, "IN_COLLECTION", 1.0, csid);
    }
    for (uint64_t tsid : ticket_sids) {
        batch.del_edge(tsid, "FOR_OBJECT", 1.0, data_sid);
    }

    size_t idx = 0;
    for (uint64_t rsid : repl_sids) {
        batch.del_edge(data_sid, "HAS_REPLICA", 1.0, rsid);
        for (uint64_t resc_sid : sub_res[idx].neighbors) {
            batch.del_edge(rsid, "STORED_ON", 1.0, resc_sid);
        }
        batch.del_node(rsid);
        batch.del_raw(index_key_type_entry(EntityType::Replica, rsid));
        ++idx;
    }

    const std::string avu_scope = avu_property_scope(EntityType::DataObject);
    for (uint64_t msid : meta_sids) {
        batch.del_edge(data_sid, "HAS_METADATA", 1.0, msid);
        batch.del_node(msid);
        batch.del_raw(index_key_type_entry(EntityType::Metadata, msid));
        if (sub_res[idx].found && !sub_res[idx].bytes.empty()) {
            if (auto mb = detail::make_validated_buffer(sub_res[idx].bytes)) {
                const avu a = deserialize_avu(mb->view());
                if (a.id != 0) batch.del_raw(index_key_id(EntityType::Metadata, a.id));
                batch.del_raw(detail::index_key_avu_entry(a.attribute, a.value, msid));
                detail::append_avu_pidx_dels(batch, avu_scope, a.attribute, a.value, a.units, data_sid);
            }
        }
        ++idx;
    }

    for (uint64_t asid : acc_sids) {
        batch.del_edge(data_sid, "HAS_ACCESS", 1.0, asid);
        for (uint64_t usid : sub_res[idx].neighbors) {
            batch.del_edge(asid, "GRANTED_TO", 1.0, usid);
        }
        batch.del_node(asid);
        batch.del_raw(index_key_type_entry(EntityType::Access, asid));
        ++idx;
    }

    batch.del_node(data_sid);
    batch.del_raw(index_key_id(EntityType::DataObject, d.id != 0 ? d.id : id));
    if (!d.coll_name.empty() && !d.name.empty()) {
        batch.del_raw(index_key_data_path(d.coll_name, d.name));
        batch.del_raw(index_key_data_parent_name(d.coll_name, d.name));
    }
    batch.del_raw(index_key_type_entry(EntityType::DataObject, data_sid));

    if (!impl_->commit_batch(batch)) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to delete data object");
    }
    return SUCCESS();
}

irods::error CatalogStore::modify_data_object(data_id_t obj_id,
                                              std::string_view prop,
                                              std::string_view value) {
    const snowflake_id_t sid = resolve_id_from_index(EntityType::DataObject, "id", std::to_string(obj_id));
    if (sid == 0) {
        return ERROR(CAT_NO_ROWS_FOUND, "Data object not found: " + std::to_string(obj_id));
    }
    auto buf_opt = impl_->rpc_get_node_payload(impl_->local_cluster(), sid);
    if (!buf_opt) {
        return ERROR(CAT_NO_ROWS_FOUND, "Data object payload missing");
    }
    morphe::Buffer buf = std::move(*buf_opt);
    const std::string key = map_prop_key("DataObject", prop);
    if (key == "id" || key == "cid" || key == "n" || key == "pn" || key == "fp") {
        return ERROR(CAT_INVALID_ARGUMENT,
                     "Use rename_object or move_data_object to modify data object identity/path");
    }
    if (key == "sz") {
        if (auto iv = detail::parse_i64_dec(value)) {
            set_or_update_i64_field(buf, key, *iv);
        } else {
            return ERROR(CAT_INVALID_ARGUMENT, "Invalid numeric data size: " + std::string(value));
        }
    } else {
        set_or_update_str_field(buf, key, value);
    }
    buf.set_str(0, "mt"_hk, detail::now_epoch_string());

    morphekvg::MutationBatch batch;
    batch.put_node(sid, buf);
    if (!impl_->commit_batch(batch)) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to modify data object");
    }
    return SUCCESS();
}

irods::error CatalogStore::rename_object(uint64_t obj_id, std::string_view new_name) {
    if (new_name.empty()) {
        return ERROR(CAT_INVALID_ARGUMENT, "New name cannot be empty");
    }
    const std::string id_str = std::to_string(obj_id);

    // Check if DataObject first
    if (const snowflake_id_t data_sid = resolve_id_from_index(EntityType::DataObject, "id", id_str);
        data_sid != 0) {
        auto buf_opt = impl_->rpc_get_node_payload(impl_->local_cluster(), data_sid);
        if (!buf_opt) {
            return ERROR(CAT_NO_ROWS_FOUND, "Data object payload missing");
        }
        morphe::Buffer buf = std::move(*buf_opt);
        const data_object d = deserialize_data_object(buf.view());
        const std::string leaf = (new_name.find('/') != std::string_view::npos)
                                     ? detail::split_parent_and_leaf(detail::normalize_path(new_name)).second
                                     : std::string(new_name);
        if (leaf == d.name) {
            return SUCCESS();
        }
        if (auto existing = impl_->rpc_get_raw_key(impl_->local_cluster(),
                                                   index_key_data_path(d.coll_name, leaf));
            existing && detail::parse_sid_value(*existing).value_or(0) != 0) {
            return ERROR(CATALOG_ALREADY_HAS_ITEM_BY_THAT_NAME,
                         "Data object already exists: " + detail::normalize_join_path(d.coll_name, leaf));
        }

        const std::string new_fp = detail::normalize_join_path(d.coll_name, leaf);
        buf.set_str(0, "n"_hk, leaf);
        buf.set_str(0, "fp"_hk, new_fp);
        buf.set_str(0, "mt"_hk, detail::now_epoch_string());

        const std::string hex = format_hex64(data_sid);
        morphekvg::MutationBatch batch;
        batch.put_node(data_sid, buf);
        batch.del_raw(index_key_data_path(d.coll_name, d.name));
        batch.del_raw(index_key_data_parent_name(d.coll_name, d.name));
        batch.put_raw(index_key_data_path(d.coll_name, leaf), hex);
        batch.put_raw(index_key_data_parent_name(d.coll_name, leaf), hex);
        if (!impl_->commit_batch(batch)) {
            return ERROR(SYS_LIBRARY_ERROR, "Failed to rename data object");
        }
        return SUCCESS();
    }

    // Check if Collection
    if (const snowflake_id_t coll_sid = resolve_id_from_index(EntityType::Collection, "id", id_str);
        coll_sid != 0) {
        auto buf_opt = impl_->rpc_get_node_payload(impl_->local_cluster(), coll_sid);
        if (!buf_opt) {
            return ERROR(CAT_UNKNOWN_COLLECTION, "Collection payload missing");
        }
        const collection c = deserialize_collection(buf_opt->view());
        const std::string target_path =
            (!new_name.empty() && new_name.front() == '/')
                ? std::string(new_name)
                : detail::normalize_join_path(c.parent_name, new_name);
        return rename_collection(c.name, target_path);
    }

    return ERROR(CAT_NO_ROWS_FOUND, "Object not found for ID: " + id_str);
}

irods::error CatalogStore::move_data_object(data_id_t obj_id, coll_id_t target_coll_id) {
    const snowflake_id_t data_sid =
        resolve_id_from_index(EntityType::DataObject, "id", std::to_string(obj_id));
    if (data_sid == 0) {
        return ERROR(CAT_NO_ROWS_FOUND, "Data object not found: " + std::to_string(obj_id));
    }
    const snowflake_id_t target_coll_sid =
        resolve_id_from_index(EntityType::Collection, "id", std::to_string(target_coll_id));
    if (target_coll_sid == 0) {
        return ERROR(CAT_UNKNOWN_COLLECTION,
                     "Target collection not found: " + std::to_string(target_coll_id));
    }

    auto dbuf_opt = impl_->rpc_get_node_payload(impl_->local_cluster(), data_sid);
    auto cbuf_opt = impl_->rpc_get_node_payload(impl_->local_cluster(), target_coll_sid);
    if (!dbuf_opt || !cbuf_opt) {
        return ERROR(CAT_NO_ROWS_FOUND, "Missing data object or target collection payload");
    }
    morphe::Buffer dbuf = std::move(*dbuf_opt);
    const data_object d = deserialize_data_object(dbuf.view());
    const collection dst_c = deserialize_collection(cbuf_opt->view());

    if (d.coll_name == dst_c.name) {
        return SUCCESS();
    }
    if (auto existing = impl_->rpc_get_raw_key(impl_->local_cluster(),
                                               index_key_data_path(dst_c.name, d.name));
        existing && detail::parse_sid_value(*existing).value_or(0) != 0) {
        return ERROR(CATALOG_ALREADY_HAS_ITEM_BY_THAT_NAME,
                     "Data object already exists in destination collection");
    }

    const auto old_colls = impl_->rpc_get_neighbors(impl_->local_cluster(), data_sid, "IN_COLLECTION");
    const std::string new_fp = detail::normalize_join_path(dst_c.name, d.name);

    dbuf.set_i64(0, "cid"_hk, static_cast<int64_t>(target_coll_id));
    dbuf.set_str(0, "pn"_hk, dst_c.name);
    dbuf.set_str(0, "fp"_hk, new_fp);
    dbuf.set_str(0, "mt"_hk, detail::now_epoch_string());

    const std::string hex = format_hex64(data_sid);
    morphekvg::MutationBatch batch;
    batch.put_node(data_sid, dbuf);
    for (uint64_t old_csid : old_colls) {
        batch.del_edge(data_sid, "IN_COLLECTION", 1.0, old_csid);
    }
    batch.add_edge(data_sid, "IN_COLLECTION", 1.0, target_coll_sid);
    batch.del_raw(index_key_data_path(d.coll_name, d.name));
    batch.del_raw(index_key_data_parent_name(d.coll_name, d.name));
    batch.put_raw(index_key_data_path(dst_c.name, d.name), hex);
    batch.put_raw(index_key_data_parent_name(dst_c.name, d.name), hex);

    if (!impl_->commit_batch(batch)) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to move data object");
    }
    return SUCCESS();
}

irods::error CatalogStore::register_replica(const replica& repl_in) {
    if (repl_in.data_id == 0) {
        return ERROR(CAT_INVALID_ARGUMENT, "Replica data_id cannot be 0");
    }
    const snowflake_id_t data_sid =
        resolve_id_from_index(EntityType::DataObject, "id", std::to_string(repl_in.data_id));
    if (data_sid == 0) {
        return ERROR(CAT_NO_ROWS_FOUND, "Data object not found for replica");
    }

    replica r = repl_in;
    if (r.modify_ts.empty()) r.modify_ts = detail::now_epoch_string();
    if (r.status.empty()) r.status = "1";

    const snowflake_id_t repl_sid =
        detail::make_replica_sid(impl_->local_cluster(), r.data_id, r.replica_number);
    const std::string rhex = format_hex64(repl_sid);

    morphekvg::MutationBatch batch;
    batch.put_node(repl_sid, serialize_replica(r));
    batch.put_raw(index_key_type_entry(EntityType::Replica, repl_sid), rhex);
    batch.add_edge(data_sid, "HAS_REPLICA", 1.0, repl_sid);
    if (r.resource_id != 0) {
        const snowflake_id_t resc_sid = make_id(EntityType::Resource, r.resource_id);
        batch.add_edge(repl_sid, "STORED_ON", 1.0, resc_sid);
    }
    if (!impl_->commit_batch(batch)) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to register replica");
    }
    return SUCCESS();
}

irods::error CatalogStore::unregister_replica(data_id_t data_id, uint32_t repl_num) {
    const snowflake_id_t data_sid =
        resolve_id_from_index(EntityType::DataObject, "id", std::to_string(data_id));
    if (data_sid == 0) {
        return ERROR(CAT_NO_ROWS_FOUND, "Data object not found");
    }
    const snowflake_id_t repl_sid =
        detail::make_replica_sid(impl_->local_cluster(), data_id, repl_num);
    if (!impl_->rpc_get_node_payload_raw(impl_->local_cluster(), repl_sid).has_value()) {
        return ERROR(CAT_NO_ROWS_FOUND, "Replica not found");
    }
    const auto rescs = impl_->rpc_get_neighbors(impl_->local_cluster(), repl_sid, "STORED_ON");

    morphekvg::MutationBatch batch;
    batch.del_edge(data_sid, "HAS_REPLICA", 1.0, repl_sid);
    for (uint64_t resc_sid : rescs) {
        batch.del_edge(repl_sid, "STORED_ON", 1.0, resc_sid);
    }
    batch.del_node(repl_sid);
    batch.del_raw(index_key_type_entry(EntityType::Replica, repl_sid));
    if (!impl_->commit_batch(batch)) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to unregister replica");
    }
    return SUCCESS();
}

irods::error CatalogStore::update_replica_access_time(data_id_t data_id,
                                                      uint32_t repl_num,
                                                      std::string_view access_time) {
    const snowflake_id_t repl_sid =
        detail::make_replica_sid(impl_->local_cluster(), data_id, repl_num);
    auto buf_opt = impl_->rpc_get_node_payload(impl_->local_cluster(), repl_sid);
    if (!buf_opt) {
        return ERROR(CAT_NO_ROWS_FOUND, "Replica not found");
    }
    morphe::Buffer buf = std::move(*buf_opt);
    buf.set_str(0, "at"_hk, access_time.empty() ? detail::now_epoch_string() : std::string(access_time));

    morphekvg::MutationBatch batch;
    batch.put_node(repl_sid, buf);
    if (!impl_->commit_batch(batch)) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to update replica access time");
    }
    return SUCCESS();
}

irods::error CatalogStore::modify_replicas_for_data_object(
    data_id_t obj_id,
    uint32_t repl_num,
    std::string_view resc_hier,
    const std::vector<std::pair<std::string, std::string>>& updates,
    bool all_repl_status,
    bool all_replicas) {
    const snowflake_id_t data_sid =
        resolve_id_from_index(EntityType::DataObject, "id", std::to_string(obj_id));
    if (data_sid == 0) {
        return ERROR(CAT_NO_ROWS_FOUND, "Data object not found");
    }
    const auto repl_sids = impl_->rpc_get_neighbors(impl_->local_cluster(), data_sid, "HAS_REPLICA");
    if (repl_sids.empty()) {
        return ERROR(CAT_NO_ROWS_FOUND, "No replicas found for data object");
    }

    std::vector<morphekvg::GraphReadOp> ops;
    ops.reserve(repl_sids.size() * 2);
    for (uint64_t rsid : repl_sids) {
        ops.push_back({morphekvg::GraphReadKind::NodePayload, rsid, "", -999999.0, 1});
        ops.push_back({morphekvg::GraphReadKind::OutNeighbors, rsid, "STORED_ON", -999999.0, 16});
    }
    auto res_opt = impl_->rpc_execute_multi_read(impl_->local_cluster(), ops);
    if (!res_opt) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to read replicas via MultiRead");
    }
    const auto& res = *res_opt;

    const std::string now = detail::now_epoch_string();
    morphekvg::MutationBatch batch;
    size_t updated_count = 0;

    for (size_t i = 0; i < repl_sids.size(); ++i) {
        const auto& pay_r = res[i * 2];
        const auto& edge_r = res[i * 2 + 1];
        if (!pay_r.found || pay_r.bytes.empty()) continue;
        auto rb_opt = detail::make_validated_buffer(pay_r.bytes);
        if (!rb_opt) continue;
        morphe::Buffer rb = std::move(*rb_opt);
        const replica r = deserialize_replica(rb.view());
        const bool is_target = all_replicas ||
                               (resc_hier.empty() ? (r.replica_number == repl_num)
                                                  : (r.resc_hier == resc_hier));
        if (!is_target && !all_repl_status) {
            continue;
        }
        bool modified = false;
        std::optional<int64_t> new_rid;
        for (const auto& [prop, val] : updates) {
            const std::string key = map_prop_key("Replica", prop);
            if (!is_target && key != "st") {
                continue;
            }
            if (key == "sz" || key == "rid") {
                if (auto iv = detail::parse_i64_dec(val)) {
                    set_or_update_i64_field(rb, key, *iv);
                    if (key == "rid") new_rid = *iv;
                    modified = true;
                }
            } else {
                set_or_update_str_field(rb, key, val);
                modified = true;
            }
        }
        if (modified) {
            if (new_rid.has_value() && *new_rid != static_cast<int64_t>(r.resource_id)) {
                for (uint64_t old_resc_sid : edge_r.neighbors) {
                    batch.del_edge(repl_sids[i], "STORED_ON", 1.0, old_resc_sid);
                }
                if (r.resource_id != 0) {
                    batch.del_edge(repl_sids[i], "STORED_ON", 1.0,
                                   make_id(EntityType::Resource, r.resource_id));
                }
                if (*new_rid > 0) {
                    batch.add_edge(repl_sids[i], "STORED_ON", 1.0,
                                   make_id(EntityType::Resource, static_cast<uint64_t>(*new_rid)));
                }
            }
            rb.set_str(0, "mt"_hk, now);
            batch.put_node(repl_sids[i], rb);
            ++updated_count;
        }
    }

    if (updated_count == 0) {
        return ERROR(CAT_NO_ROWS_FOUND, "No matching replica found to update");
    }
    if (!impl_->commit_batch(batch)) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to update replicas");
    }
    return SUCCESS();
}

irods::error CatalogStore::modify_data_object_and_replica(
    data_id_t data_id,
    uint32_t repl_num,
    std::string_view resc_hier,
    const std::vector<std::pair<std::string, std::string>>& updates,
    bool all_repl_status,
    bool all_replicas) {
    const snowflake_id_t data_sid =
        resolve_id_from_index(EntityType::DataObject, "id", std::to_string(data_id));
    if (data_sid == 0) {
        return ERROR(CAT_NO_ROWS_FOUND, "Data object not found");
    }

    std::vector<morphekvg::GraphReadOp> init_ops = {
        {morphekvg::GraphReadKind::NodePayload, data_sid, "", -999999.0, 1},
        {morphekvg::GraphReadKind::OutNeighbors, data_sid, "HAS_REPLICA", -999999.0, 1000},
    };
    auto init_opt = impl_->rpc_execute_multi_read(impl_->local_cluster(), init_ops);
    if (!init_opt) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to read data object and replica links via MultiRead");
    }
    const auto& init_res = *init_opt;
    if (!init_res[0].found || init_res[0].bytes.empty()) {
        return ERROR(CAT_NO_ROWS_FOUND, "Data object payload missing");
    }
    auto dbuf_opt = detail::make_validated_buffer(init_res[0].bytes);
    if (!dbuf_opt) {
        return ERROR(SYS_LIBRARY_ERROR, "Corrupt data object payload");
    }
    morphe::Buffer dbuf = std::move(*dbuf_opt);

    const auto& repl_sids = init_res[1].neighbors;
    if (repl_sids.empty()) {
        return ERROR(CAT_NO_ROWS_FOUND, "No replicas found for data object");
    }

    std::vector<morphekvg::GraphReadOp> rops;
    rops.reserve(repl_sids.size() * 2);
    for (uint64_t rsid : repl_sids) {
        rops.push_back({morphekvg::GraphReadKind::NodePayload, rsid, "", -999999.0, 1});
        rops.push_back({morphekvg::GraphReadKind::OutNeighbors, rsid, "STORED_ON", -999999.0, 16});
    }
    auto rres_opt = impl_->rpc_execute_multi_read(impl_->local_cluster(), rops);
    if (!rres_opt) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to read replica payloads via MultiRead");
    }
    const auto& rres = *rres_opt;

    const std::string now = detail::now_epoch_string();
    morphekvg::MutationBatch batch;

    size_t matched_replicas = 0;
    for (size_t i = 0; i < repl_sids.size(); ++i) {
        const auto& pay_r = rres[i * 2];
        const auto& edge_r = rres[i * 2 + 1];
        if (!pay_r.found || pay_r.bytes.empty()) continue;
        auto rb_opt = detail::make_validated_buffer(pay_r.bytes);
        if (!rb_opt) continue;
        morphe::Buffer rb = std::move(*rb_opt);
        const replica r = deserialize_replica(rb.view());
        const bool is_target = all_replicas ||
                               (resc_hier.empty() ? (r.replica_number == repl_num)
                                                  : (r.resc_hier == resc_hier));
        if (!is_target && !all_repl_status) {
            continue;
        }
        if (is_target) {
            ++matched_replicas;
        }
        bool modified = false;
        std::optional<int64_t> new_rid;
        for (const auto& [prop, val] : updates) {
            const std::string key = map_prop_key("Replica", prop);
            if (!is_target && key != "st") {
                continue;
            }
            if (key == "sz" || key == "rid") {
                if (auto iv = detail::parse_i64_dec(val)) {
                    set_or_update_i64_field(rb, key, *iv);
                    if (key == "rid") new_rid = *iv;
                    modified = true;
                }
            } else {
                set_or_update_str_field(rb, key, val);
                modified = true;
            }
        }
        if (modified) {
            if (new_rid.has_value() && *new_rid != static_cast<int64_t>(r.resource_id)) {
                for (uint64_t old_resc_sid : edge_r.neighbors) {
                    batch.del_edge(repl_sids[i], "STORED_ON", 1.0, old_resc_sid);
                }
                if (r.resource_id != 0) {
                    batch.del_edge(repl_sids[i], "STORED_ON", 1.0,
                                   make_id(EntityType::Resource, r.resource_id));
                }
                if (*new_rid > 0) {
                    batch.add_edge(repl_sids[i], "STORED_ON", 1.0,
                                   make_id(EntityType::Resource, static_cast<uint64_t>(*new_rid)));
                }
            }
            rb.set_str(0, "mt"_hk, now);
            batch.put_node(repl_sids[i], rb);
        }
    }

    if (matched_replicas == 0) {
        return ERROR(CAT_NO_ROWS_FOUND, "Target replica not found for data object");
    }

    bool data_changed = false;
    for (const auto& [prop, val] : updates) {
        const std::string key = map_prop_key("DataObject", prop);
        if (key == "sz") {
            if (auto iv = detail::parse_i64_dec(val)) {
                dbuf.set_i64(0, "sz"_hk, *iv);
                data_changed = true;
            }
        } else if (key == "t" || key == "v" || key == "m" || key == "exp" || key == "st" ||
                   key == "cs" || key == "c" || key == "own" || key == "oz" || key == "mt") {
            set_or_update_str_field(dbuf, key, val);
            data_changed = true;
        }
    }
    if (data_changed) {
        dbuf.set_str(0, "mt"_hk, now);
        batch.put_node(data_sid, dbuf);
    }

    if (!impl_->commit_batch(batch)) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to atomically update data object and replica");
    }
    return SUCCESS();
}

uint32_t CatalogStore::get_next_replica_number(data_id_t data_id) {
    const snowflake_id_t data_sid =
        resolve_id_from_index(EntityType::DataObject, "id", std::to_string(data_id));
    if (data_sid == 0) {
        return 0;
    }
    const auto repl_sids = impl_->rpc_get_neighbors(impl_->local_cluster(), data_sid, "HAS_REPLICA");
    if (repl_sids.empty()) {
        return 0;
    }
    std::vector<morphekvg::GraphReadOp> ops;
    ops.reserve(repl_sids.size());
    for (uint64_t rsid : repl_sids) {
        ops.push_back({morphekvg::GraphReadKind::NodePayload, rsid, "", -999999.0, 1});
    }
    auto res_opt = impl_->rpc_execute_multi_read(impl_->local_cluster(), ops);
    if (!res_opt) {
        return std::numeric_limits<uint32_t>::max();
    }
    int64_t max_rn = -1;
    for (const auto& r : *res_opt) {
        if (!r.found || r.bytes.empty()) continue;
        auto rb = detail::make_validated_buffer(r.bytes);
        if (!rb) continue;
        if (auto rn = rb->view().try_get_i64(0, "rn"_hk); rn && *rn > max_rn) {
            max_rn = *rn;
        }
    }
    if (max_rn >= static_cast<int64_t>(std::numeric_limits<uint32_t>::max())) {
        return std::numeric_limits<uint32_t>::max();
    }
    return static_cast<uint32_t>(max_rn + 1);
}

irods::error CatalogStore::finalize_data_object(data_id_t data_id,
                                                uint32_t repl_num,
                                                int64_t data_size,
                                                std::string_view checksum,
                                                std::string_view repl_status,
                                                std::string_view modify_ts) {
    const std::string ts = modify_ts.empty() ? detail::now_epoch_string() : std::string(modify_ts);
    std::vector<std::pair<std::string, std::string>> updates = {
        {"sz", std::to_string(data_size)},
        {"st", std::string(repl_status)},
        {"mt", ts},
    };
    if (!checksum.empty()) {
        updates.emplace_back("cs", std::string(checksum));
    }
    return modify_data_object_and_replica(data_id, repl_num, "", updates, false, false);
}

// ============================================================================
// Tokens, Quotas, Logical Quotas, ServerLoad, GridConfig, Rules, SpecificQueries
// ============================================================================

irods::error CatalogStore::register_token(std::string_view name,
                                          std::string_view value,
                                          std::string_view namespace_str) {
    if (name.empty() || namespace_str.empty()) {
        return ERROR(CAT_INVALID_ARGUMENT, "Token name and namespace cannot be empty");
    }
    uint64_t tok_id = 0;
    auto err = get_next_sequence_value("token_id", tok_id);
    if (!err.ok()) return err;

    const snowflake_id_t sid = make_id(EntityType::Token, tok_id);
    const std::string hex = format_hex64(sid);
    const std::string now = detail::now_epoch_string();

    morphe::Buffer buf;
    buf.init_object();
    buf.set_i64(0, "id"_hk, static_cast<int64_t>(tok_id));
    buf.set_str(0, "ns"_hk, namespace_str);
    buf.set_str(0, "n"_hk, name);
    buf.set_str(0, "v"_hk, value);
    buf.set_str(0, "ct"_hk, now);
    buf.set_str(0, "mt"_hk, now);

    morphekvg::MutationBatch batch;
    batch.put_node(sid, buf);
    batch.put_raw(index_key_id(EntityType::Token, tok_id), hex);
    batch.put_raw(index_key_name(EntityType::Token, name), hex);
    batch.put_raw("idx:Token:ns:" + std::string(namespace_str) + ":" + std::string(name), hex);
    batch.put_raw(index_key_type_entry(EntityType::Token, sid), hex);
    if (!impl_->commit_batch(batch)) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to register token");
    }
    return SUCCESS();
}

irods::error CatalogStore::delete_token(std::string_view name, std::string_view namespace_str) {
    const std::string ns_key = "idx:Token:ns:" + std::string(namespace_str) + ":" + std::string(name);
    auto raw = impl_->rpc_get_raw_key(impl_->local_cluster(), ns_key);
    if (!raw) {
        return ERROR(CAT_NO_ROWS_FOUND, "Token not found");
    }
    const snowflake_id_t sid = detail::parse_sid_value(*raw).value_or(0);
    if (sid == 0) {
        return ERROR(CAT_NO_ROWS_FOUND, "Token SID invalid");
    }
    auto buf_opt = impl_->rpc_get_node_payload(impl_->local_cluster(), sid);
    const int64_t tok_id = buf_opt ? buf_opt->view().try_get_i64(0, "id"_hk).value_or(0) : 0;

    morphekvg::MutationBatch batch;
    batch.del_node(sid);
    if (tok_id > 0) batch.del_raw(index_key_id(EntityType::Token, static_cast<uint64_t>(tok_id)));
    batch.del_raw(index_key_name(EntityType::Token, name));
    batch.del_raw(ns_key);
    batch.del_raw(index_key_type_entry(EntityType::Token, sid));
    if (!impl_->commit_batch(batch)) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to delete token");
    }
    return SUCCESS();
}

irods::error CatalogStore::set_quota(std::string_view user_name,
                                     std::string_view resc_name,
                                     int64_t limit) {
    const snowflake_id_t usid = resolve_user(user_name, "");
    if (usid == 0) {
        return ERROR(CAT_INVALID_USER, "User not found: " + std::string(user_name));
    }
    snowflake_id_t rsid = 0;
    int64_t resc_id = 0;
    if (!resc_name.empty() && resc_name != "total") {
        auto err = resolve_resource_name(resc_name, rsid);
        if (!err.ok()) return err;
        if (auto rb = impl_->rpc_get_node_payload(impl_->local_cluster(), rsid)) {
            resc_id = rb->view().try_get_i64(0, "id"_hk).value_or(0);
        }
    }
    int64_t user_id = 0;
    if (auto ub = impl_->rpc_get_node_payload(impl_->local_cluster(), usid)) {
        user_id = ub->view().try_get_i64(0, "id"_hk).value_or(0);
    }

    const std::string qkey = std::string(user_name) + ":" +
                             (resc_name.empty() ? "total" : std::string(resc_name));
    const snowflake_id_t qsid = detail::make_scoped_sid(impl_->local_cluster(), "Quota", qkey);
    const std::string hex = format_hex64(qsid);

    morphe::Buffer buf;
    buf.init_object();
    buf.set_i64(0, "uid"_hk, user_id);
    buf.set_i64(0, "rid"_hk, resc_id);
    buf.set_i64(0, "l"_hk, limit);
    buf.set_i64(0, "o"_hk, 0);
    buf.set_i64(0, "u"_hk, 0);
    buf.set_str(0, "mt"_hk, detail::now_epoch_string());

    morphekvg::MutationBatch batch;
    batch.put_node(qsid, buf);
    batch.put_raw("idx:Quota:k:" + qkey, hex);
    batch.put_raw("idx:type:Quota:" + hex, hex);
    batch.add_edge(qsid, "LIMITS", 1.0, usid);
    if (rsid != 0) {
        batch.add_edge(qsid, "ON_RESC", 1.0, rsid);
    }
    if (!impl_->commit_batch(batch)) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to set quota");
    }
    return SUCCESS();
}

irods::error CatalogStore::calculate_usage(std::string_view user_name,
                                           std::string_view resc_name,
                                           int64_t& out_usage) {
    out_usage = 0;
    const std::string local_zone = impl_->local_zone();
    const auto [uname, zname] = split_user_and_zone(user_name, "", local_zone);
    int64_t target_resc_id = 0;
    if (!resc_name.empty() && resc_name != "total") {
        snowflake_id_t rsid = 0;
        auto err = resolve_resource_name(resc_name, rsid);
        if (!err.ok()) return err;
        if (auto rb = impl_->rpc_get_node_payload(impl_->local_cluster(), rsid)) {
            target_resc_id = rb->view().try_get_i64(0, "id"_hk).value_or(0);
        }
    }

    auto entries = impl_->rpc_get_prefix_entries(impl_->local_cluster(),
                                                 index_key_type_prefix(EntityType::DataObject));
    if (entries.empty()) return SUCCESS();

    std::vector<snowflake_id_t> dsids;
    dsids.reserve(entries.size());
    std::vector<morphekvg::GraphReadOp> ops;
    ops.reserve(entries.size() * 2);
    for (const auto& [_, v] : entries) {
        if (auto sid = detail::parse_sid_value(v); sid && *sid != 0) {
            dsids.push_back(*sid);
            ops.push_back({morphekvg::GraphReadKind::NodePayload, *sid, "", -999999.0, 1});
            ops.push_back({morphekvg::GraphReadKind::OutNeighbors, *sid, "HAS_REPLICA", -999999.0, 64});
        }
    }
    auto res_opt = impl_->rpc_execute_multi_read(impl_->local_cluster(), ops);
    if (!res_opt) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to read data objects for usage calculation");
    }
    const auto& res = *res_opt;

    auto safe_add_usage = [&](int64_t delta) -> bool {
        if (delta <= 0) return true;
        if (delta > std::numeric_limits<int64_t>::max() - out_usage) {
            return false;
        }
        out_usage += delta;
        return true;
    };

    std::vector<snowflake_id_t> repl_sids;
    for (size_t i = 0; i < dsids.size(); ++i) {
        const auto& nr = res[i * 2];
        const auto& er = res[i * 2 + 1];
        if (!nr.found || nr.bytes.empty()) continue;
        auto db = detail::make_validated_buffer(nr.bytes);
        if (!db) continue;
        const data_object d = deserialize_data_object(db->view());
        const std::string eff_oz = d.owner_zone.empty() ? local_zone : d.owner_zone;
        if (d.owner_name != uname || eff_oz != zname) continue;
        if (er.neighbors.empty()) {
            if (target_resc_id == 0) {
                if (d.size > static_cast<uint64_t>(std::numeric_limits<int64_t>::max()) ||
                    !safe_add_usage(static_cast<int64_t>(d.size))) {
                    return ERROR(SYS_INTERNAL_ERR, "User usage total overflow");
                }
            }
        } else {
            for (uint64_t rsid : er.neighbors) {
                repl_sids.push_back(rsid);
            }
        }
    }

    if (!repl_sids.empty()) {
        std::vector<morphekvg::GraphReadOp> rops;
        rops.reserve(repl_sids.size());
        for (uint64_t rsid : repl_sids) {
            rops.push_back({morphekvg::GraphReadKind::NodePayload, rsid, "", -999999.0, 1});
        }
        auto rres_opt = impl_->rpc_execute_multi_read(impl_->local_cluster(), rops);
        if (!rres_opt) {
            return ERROR(SYS_LIBRARY_ERROR, "Failed to read replicas for usage calculation");
        }
        for (const auto& rr : *rres_opt) {
            if (!rr.found || rr.bytes.empty()) continue;
            auto rb = detail::make_validated_buffer(rr.bytes);
            if (!rb) continue;
            const replica r = deserialize_replica(rb->view());
            if (target_resc_id == 0 || static_cast<int64_t>(r.resource_id) == target_resc_id) {
                if (!safe_add_usage(r.size)) {
                    return ERROR(SYS_INTERNAL_ERR, "User usage total overflow");
                }
            }
        }
    }
    return SUCCESS();
}

irods::error CatalogStore::check_quota(std::string_view user_name,
                                       std::string_view resc_name,
                                       int64_t& out_usage,
                                       int64_t& out_limit) {
    out_usage = 0;
    out_limit = -1;
    const std::string qkey = std::string(user_name) + ":" +
                             (resc_name.empty() ? "total" : std::string(resc_name));
    auto raw = impl_->rpc_get_raw_key(impl_->local_cluster(), "idx:Quota:k:" + qkey);
    if (!raw) {
        return ERROR(CAT_NO_ROWS_FOUND, "Quota not found for " + qkey);
    }
    const snowflake_id_t qsid = detail::parse_sid_value(*raw).value_or(0);
    auto qbuf = impl_->rpc_get_node_payload(impl_->local_cluster(), qsid);
    if (!qbuf) {
        return ERROR(CAT_NO_ROWS_FOUND, "Quota payload missing");
    }
    out_limit = qbuf->view().try_get_i64(0, "l"_hk).value_or(0);
    return calculate_usage(user_name, resc_name, out_usage);
}

irods::error CatalogStore::set_logical_quota(std::string_view coll_name, int64_t limit) {
    const std::string norm = detail::normalize_path(coll_name);
    if (resolve_id_from_index(EntityType::Collection, "path", norm) == 0) {
        return ERROR(CAT_UNKNOWN_COLLECTION, "Collection not found: " + norm);
    }
    morphekvg::MutationBatch batch;
    batch.put_raw("lquota:" + norm, std::to_string(limit));
    if (!impl_->commit_batch(batch)) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to set logical quota");
    }
    return SUCCESS();
}

irods::error CatalogStore::calculate_logical_usage(std::string_view coll_name, int64_t& out_usage) {
    out_usage = 0;
    const std::string norm = detail::normalize_path(coll_name);
    const std::string pfx = (norm == "/") ? "idx:DataObject:pn:/"
                                          : ("idx:DataObject:pn:" + norm + "/");
    auto entries = impl_->rpc_get_prefix_entries(impl_->local_cluster(), pfx);
    if (entries.empty()) return SUCCESS();

    std::vector<morphekvg::GraphReadOp> ops;
    ops.reserve(entries.size());
    for (const auto& [_, v] : entries) {
        if (auto sid = detail::parse_sid_value(v); sid && *sid != 0) {
            ops.push_back({morphekvg::GraphReadKind::NodePayload, *sid, "", -999999.0, 1});
        }
    }
    auto res_opt = impl_->rpc_execute_multi_read(impl_->local_cluster(), ops);
    if (!res_opt) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to read data objects for logical usage calculation");
    }
    for (const auto& r : *res_opt) {
        if (!r.found || r.bytes.empty()) continue;
        auto db = detail::make_validated_buffer(r.bytes);
        if (!db) continue;
        const int64_t sz = db->view().try_get_i64(0, "sz"_hk).value_or(0);
        if (sz > 0) {
            if (sz > std::numeric_limits<int64_t>::max() - out_usage) {
                return ERROR(SYS_INTERNAL_ERR, "Logical usage total overflow");
            }
            out_usage += sz;
        }
    }
    return SUCCESS();
}

irods::error CatalogStore::check_logical_quota(std::string_view coll_name,
                                               int64_t& out_usage,
                                               int64_t& out_limit) {
    out_usage = 0;
    out_limit = -1;
    const std::string norm = detail::normalize_path(coll_name);
    auto raw = impl_->rpc_get_raw_key(impl_->local_cluster(), "lquota:" + norm);
    if (!raw) {
        return ERROR(CAT_NO_ROWS_FOUND, "Logical quota not set for: " + norm);
    }
    out_limit = detail::parse_i64_dec(*raw).value_or(-1);
    return calculate_logical_usage(norm, out_usage);
}

irods::error CatalogStore::register_server_load(std::string_view host, int load) {
    if (host.empty()) {
        return ERROR(CAT_INVALID_ARGUMENT, "Host cannot be empty");
    }
    uint64_t sl_id = 0;
    auto err = get_next_sequence_value("server_load_id", sl_id);
    if (!err.ok()) return err;

    const snowflake_id_t sid =
        detail::make_scoped_sid(impl_->local_cluster(), "ServerLoad", std::to_string(sl_id));
    const std::string hex = format_hex64(sid);

    morphe::Buffer buf;
    buf.init_object();
    buf.set_i64(0, "id"_hk, static_cast<int64_t>(sl_id));
    buf.set_str(0, "h"_hk, host);
    buf.set_i64(0, "cpu"_hk, static_cast<int64_t>(load));
    buf.set_i64(0, "lf"_hk, static_cast<int64_t>(load));
    buf.set_str(0, "ct"_hk, detail::now_epoch_string());

    morphekvg::MutationBatch batch;
    batch.put_node(sid, buf);
    batch.put_raw("idx:ServerLoad:h:" + std::string(host) + ":" + hex, hex);
    batch.put_raw("idx:type:ServerLoad:" + hex, hex);
    if (!impl_->commit_batch(batch)) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to register server load");
    }
    return SUCCESS();
}

irods::error CatalogStore::purge_server_load(std::string_view host) {
    const std::string pfx = host.empty() ? "idx:ServerLoad:h:"
                                         : ("idx:ServerLoad:h:" + std::string(host) + ":");
    auto entries = impl_->rpc_get_prefix_entries(impl_->local_cluster(), pfx);
    if (entries.empty()) return SUCCESS();

    morphekvg::MutationBatch batch;
    for (const auto& [k, v] : entries) {
        batch.del_raw(k);
        if (auto sid = detail::parse_sid_value(v); sid && *sid != 0) {
            batch.del_node(*sid);
            batch.del_raw("idx:type:ServerLoad:" + format_hex64(*sid));
        }
    }
    if (!impl_->commit_batch(batch)) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to purge server load");
    }
    return SUCCESS();
}

irods::error CatalogStore::set_grid_configuration_value(std::string_view key,
                                                        std::string_view value) {
    if (key.empty()) {
        return ERROR(CAT_INVALID_ARGUMENT, "Grid configuration key cannot be empty");
    }
    std::string ns = "default";
    std::string opt(key);
    if (const size_t pos = key.find(':'); pos != std::string_view::npos) {
        ns.assign(key.substr(0, pos));
        opt.assign(key.substr(pos + 1));
    }

    const snowflake_id_t sid = detail::make_scoped_sid(impl_->local_cluster(), "GridConfig", key);
    const std::string hex = format_hex64(sid);
    morphe::Buffer buf;
    buf.init_object();
    buf.set_str(0, "ns"_hk, ns);
    buf.set_str(0, "opt"_hk, opt);
    buf.set_str(0, "val"_hk, value);

    morphekvg::MutationBatch batch;
    batch.put_node(sid, buf);
    batch.put_raw("idx:GridConfig:k:" + std::string(key), hex);
    batch.put_raw("idx:type:GridConfig:" + hex, hex);
    if (!impl_->commit_batch(batch)) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to set grid configuration value");
    }
    return SUCCESS();
}

irods::error CatalogStore::get_grid_configuration_value(std::string_view key,
                                                        std::string& out_value) {
    out_value.clear();
    if (key.empty()) {
        return ERROR(CAT_INVALID_ARGUMENT, "Grid configuration key cannot be empty");
    }
    auto raw = impl_->rpc_get_raw_key(impl_->local_cluster(), "idx:GridConfig:k:" + std::string(key));
    if (!raw) {
        return ERROR(CAT_NO_ROWS_FOUND, "Grid configuration key not found: " + std::string(key));
    }
    const snowflake_id_t sid = detail::parse_sid_value(*raw).value_or(0);
    auto buf_opt = impl_->rpc_get_node_payload(impl_->local_cluster(), sid);
    if (!buf_opt) {
        return ERROR(CAT_NO_ROWS_FOUND, "Grid configuration payload missing");
    }
    if (auto v = buf_opt->view().try_get_str(0, "val"_hk)) {
        out_value.assign(*v);
    }
    return SUCCESS();
}

irods::error CatalogStore::register_rule_execution(const rule_exec& re_in, uint64_t& out_id) {
    rule_exec re = re_in;
    if (re.id == 0) {
        auto err = get_next_sequence_value("rule_exec_id", re.id);
        if (!err.ok()) return err;
    }
    out_id = re.id;

    const snowflake_id_t sid = make_id(EntityType::Rule, re.id);
    const std::string hex = format_hex64(sid);
    const snowflake_id_t zone_sid = get_zone_id();
    const snowflake_id_t user_sid = !re.user_name.empty() ? resolve_user(re.user_name, "") : 0;

    morphekvg::MutationBatch batch;
    batch.put_node(sid, serialize_rule_exec(re));
    batch.put_raw(index_key_id(EntityType::Rule, re.id), hex);
    batch.put_raw(index_key_type_entry(EntityType::Rule, sid), hex);
    if (zone_sid != 0) batch.add_edge(zone_sid, "HAS_RULE", 1.0, sid);
    if (user_sid != 0) batch.add_edge(sid, "OWNED_BY", 1.0, user_sid);
    if (!impl_->commit_batch(batch)) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to register rule execution");
    }
    return SUCCESS();
}

irods::error CatalogStore::get_rule_execution(uint64_t id, rule_exec& out_re) {
    const snowflake_id_t sid = resolve_id_from_index(EntityType::Rule, "id", std::to_string(id));
    if (sid == 0) {
        return ERROR(CAT_NO_ROWS_FOUND, "Rule execution not found: " + std::to_string(id));
    }
    auto buf_opt = impl_->rpc_get_node_payload(impl_->local_cluster(), sid);
    if (!buf_opt) {
        return ERROR(CAT_NO_ROWS_FOUND, "Rule execution payload missing");
    }
    out_re = deserialize_rule_exec(buf_opt->view());
    return SUCCESS();
}

irods::error CatalogStore::lock_rule_execution(uint64_t id,
                                               std::string_view lock_host,
                                               int lock_host_pid) {
    const snowflake_id_t sid = resolve_id_from_index(EntityType::Rule, "id", std::to_string(id));
    if (sid == 0) {
        return ERROR(CAT_NO_ROWS_FOUND, "Rule execution not found");
    }
    auto buf_opt = impl_->rpc_get_node_payload(impl_->local_cluster(), sid);
    if (!buf_opt) {
        return ERROR(CAT_NO_ROWS_FOUND, "Rule execution payload missing");
    }
    morphe::Buffer buf = std::move(*buf_opt);
    const std::string existing_host(buf.view().try_get_str(0, "lh"_hk).value_or(""));
    if (!existing_host.empty()) {
        return ERROR(SYS_FS_LOCK_ERR, "Rule execution is already locked by " + existing_host);
    }
    buf.set_str(0, "lh"_hk, lock_host);
    buf.set_str(0, "lhp"_hk, std::to_string(lock_host_pid));
    buf.set_str(0, "lt"_hk, detail::now_epoch_string());

    morphekvg::MutationBatch batch;
    batch.put_node(sid, buf);
    if (!impl_->commit_batch(batch)) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to lock rule execution");
    }
    return SUCCESS();
}

irods::error CatalogStore::unlock_rule_execution(uint64_t id) {
    const snowflake_id_t sid = resolve_id_from_index(EntityType::Rule, "id", std::to_string(id));
    if (sid == 0) {
        return ERROR(CAT_NO_ROWS_FOUND, "Rule execution not found");
    }
    auto buf_opt = impl_->rpc_get_node_payload(impl_->local_cluster(), sid);
    if (!buf_opt) {
        return ERROR(CAT_NO_ROWS_FOUND, "Rule execution payload missing");
    }
    morphe::Buffer buf = std::move(*buf_opt);
    buf.set_str(0, "lh"_hk, "");
    buf.set_str(0, "lhp"_hk, "");
    buf.set_str(0, "lt"_hk, "");

    morphekvg::MutationBatch batch;
    batch.put_node(sid, buf);
    if (!impl_->commit_batch(batch)) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to unlock rule execution");
    }
    return SUCCESS();
}

irods::error CatalogStore::delete_rule_execution(uint64_t id) {
    const snowflake_id_t sid = resolve_id_from_index(EntityType::Rule, "id", std::to_string(id));
    if (sid == 0) {
        return ERROR(CAT_NO_ROWS_FOUND, "Rule execution not found");
    }
    const auto zones = impl_->rpc_get_in_neighbors(impl_->local_cluster(), sid, "HAS_RULE");
    const auto owners = impl_->rpc_get_neighbors(impl_->local_cluster(), sid, "OWNED_BY");

    morphekvg::MutationBatch batch;
    for (uint64_t zsid : zones) batch.del_edge(zsid, "HAS_RULE", 1.0, sid);
    for (uint64_t usid : owners) batch.del_edge(sid, "OWNED_BY", 1.0, usid);
    batch.del_node(sid);
    batch.del_raw(index_key_id(EntityType::Rule, id));
    batch.del_raw(index_key_type_entry(EntityType::Rule, sid));
    if (!impl_->commit_batch(batch)) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to delete rule execution");
    }
    return SUCCESS();
}

irods::error CatalogStore::register_specific_query(std::string_view alias, std::string_view sql) {
    if (alias.empty() || sql.empty()) {
        return ERROR(CAT_INVALID_ARGUMENT, "Specific query alias and SQL cannot be empty");
    }
    if (resolve_id_from_index(EntityType::SpecificQuery, "n", alias) != 0) {
        return ERROR(CATALOG_ALREADY_HAS_ITEM_BY_THAT_NAME,
                     "Specific query alias already exists: " + std::string(alias));
    }
    const snowflake_id_t sid =
        make_snowflake_id_from_key(impl_->local_cluster(), EntityType::SpecificQuery, alias);
    const std::string hex = format_hex64(sid);

    morphe::Buffer buf;
    buf.init_object();
    buf.set_str(0, "alias"_hk, alias);
    buf.set_str(0, "sql"_hk, sql);
    buf.set_str(0, "ct"_hk, detail::now_epoch_string());

    morphekvg::MutationBatch batch;
    batch.put_node(sid, buf);
    batch.put_raw(index_key_name(EntityType::SpecificQuery, alias), hex);
    batch.put_raw(index_key_type_entry(EntityType::SpecificQuery, sid), hex);
    if (!impl_->commit_batch(batch)) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to register specific query");
    }
    return SUCCESS();
}

irods::error CatalogStore::delete_specific_query(std::string_view alias) {
    const snowflake_id_t sid = resolve_id_from_index(EntityType::SpecificQuery, "n", alias);
    if (sid == 0) {
        return ERROR(CAT_NO_ROWS_FOUND, "Specific query not found: " + std::string(alias));
    }
    morphekvg::MutationBatch batch;
    batch.del_node(sid);
    batch.del_raw(index_key_name(EntityType::SpecificQuery, alias));
    batch.del_raw(index_key_type_entry(EntityType::SpecificQuery, sid));
    if (!impl_->commit_batch(batch)) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to delete specific query");
    }
    return SUCCESS();
}

irods::error CatalogStore::has_specific_query(std::string_view alias_or_sql, bool& out_has) {
    out_has = false;
    if (alias_or_sql.empty()) return SUCCESS();
    if (resolve_id_from_index(EntityType::SpecificQuery, "n", alias_or_sql) != 0) {
        out_has = true;
        return SUCCESS();
    }
    auto entries = impl_->rpc_get_prefix_entries(
        impl_->local_cluster(), index_key_type_prefix(EntityType::SpecificQuery));
    if (entries.empty()) return SUCCESS();

    std::vector<morphekvg::GraphReadOp> ops;
    ops.reserve(entries.size());
    for (const auto& [_, v] : entries) {
        if (auto sid = detail::parse_sid_value(v); sid && *sid != 0) {
            ops.push_back({morphekvg::GraphReadKind::NodePayload, *sid, "", -999999.0, 1});
        }
    }
    auto res_opt = impl_->rpc_execute_multi_read(impl_->local_cluster(), ops);
    if (!res_opt) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to read specific queries via MultiRead");
    }
    for (const auto& r : *res_opt) {
        if (!r.found || r.bytes.empty()) continue;
        auto buf = detail::make_validated_buffer(r.bytes);
        if (!buf) continue;
        if (auto sql = buf->view().try_get_str(0, "sql"_hk); sql && *sql == alias_or_sql) {
            out_has = true;
            return SUCCESS();
        }
    }
    return SUCCESS();
}

} // namespace irods::morphekvg_catalog
