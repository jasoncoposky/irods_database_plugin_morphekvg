#include "catalog_internal.hpp"

#include <atomic>
#include <list>
#include <stdexcept>

namespace irods::morphekvg_catalog {

namespace {

std::atomic<uint64_t> g_write_generation{1};
std::atomic<uint64_t> g_store_instance_seq{1};

struct PathCacheKey {
    uint64_t instance_id = 0;
    uint16_t cluster_id = 0;
    std::string path;

    bool operator==(const PathCacheKey& o) const noexcept {
        return instance_id == o.instance_id && cluster_id == o.cluster_id && path == o.path;
    }
};

struct PathCacheKeyHash {
    size_t operator()(const PathCacheKey& k) const noexcept {
        const size_t h1 = std::hash<uint64_t>{}(k.instance_id ^ (uint64_t(k.cluster_id) << 48));
        const size_t h2 = std::hash<std::string>{}(k.path);
        return h1 ^ (h2 + 0x9e3779b97f4a7c15ULL + (h1 << 6) + (h1 >> 2));
    }
};

struct QueryCacheKey {
    uint64_t instance_id = 0;
    uint16_t cluster_id = 0;
    std::string key;

    bool operator==(const QueryCacheKey& o) const noexcept {
        return instance_id == o.instance_id && cluster_id == o.cluster_id && key == o.key;
    }
};

struct QueryCacheKeyHash {
    size_t operator()(const QueryCacheKey& k) const noexcept {
        const size_t h1 = std::hash<uint64_t>{}(k.instance_id ^ (uint64_t(k.cluster_id) << 48));
        const size_t h2 = std::hash<std::string>{}(k.key);
        return h1 ^ (h2 + 0x9e3779b97f4a7c15ULL + (h1 << 6) + (h1 >> 2));
    }
};

struct ThreadLocalCaches {
    static constexpr size_t kMaxPathEntries = 256;
    static constexpr size_t kMaxQueryEntries = 64;

    uint64_t generation = 0;
    std::unordered_map<PathCacheKey, detail::PathCacheEntry, PathCacheKeyHash> path_cache;
    std::unordered_map<QueryCacheKey, morphe::Buffer, QueryCacheKeyHash> query_cache;

    void sync_generation(uint64_t gen) {
        if (generation != gen) {
            path_cache.clear();
            query_cache.clear();
            generation = gen;
        }
    }

    void clear() {
        path_cache.clear();
        query_cache.clear();
        generation = 0;
    }
};

thread_local ThreadLocalCaches tl_caches;

} // namespace

namespace detail {

std::optional<PathCacheEntry> tl_path_cache_get(uint64_t instance_id,
                                                uint16_t cluster_id,
                                                uint64_t gen,
                                                std::string_view path) {
    tl_caches.sync_generation(gen);
    PathCacheKey key{instance_id, cluster_id, std::string(path)};
    if (auto it = tl_caches.path_cache.find(key); it != tl_caches.path_cache.end()) {
        return it->second;
    }
    return std::nullopt;
}

void tl_path_cache_put(uint64_t instance_id,
                       uint16_t cluster_id,
                       uint64_t gen,
                       std::string_view path,
                       PathCacheEntry entry) {
    tl_caches.sync_generation(gen);
    if (tl_caches.path_cache.size() >= ThreadLocalCaches::kMaxPathEntries) {
        tl_caches.path_cache.clear();
    }
    tl_caches.path_cache[PathCacheKey{instance_id, cluster_id, std::string(path)}] = entry;
}

std::optional<morphe::Buffer> tl_query_cache_get(uint64_t instance_id,
                                                 uint16_t cluster_id,
                                                 uint64_t gen,
                                                 std::string_view key) {
    tl_caches.sync_generation(gen);
    QueryCacheKey qk{instance_id, cluster_id, std::string(key)};
    if (auto it = tl_caches.query_cache.find(qk); it != tl_caches.query_cache.end()) {
        const auto& cached = it->second;
        if (cached.size() == 0) {
            return morphe::Buffer{};
        }
        return morphe::Buffer(cached.data(), cached.size());
    }
    return std::nullopt;
}

void tl_query_cache_put(uint64_t instance_id,
                        uint16_t cluster_id,
                        uint64_t gen,
                        std::string_view key,
                        const morphe::Buffer& value) {
    tl_caches.sync_generation(gen);
    if (tl_caches.query_cache.size() >= ThreadLocalCaches::kMaxQueryEntries) {
        tl_caches.query_cache.clear();
    }
    morphe::Buffer copy;
    if (value.size() > 0) {
        copy = morphe::Buffer(value.data(), value.size());
    }
    tl_caches.query_cache[QueryCacheKey{instance_id, cluster_id, std::string(key)}] = std::move(copy);
}

void tl_caches_clear() {
    tl_caches.clear();
}

} // namespace detail

// ============================================================================
// CatalogImpl & CatalogStore Lifecycle
// ============================================================================

CatalogImpl::CatalogImpl(CatalogConfig config)
    : cfg(std::move(config))
    , instance_id(g_store_instance_seq.fetch_add(1, std::memory_order_relaxed))
    , client(std::make_unique<morphekvg::RemoteClient>()) {
    if (cfg.local_zone_name.empty()) {
        cfg.local_zone_name = "tempZone";
    }
    if (cfg.admin_user.empty()) {
        cfg.admin_user = "rods";
    }
    if (cfg.rpc_timeout_ms <= 0) {
        cfg.rpc_timeout_ms = 5000;
    }
    client->set_timeout_ms(cfg.rpc_timeout_ms);
    if (!cfg.endpoints.empty() && !cfg.endpoints.front().empty()) {
        client->add_peer(cfg.local_cluster_id, cfg.endpoints.front());
    }
    for (const auto& fz : cfg.federated_zones) {
        if (!fz.endpoint.empty()) {
            client->add_peer(fz.cluster_id, fz.endpoint);
        }
    }
}

CatalogImpl::~CatalogImpl() = default;

CatalogStore::CatalogStore(CatalogConfig cfg)
    : impl_(std::make_unique<CatalogImpl>(std::move(cfg))) {}

CatalogStore::~CatalogStore() = default;

irods::error CatalogStore::connect() {
    if (!impl_ || !impl_->client) {
        return ERROR(SYS_INTERNAL_NULL_INPUT_ERR, "CatalogStore client not initialized");
    }
    if (impl_->cfg.endpoints.empty() || impl_->cfg.endpoints.front().empty()) {
        return ERROR(CAT_INVALID_ARGUMENT, "CatalogStore requires at least one endpoint");
    }
    impl_->client->add_peer(impl_->cfg.local_cluster_id, impl_->cfg.endpoints.front());
    impl_->client->set_timeout_ms(impl_->cfg.rpc_timeout_ms);
    for (const auto& fz : impl_->cfg.federated_zones) {
        if (!fz.endpoint.empty()) {
            impl_->client->add_peer(fz.cluster_id, fz.endpoint);
        }
    }
    if (!impl_->rpc_health(impl_->cfg.local_cluster_id)) {
        impl_->connected.store(false, std::memory_order_release);
        return ERROR(SYS_SOCK_CONNECT_ERR,
                     "Failed to connect to MorpheKVG endpoint: " + impl_->cfg.endpoints.front());
    }
    impl_->connected.store(true, std::memory_order_release);
    return SUCCESS();
}

void CatalogStore::disconnect() {
    if (impl_) {
        impl_->connected.store(false, std::memory_order_release);
    }
    bump_write_generation();
    reset_caches();
}

bool CatalogStore::is_connected() const noexcept {
    return impl_ && impl_->connected.load(std::memory_order_acquire);
}

void CatalogStore::reset_after_fork() {
    if (impl_ && impl_->client) {
        impl_->client->reset_after_fork();
    }
    reset_caches();
}

uint64_t CatalogStore::get_write_generation() noexcept {
    return g_write_generation.load(std::memory_order_acquire);
}

void CatalogStore::bump_write_generation() noexcept {
    g_write_generation.fetch_add(1, std::memory_order_acq_rel);
}

void CatalogStore::reset_caches() {
    bump_write_generation();
    detail::tl_caches_clear();
}

uint64_t CatalogStore::rpc_count() const noexcept {
    return impl_ ? impl_->rpc_count.load(std::memory_order_relaxed) : 0;
}

void CatalogStore::reset_rpc_count() noexcept {
    if (impl_) {
        impl_->rpc_count.store(0, std::memory_order_relaxed);
    }
}

std::string CatalogStore::get_local_zone_name() const {
    return impl_->local_zone();
}

uint16_t CatalogStore::get_cluster_id() const noexcept {
    return impl_->cfg.local_cluster_id;
}

morphekvg::RemoteClient* CatalogStore::get_client() const noexcept {
    return impl_ ? impl_->client.get() : nullptr;
}

snowflake_id_t CatalogStore::make_id(EntityType type, uint64_t irods_id) const noexcept {
    return make_snowflake_id(impl_->cfg.local_cluster_id, type, irods_id);
}

// ============================================================================
// Sequences & Catalog Bootstrap
// ============================================================================

irods::error CatalogStore::get_next_sequence_value(std::string_view seq_name, uint64_t& out_val) {
    if (seq_name.empty()) {
        return ERROR(CAT_INVALID_ARGUMENT, "Sequence name cannot be empty");
    }
    try {
        std::string key;
        key.reserve(4 + seq_name.size());
        key.append("seq:");
        key.append(seq_name);
        const int64_t v = impl_->rpc_atomic_incr(impl_->local_cluster(), key, 1);
        if (v <= 0) {
            return ERROR(SYS_LIBRARY_ERROR, "Non-positive sequence value returned");
        }
        out_val = static_cast<uint64_t>(v);
        impl_->trace_atomic_incr_seq(v);
        return SUCCESS();
    } catch (const std::exception& e) {
        return ERROR(SYS_LIBRARY_ERROR, e.what());
    }
}

irods::error CatalogStore::get_catalog_version(int& out_version) {
    auto raw = impl_->rpc_get_raw_key(impl_->local_cluster(), "sys:catalog_version");
    if (!raw) {
        out_version = detail::kCatalogSchemaVersion;
        return SUCCESS();
    }
    if (auto parsed = detail::parse_i64_dec(*raw)) {
        out_version = static_cast<int>(*parsed);
        return SUCCESS();
    }
    out_version = detail::kCatalogSchemaVersion;
    return SUCCESS();
}

irods::error CatalogStore::initialize_catalog() {
    const std::string zname = impl_->local_zone();
    const std::string& admin = impl_->cfg.admin_user;
    const std::string ts = detail::now_epoch_string();

    // 1. Ensure schema version marker exists
    {
        morphekvg::MutationBatch batch;
        batch.put_raw("sys:catalog_version", std::to_string(detail::kCatalogSchemaVersion));
        if (!impl_->commit_batch(batch)) {
            return ERROR(SYS_LIBRARY_ERROR, "Failed to write catalog version");
        }
    }

    // 2. Local zone (idempotent)
    if (resolve_id_from_index(EntityType::Zone, "n", zname) == 0) {
        zone z;
        z.name = zname;
        z.type = "local";
        z.create_ts = ts;
        z.modify_ts = ts;
        auto err = register_zone(z);
        if (!err.ok() && err.code() != CATALOG_ALREADY_HAS_ITEM_BY_THAT_NAME) {
            return err;
        }
    }

    // 3. Admin user (`rods`, rodsadmin) — idempotent
    if (resolve_user(admin, zname) == 0) {
        user u;
        u.name = admin;
        u.zone = zname;
        u.type = "rodsadmin";
        u.create_ts = ts;
        u.modify_ts = ts;
        user_id_t uid = 0;
        auto err = register_user(u, uid);
        if (!err.ok() && err.code() != CATALOG_ALREADY_HAS_ITEM_BY_THAT_NAME) {
            return err;
        }
    }

    // 4. `public` group (rodsgroup) — idempotent
    if (resolve_user("public", zname) == 0) {
        user g;
        g.name = "public";
        g.zone = zname;
        g.type = "rodsgroup";
        g.create_ts = ts;
        g.modify_ts = ts;
        user_id_t gid = 0;
        auto err = register_user(g, gid);
        if (!err.ok() && err.code() != CATALOG_ALREADY_HAS_ITEM_BY_THAT_NAME) {
            return err;
        }
    }
    (void)add_user_to_group(admin, zname, "public");

    // 5. Bootstrap root collection hierarchy: /, /<zone>, /<zone>/home, /<zone>/home/<admin>, /<zone>/home/public
    const std::vector<std::pair<std::string, std::string>> bootstrap_colls = {
        {"/", admin},
        {"/" + zname, admin},
        {"/" + zname + "/home", admin},
        {"/" + zname + "/home/" + admin, admin},
        {"/" + zname + "/home/public", admin},
    };
    for (const auto& [cpath, owner] : bootstrap_colls) {
        if (resolve_id_from_index(EntityType::Collection, "path", cpath) == 0) {
            collection c;
            c.name = cpath;
            c.parent_name = detail::split_parent_and_leaf(cpath).first;
            c.owner_name = owner;
            c.owner_zone = zname;
            c.inheritance = "0";
            c.create_ts = ts;
            c.modify_ts = ts;
            coll_id_t cid = 0;
            auto err = register_collection(c, cid);
            if (!err.ok() && err.code() != CATALOG_ALREADY_HAS_ITEM_BY_THAT_NAME) {
                return err;
            }
        }
    }

    // 6. Optional default resource
    if (!impl_->cfg.default_resource.empty()) {
        snowflake_id_t existing_resc = 0;
        if (!resolve_resource_name(impl_->cfg.default_resource, existing_resc).ok()) {
            resource r;
            r.name = impl_->cfg.default_resource;
            r.type = "unixfilesystem";
            r.location = "localhost";
            r.vault_path = impl_->cfg.default_resource_vault;
            r.create_ts = ts;
            r.modify_ts = ts;
            resc_id_t rid = 0;
            auto err = register_resource(r, rid);
            if (!err.ok() && err.code() != CATALOG_ALREADY_HAS_ITEM_BY_THAT_NAME) {
                return err;
            }
        }
    }

    return SUCCESS();
}

// ============================================================================
// Index & Path Resolution
// ============================================================================

snowflake_id_t CatalogStore::resolve_id_from_index(EntityType type,
                                                   std::string_view attr,
                                                   std::string_view value) {
    if (attr.empty() || value.empty()) {
        return 0;
    }
    std::string key;
    if (attr == "id") {
        if (const auto id = detail::parse_u64_dec(value)) {
            key = index_key_id(type, *id);
        } else {
            return 0;
        }
    } else if (attr == "n" || attr == "name") {
        key = index_key_name(type, value);
    } else if (type == EntityType::Collection && attr == "path") {
        key = index_key_coll_path(value);
    } else if (type == EntityType::Ticket && attr == "str") {
        key = index_key_ticket_str(value);
    } else {
        const std::string_view tname = entity_type_name(type);
        key.reserve(4 + tname.size() + 1 + attr.size() + 1 + value.size());
        key.append("idx:");
        key.append(tname);
        key.push_back(':');
        key.append(attr);
        key.push_back(':');
        key.append(value);
    }

    auto raw = impl_->rpc_get_raw_key(impl_->local_cluster(), key);
    if (!raw) {
        return 0;
    }
    return detail::parse_sid_value(*raw).value_or(0);
}

irods::error CatalogStore::resolve_path(std::string_view path,
                                        snowflake_id_t& out_sid,
                                        EntityType& out_type) {
    out_sid = 0;
    if (path.empty()) {
        return ERROR(CAT_INVALID_ARGUMENT, "Path cannot be empty");
    }
    const std::string norm = detail::normalize_path(path);
    const bool use_cache = impl_->cfg.enable_local_cache;
    const uint64_t gen = use_cache ? get_write_generation() : 0;
    if (use_cache) {
        if (auto cached = detail::tl_path_cache_get(impl_->instance_id, impl_->local_cluster(), gen, norm)) {
            out_sid = cached->sid;
            out_type = cached->type;
            return SUCCESS();
        }
    }

    // Batch lookup both Collection path and DataObject path in 1 MultiRead RPC!
    std::vector<morphekvg::GraphReadOp> ops;
    ops.reserve(2);
    {
        morphekvg::GraphReadOp op;
        op.kind = morphekvg::GraphReadKind::RawKey;
        op.key_or_label = index_key_coll_path(norm);
        ops.push_back(std::move(op));
    }
    const auto [parent_p, leaf_n] = detail::split_parent_and_leaf(norm);
    const bool check_data = (norm != "/" && !parent_p.empty() && !leaf_n.empty());
    if (check_data) {
        morphekvg::GraphReadOp op;
        op.kind = morphekvg::GraphReadKind::RawKey;
        op.key_or_label = index_key_data_path(parent_p, leaf_n);
        ops.push_back(std::move(op));
    }

    auto res_opt = impl_->rpc_execute_multi_read(impl_->local_cluster(), ops);
    if (!res_opt) {
        return ERROR(SYS_LIBRARY_ERROR, "Failed to resolve path via MultiRead: " + norm);
    }
    const auto& res = *res_opt;
    if (!res.empty() && res[0].found) {
        if (auto sid = detail::parse_sid_value(res[0].bytes); sid && *sid != 0) {
            out_sid = *sid;
            out_type = EntityType::Collection;
            if (use_cache) {
                detail::tl_path_cache_put(impl_->instance_id, impl_->local_cluster(), gen, norm,
                                          detail::PathCacheEntry{out_sid, out_type});
            }
            return SUCCESS();
        }
    }
    if (check_data && res.size() >= 2 && res[1].found) {
        if (auto sid = detail::parse_sid_value(res[1].bytes); sid && *sid != 0) {
            out_sid = *sid;
            out_type = EntityType::DataObject;
            if (use_cache) {
                detail::tl_path_cache_put(impl_->instance_id, impl_->local_cluster(), gen, norm,
                                          detail::PathCacheEntry{out_sid, out_type});
            }
            return SUCCESS();
        }
    }
    return ERROR(CAT_NO_ROWS_FOUND, "Path not found in catalog: " + norm);
}

snowflake_id_t CatalogStore::resolve_target_entity_sid(std::string_view type,
                                                       std::string_view target_id_or_name) {
    if (target_id_or_name.empty()) {
        return 0;
    }
    const auto et = detail::parse_avu_entity_type(type);
    if (!et.has_value()) {
        return 0;
    }

    // Numeric iRODS ID?
    if (const auto id = detail::parse_u64_dec(target_id_or_name)) {
        if (const snowflake_id_t sid = resolve_id_from_index(*et, "id", target_id_or_name); sid != 0) {
            return sid;
        }
        // Fallback: check deterministic snowflake ID directly in case node exists
        const snowflake_id_t candidate = make_id(*et, *id);
        if (impl_->rpc_get_node_payload_raw(impl_->local_cluster(), candidate).has_value()) {
            return candidate;
        }
        return 0;
    }

    switch (*et) {
        case EntityType::DataObject: {
            const std::string norm = detail::normalize_path(target_id_or_name);
            const auto [parent_p, leaf_n] = detail::split_parent_and_leaf(norm);
            if (parent_p.empty() || leaf_n.empty()) return 0;
            auto raw = impl_->rpc_get_raw_key(impl_->local_cluster(),
                                              index_key_data_path(parent_p, leaf_n));
            return raw ? detail::parse_sid_value(*raw).value_or(0) : 0;
        }
        case EntityType::Collection:
            return resolve_id_from_index(EntityType::Collection, "path",
                                         detail::normalize_path(target_id_or_name));
        case EntityType::User:
        case EntityType::Group: {
            const size_t hash_pos = target_id_or_name.find('#');
            if (hash_pos != std::string_view::npos) {
                return resolve_user(target_id_or_name.substr(0, hash_pos),
                                    target_id_or_name.substr(hash_pos + 1));
            }
            return resolve_user(target_id_or_name, "");
        }
        case EntityType::Resource: {
            snowflake_id_t sid = 0;
            return resolve_resource_name(target_id_or_name, sid).ok() ? sid : 0;
        }
        case EntityType::Zone:
            return resolve_id_from_index(EntityType::Zone, "n", target_id_or_name);
        default:
            return resolve_id_from_index(*et, "n", target_id_or_name);
    }
}

snowflake_id_t CatalogStore::get_zone_id(std::string_view zname) {
    const std::string local_z = impl_->local_zone();
    const std::string_view eff = zname.empty() ? std::string_view(local_z) : zname;
    return resolve_id_from_index(EntityType::Zone, "n", eff);
}

} // namespace irods::morphekvg_catalog
