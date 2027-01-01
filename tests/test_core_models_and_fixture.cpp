#include "irods/morphekvg/binary_key.hpp"
#include "irods/morphekvg/catalog_models.hpp"
#include "morphekvg_test_fixture.hpp"

#include <morphekvg/mutation_batch.hpp>

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <limits>
#include <set>
#include <string>
#include <string_view>
#include <utility>

using namespace irods::morphekvg_catalog;
using namespace irods::morphekvg_test;
using namespace morphe::literals;

namespace {

constexpr std::array<EntityType, 13> kAllEntityTypes = {
    EntityType::Zone,
    EntityType::User,
    EntityType::Group,
    EntityType::Resource,
    EntityType::Collection,
    EntityType::DataObject,
    EntityType::Replica,
    EntityType::Metadata,
    EntityType::Access,
    EntityType::Token,
    EntityType::Rule,
    EntityType::SpecificQuery,
    EntityType::Ticket,
};

} // namespace

TEST(CoreBinaryKey, SnowflakeDeterminismAndClusterExtraction) {
    const uint16_t cid1 = calculate_cluster_id("tempZone");
    const uint16_t cid2 = calculate_cluster_id("tempZone");
    EXPECT_EQ(cid1, cid2);

    const snowflake_id_t a = make_snowflake_id(cid1, EntityType::DataObject, 424242ULL);
    const snowflake_id_t b = make_snowflake_id(cid1, EntityType::DataObject, 424242ULL);
    EXPECT_EQ(a, b);
    EXPECT_EQ(extract_cluster_id(a), cid1);
    EXPECT_EQ(extract_local_hash(a), a & morphekvg::FederationID::LOCAL_HASH_MASK);

    // Different cluster IDs preserve identical local hash with different cluster prefix.
    const uint16_t other_cid = static_cast<uint16_t>(cid1 ^ 0x1234u);
    const snowflake_id_t c = make_snowflake_id(other_cid, EntityType::DataObject, 424242ULL);
    EXPECT_EQ(extract_cluster_id(c), other_cid);
    EXPECT_EQ(extract_local_hash(c), extract_local_hash(a));
    EXPECT_NE(a, c);

    // String-keyed Snowflake IDs are deterministic, cluster-tagged, and domain-separated from numeric IDs.
    const snowflake_id_t sk1 = make_snowflake_id_from_key(cid1, EntityType::Access, "u1:obj9");
    const snowflake_id_t sk2 = make_snowflake_id_from_key(cid1, EntityType::Access, "u1:obj9");
    const snowflake_id_t sk3 = make_snowflake_id_from_key(cid1, EntityType::Token, "u1:obj9");
    EXPECT_EQ(sk1, sk2);
    EXPECT_EQ(extract_cluster_id(sk1), cid1);
    EXPECT_NE(sk1, sk3);

    // 8-byte string key equal to packed numeric ID must not collide with numeric make_snowflake_id
    const uint64_t numeric_id = 424242ULL;
    const snowflake_id_t num_sid = make_snowflake_id(cid1, EntityType::DataObject, numeric_id);
    const snowflake_id_t str_sid = make_snowflake_id_from_key(
        cid1, EntityType::DataObject, pack_u64_le(numeric_id));
    EXPECT_NE(num_sid, str_sid);

    // Long string key (> 128-byte stack buffer) exercises heap fallback cleanly and deterministically
    const std::string long_key(256, 'k');
    const snowflake_id_t l1 = make_snowflake_id_from_key(cid1, EntityType::Rule, long_key);
    const snowflake_id_t l2 = make_snowflake_id_from_key(cid1, EntityType::Rule, long_key);
    EXPECT_EQ(l1, l2);
    EXPECT_EQ(extract_cluster_id(l1), cid1);
}

TEST(CoreBinaryKey, DistinctSnowflakeIdsAcrossAllEntityTypesForSameNumericId) {
    constexpr uint16_t cid = 7;
    constexpr uint64_t same_id = 10001ULL;
    std::set<snowflake_id_t> seen;

    for (EntityType type : kAllEntityTypes) {
        const snowflake_id_t sid = make_snowflake_id(cid, type, same_id);
        EXPECT_EQ(extract_cluster_id(sid), cid);
        EXPECT_TRUE(seen.insert(sid).second)
            << "Collision for EntityType " << entity_type_name(type);
    }
    EXPECT_EQ(seen.size(), kAllEntityTypes.size());
}

TEST(CoreBinaryKey, EntityTypeNameAndParseRoundTrip) {
    for (EntityType type : kAllEntityTypes) {
        const std::string_view name = entity_type_name(type);
        ASSERT_FALSE(name.empty());
        ASSERT_NE(name, "Unknown");

        const auto parsed = parse_entity_type(name);
        ASSERT_TRUE(parsed.has_value()) << "Failed to parse " << name;
        EXPECT_EQ(*parsed, type);
    }

    // Case-insensitive parsing
    EXPECT_EQ(parse_entity_type("dataobject"), EntityType::DataObject);
    EXPECT_EQ(parse_entity_type("COLLECTION"), EntityType::Collection);
    EXPECT_EQ(parse_entity_type("SpecificQuery"), EntityType::SpecificQuery);
    EXPECT_EQ(parse_entity_type("specificquery"), EntityType::SpecificQuery);

    // Invalid inputs
    EXPECT_FALSE(parse_entity_type("").has_value());
    EXPECT_FALSE(parse_entity_type("NotAnEntity").has_value());
}

TEST(CoreBinaryKey, PackUnpackU64LeRoundTrip) {
    const std::array<uint64_t, 6> samples = {
        0ULL,
        1ULL,
        0x0102030405060708ULL,
        0xDEADBEEFCAFEBABEULL,
        0xFFFFFFFFFFFFFFFFULL,
        make_snowflake_id(42, EntityType::Collection, 987654321ULL),
    };

    for (uint64_t val : samples) {
        const std::string packed = pack_u64_le(val);
        ASSERT_EQ(packed.size(), 8u);
        // Verify little-endian byte order explicitly on LSB
        EXPECT_EQ(static_cast<uint8_t>(packed[0]), static_cast<uint8_t>(val & 0xFFu));
        EXPECT_EQ(static_cast<uint8_t>(packed[7]), static_cast<uint8_t>((val >> 56) & 0xFFu));

        const auto unpacked = unpack_u64_le(packed);
        ASSERT_TRUE(unpacked.has_value());
        EXPECT_EQ(*unpacked, val);
    }

    EXPECT_FALSE(unpack_u64_le("").has_value());
    EXPECT_FALSE(unpack_u64_le("short").has_value());
    EXPECT_FALSE(unpack_u64_le("123456789").has_value());
}

TEST(CoreBinaryKey, CanonicalIndexKeyHelpers) {
    EXPECT_EQ(index_key_id(EntityType::DataObject, 42), "idx:DataObject:id:42");
    EXPECT_EQ(index_key_id(EntityType::Collection, 100), "idx:Collection:id:100");
    EXPECT_EQ(index_key_name(EntityType::User, "rods"), "idx:User:n:rods");
    EXPECT_EQ(index_key_name(EntityType::Collection, "/tempZone/home"), "idx:Collection:n:/tempZone/home");

    EXPECT_EQ(index_key_type_prefix(EntityType::Resource), "idx:type:Resource:");
    const snowflake_id_t sid = 0x00010000000000abULL;
    EXPECT_EQ(index_key_type_entry(EntityType::Resource, sid),
              "idx:type:Resource:00010000000000ab");

    EXPECT_EQ(index_key_coll_path("/tempZone/home/rods"), "idx:Collection:path:/tempZone/home/rods");
    EXPECT_EQ(index_key_coll_path("/tempZone/home/rods/"), "idx:Collection:path:/tempZone/home/rods");
    EXPECT_EQ(index_key_coll_path("/"), "idx:Collection:path:/");

    EXPECT_EQ(index_key_data_path("/tempZone/home/rods", "file.txt"),
              "idx:DataObject:path:/tempZone/home/rods/file.txt");
    EXPECT_EQ(index_key_data_path("/tempZone/home/rods/", "file.txt"),
              "idx:DataObject:path:/tempZone/home/rods/file.txt");
    EXPECT_EQ(index_key_data_path("/", "root.txt"),
              "idx:DataObject:path:/root.txt");

    EXPECT_EQ(index_key_data_parent_name("/tempZone/home/rods", "file.txt"),
              "idx:DataObject:pn:/tempZone/home/rods/file.txt");

    const std::string av_prefix = index_key_avu_attr_prefix("temperature");
    EXPECT_EQ(av_prefix, std::string("idx:Metadata:av:11:temperature\x1f"));
    const std::string av_key = index_key_avu_av("temperature", "98.6");
    EXPECT_EQ(av_key, std::string("idx:Metadata:av:11:temperature\x1f") + "98.6");
    EXPECT_TRUE(av_key.starts_with(av_prefix));
    EXPECT_FALSE(av_key.starts_with(index_key_avu_attr_prefix("temp")));

    // Separator injection must never cause collisions
    const std::string inj_a = index_key_avu_av("a\x1f" "b", "c");
    const std::string inj_b = index_key_avu_av("a", "b\x1f" "c");
    EXPECT_NE(inj_a, inj_b);
    EXPECT_TRUE(inj_a.starts_with(index_key_avu_attr_prefix("a\x1f" "b")));
    EXPECT_FALSE(inj_a.starts_with(index_key_avu_attr_prefix("a")));
    EXPECT_TRUE(inj_b.starts_with(index_key_avu_attr_prefix("a")));

    EXPECT_EQ(index_key_ticket_str("abc123XYZ"), "idx:Ticket:str:abc123XYZ");

    EXPECT_EQ(avu_property_scope(EntityType::DataObject), "avu:DataObject");
    EXPECT_EQ(avu_property_scope(EntityType::Collection), "avu:Collection");
    EXPECT_EQ(avu_property_scope(EntityType::User), "avu:User");
    EXPECT_EQ(avu_property_scope(EntityType::Resource), "avu:Resource");
}

TEST(CoreCatalogModels, ConfigDefaultsAndLite3ModelRoundTrips) {
    CatalogConfig cfg{};
    ASSERT_EQ(cfg.endpoints.size(), 1u);
    EXPECT_EQ(cfg.endpoints[0], "tcp://127.0.0.1:5555");
    EXPECT_EQ(cfg.local_cluster_id, 1u);
    EXPECT_EQ(cfg.local_zone_name, "tempZone");
    EXPECT_EQ(cfg.admin_user, "rods");
    EXPECT_EQ(cfg.default_resource, "demoResc");
    EXPECT_EQ(cfg.rpc_timeout_ms, 5000);
    EXPECT_TRUE(cfg.federated_zones.empty());

    // 1. data_object round-trip (all fields)
    data_object obj;
    obj.id = 5001;
    obj.coll_id = 1001;
    obj.name = "sample.bin";
    obj.coll_name = "/tempZone/home/rods";
    obj.full_path = "/tempZone/home/rods/sample.bin";
    obj.owner_name = "rods";
    obj.owner_zone = "tempZone";
    obj.type = "generic";
    obj.size = 1048576;
    obj.version = "v2";
    obj.mode = "0644";
    obj.expiry = "1800000000";
    obj.status = "1";
    obj.checksum = "sha2:abc";
    obj.comments = "primary payload";
    obj.create_ts = "1700000000";
    obj.modify_ts = "1700000100";

    const morphe::Buffer obj_buf = serialize_data_object(obj);
    const data_object decoded_obj = deserialize_data_object(obj_buf.view());
    EXPECT_EQ(decoded_obj.id, obj.id);
    EXPECT_EQ(decoded_obj.coll_id, obj.coll_id);
    EXPECT_EQ(decoded_obj.name, obj.name);
    EXPECT_EQ(decoded_obj.coll_name, obj.coll_name);
    EXPECT_EQ(decoded_obj.full_path, obj.full_path);
    EXPECT_EQ(decoded_obj.owner_name, obj.owner_name);
    EXPECT_EQ(decoded_obj.owner_zone, obj.owner_zone);
    EXPECT_EQ(decoded_obj.type, obj.type);
    EXPECT_EQ(decoded_obj.size, obj.size);
    EXPECT_EQ(decoded_obj.version, obj.version);
    EXPECT_EQ(decoded_obj.mode, obj.mode);
    EXPECT_EQ(decoded_obj.expiry, obj.expiry);
    EXPECT_EQ(decoded_obj.status, obj.status);
    EXPECT_EQ(decoded_obj.checksum, obj.checksum);
    EXPECT_EQ(decoded_obj.comments, obj.comments);
    EXPECT_EQ(decoded_obj.create_ts, obj.create_ts);
    EXPECT_EQ(decoded_obj.modify_ts, obj.modify_ts);

    // 2. replica round-trip (all fields)
    replica repl;
    repl.data_id = 5001;
    repl.replica_number = 2;
    repl.resource_id = 3001;
    repl.physical_path = "/var/lib/irods/vault/home/rods/sample.bin";
    repl.resc_hier = "rootResc;demoResc";
    repl.status = "1";
    repl.checksum = "sha2:abc";
    repl.modify_ts = "1700000200";
    repl.access_time = "1700000250";
    repl.size = 1048576;
    repl.comments = "replica 2";

    const morphe::Buffer repl_buf = serialize_replica(repl);
    const replica decoded_repl = deserialize_replica(repl_buf.view());
    EXPECT_EQ(decoded_repl.data_id, repl.data_id);
    EXPECT_EQ(decoded_repl.replica_number, repl.replica_number);
    EXPECT_EQ(decoded_repl.resource_id, repl.resource_id);
    EXPECT_EQ(decoded_repl.physical_path, repl.physical_path);
    EXPECT_EQ(decoded_repl.resc_hier, repl.resc_hier);
    EXPECT_EQ(decoded_repl.status, repl.status);
    EXPECT_EQ(decoded_repl.checksum, repl.checksum);
    EXPECT_EQ(decoded_repl.modify_ts, repl.modify_ts);
    EXPECT_EQ(decoded_repl.access_time, repl.access_time);
    EXPECT_EQ(decoded_repl.size, repl.size);
    EXPECT_EQ(decoded_repl.comments, repl.comments);

    // 3. collection round-trip (all fields)
    collection coll;
    coll.id = 1001;
    coll.parent_id = 1000;
    coll.name = "/tempZone/home/rods";
    coll.parent_name = "/tempZone/home";
    coll.owner_name = "rods";
    coll.owner_zone = "tempZone";
    coll.inheritance = "1";
    coll.type = "tarStructFile";
    coll.info1 = "info_one";
    coll.info2 = "info_two";
    coll.comments = "home coll";
    coll.create_ts = "1700000010";
    coll.modify_ts = "1700000020";

    const morphe::Buffer coll_buf = serialize_collection(coll);
    const collection decoded_coll = deserialize_collection(coll_buf.view());
    EXPECT_EQ(decoded_coll.id, coll.id);
    EXPECT_EQ(decoded_coll.parent_id, coll.parent_id);
    EXPECT_EQ(decoded_coll.name, coll.name);
    EXPECT_EQ(decoded_coll.parent_name, coll.parent_name);
    EXPECT_EQ(decoded_coll.owner_name, coll.owner_name);
    EXPECT_EQ(decoded_coll.owner_zone, coll.owner_zone);
    EXPECT_EQ(decoded_coll.inheritance, coll.inheritance);
    EXPECT_EQ(decoded_coll.type, coll.type);
    EXPECT_EQ(decoded_coll.info1, coll.info1);
    EXPECT_EQ(decoded_coll.info2, coll.info2);
    EXPECT_EQ(decoded_coll.comments, coll.comments);
    EXPECT_EQ(decoded_coll.create_ts, coll.create_ts);
    EXPECT_EQ(decoded_coll.modify_ts, coll.modify_ts);

    // 4. user round-trip (all fields)
    user u;
    u.id = 2001;
    u.name = "alice";
    u.zone = "tempZone";
    u.type = "rodsuser";
    u.dn = "/C=US/O=iRODS/CN=alice";
    u.info = "researcher";
    u.comment = "active";
    u.create_ts = "1700000030";
    u.modify_ts = "1700000040";

    const morphe::Buffer user_buf = serialize_user(u);
    const user decoded_user = deserialize_user(user_buf.view());
    EXPECT_EQ(decoded_user.id, u.id);
    EXPECT_EQ(decoded_user.name, u.name);
    EXPECT_EQ(decoded_user.zone, u.zone);
    EXPECT_EQ(decoded_user.type, u.type);
    EXPECT_EQ(decoded_user.dn, u.dn);
    EXPECT_EQ(decoded_user.info, u.info);
    EXPECT_EQ(decoded_user.comment, u.comment);
    EXPECT_EQ(decoded_user.create_ts, u.create_ts);
    EXPECT_EQ(decoded_user.modify_ts, u.modify_ts);

    // 5. resource round-trip (all fields)
    resource r;
    r.id = 3001;
    r.name = "demoResc";
    r.type = "unixfilesystem";
    r.location = "localhost";
    r.vault_path = "/var/lib/irods/Vault";
    r.context = "host=127.0.0.1";
    r.comments = "default vault";
    r.free_space = "999999999";
    r.status = 1;
    r.create_ts = "1700000050";
    r.modify_ts = "1700000060";

    const morphe::Buffer resc_buf = serialize_resource(r);
    const resource decoded_resc = deserialize_resource(resc_buf.view());
    EXPECT_EQ(decoded_resc.id, r.id);
    EXPECT_EQ(decoded_resc.name, r.name);
    EXPECT_EQ(decoded_resc.type, r.type);
    EXPECT_EQ(decoded_resc.location, r.location);
    EXPECT_EQ(decoded_resc.vault_path, r.vault_path);
    EXPECT_EQ(decoded_resc.context, r.context);
    EXPECT_EQ(decoded_resc.comments, r.comments);
    EXPECT_EQ(decoded_resc.free_space, r.free_space);
    EXPECT_EQ(decoded_resc.status, r.status);
    EXPECT_EQ(decoded_resc.create_ts, r.create_ts);
    EXPECT_EQ(decoded_resc.modify_ts, r.modify_ts);

    // 6. avu round-trip (all fields)
    avu m{77, "sensor_temp", "42.5", "celsius", "1700000000", "1700000001"};
    const morphe::Buffer avu_buf = serialize_avu(m);
    const avu decoded_avu = deserialize_avu(avu_buf.view());
    EXPECT_EQ(decoded_avu.id, m.id);
    EXPECT_EQ(decoded_avu.attribute, m.attribute);
    EXPECT_EQ(decoded_avu.value, m.value);
    EXPECT_EQ(decoded_avu.units, m.units);
    EXPECT_EQ(decoded_avu.create_ts, m.create_ts);
    EXPECT_EQ(decoded_avu.modify_ts, m.modify_ts);

    // 7. zone round-trip (all fields)
    zone z;
    z.id = 4001;
    z.name = "remoteZone";
    z.type = "remote";
    z.connection = "remote.example.org:1247";
    z.comment = "federated partner";
    z.create_ts = "1700000070";
    z.modify_ts = "1700000080";

    const morphe::Buffer zone_buf = serialize_zone(z);
    const zone decoded_zone = deserialize_zone(zone_buf.view());
    EXPECT_EQ(decoded_zone.id, z.id);
    EXPECT_EQ(decoded_zone.name, z.name);
    EXPECT_EQ(decoded_zone.type, z.type);
    EXPECT_EQ(decoded_zone.connection, z.connection);
    EXPECT_EQ(decoded_zone.comment, z.comment);
    EXPECT_EQ(decoded_zone.create_ts, z.create_ts);
    EXPECT_EQ(decoded_zone.modify_ts, z.modify_ts);

    // 8. rule_exec round-trip (all fields)
    rule_exec re;
    re.id = 6001;
    re.name = "my_delayed_rule";
    re.rei_file_path = "/var/lib/irods/rei/6001.rei";
    re.user_name = "rods#tempZone";
    re.address = "localhost";
    re.exec_time = "1700001000";
    re.frequency = "30m";
    re.priority = "7";
    re.last_exec_time = "1700000900";
    re.status = "PENDING";
    re.estimate = "10s";
    re.notification_addr = "ops@example.org";
    re.context = "ctx=1";
    re.lock_host = "icat01";
    re.lock_host_pid = "12345";
    re.lock_time = "1700000950";

    const morphe::Buffer re_buf = serialize_rule_exec(re);
    const rule_exec decoded_re = deserialize_rule_exec(re_buf.view());
    EXPECT_EQ(decoded_re.id, re.id);
    EXPECT_EQ(decoded_re.name, re.name);
    EXPECT_EQ(decoded_re.rei_file_path, re.rei_file_path);
    EXPECT_EQ(decoded_re.user_name, re.user_name);
    EXPECT_EQ(decoded_re.address, re.address);
    EXPECT_EQ(decoded_re.exec_time, re.exec_time);
    EXPECT_EQ(decoded_re.frequency, re.frequency);
    EXPECT_EQ(decoded_re.priority, re.priority);
    EXPECT_EQ(decoded_re.last_exec_time, re.last_exec_time);
    EXPECT_EQ(decoded_re.status, re.status);
    EXPECT_EQ(decoded_re.estimate, re.estimate);
    EXPECT_EQ(decoded_re.notification_addr, re.notification_addr);
    EXPECT_EQ(decoded_re.context, re.context);
    EXPECT_EQ(decoded_re.lock_host, re.lock_host);
    EXPECT_EQ(decoded_re.lock_host_pid, re.lock_host_pid);
    EXPECT_EQ(decoded_re.lock_time, re.lock_time);

    // Short / truncated buffer must fail safely to default-initialized model
    const std::array<uint8_t, 4> tiny_bytes = {1, 2, 3, 4};
    const morphe::BufferView tiny_view(tiny_bytes.data(), tiny_bytes.size());
    EXPECT_EQ(deserialize_data_object(tiny_view).id, 0u);
    EXPECT_EQ(deserialize_replica(tiny_view).data_id, 0u);
    EXPECT_EQ(deserialize_collection(tiny_view).id, 0u);
    EXPECT_EQ(deserialize_user(tiny_view).id, 0u);
    EXPECT_EQ(deserialize_resource(tiny_view).id, 0u);
    EXPECT_EQ(deserialize_avu(tiny_view).id, 0u);
    EXPECT_EQ(deserialize_zone(tiny_view).id, 0u);
    EXPECT_EQ(deserialize_rule_exec(tiny_view).id, 0u);
}

TEST(CoreCatalogModels, ResultSetBindingAndEdgeCases) {
    // 1. Object-wrapped {"rows": [[...], ...]} binding
    morphe::Buffer rs_buf;
    rs_buf.init_object();
    const size_t rows_ofs = rs_buf.set_arr(0, "rows"_hk);
    const size_t r0 = rs_buf.arr_append_arr(rows_ofs);
    rs_buf.arr_append_str(r0, "/tempZone/home/rods");
    rs_buf.arr_append_str(r0, "sample.bin");
    const size_t r1 = rs_buf.arr_append_arr(rows_ofs);
    rs_buf.arr_append_str(r1, "/tempZone/home/rods");
    rs_buf.arr_append_str(r1, "other.bin");

    ResultSet rs;
    rs.bind_buffer(std::move(rs_buf), {"COLL_NAME", "DATA_NAME"});
    EXPECT_FALSE(rs.empty());
    EXPECT_EQ(rs.row_count(), 2u);
    EXPECT_EQ(rs.col_count(), 2u);
    EXPECT_EQ(rs.get_field(0, 0), "/tempZone/home/rods");
    EXPECT_EQ(rs.get_field(0, "DATA_NAME"), "sample.bin");
    EXPECT_EQ(rs.get_field(1, "DATA_NAME"), "other.bin");

    // Out-of-bounds row / col_idx / unknown col_name / col_idx > UINT32_MAX
    EXPECT_EQ(rs.get_field(2, 0), "");
    EXPECT_EQ(rs.get_field(0, 2), "");
    EXPECT_EQ(rs.get_field(0, "NO_SUCH_COL"), "");
    if constexpr (sizeof(size_t) > sizeof(uint32_t)) {
        const size_t huge_col = static_cast<size_t>(std::numeric_limits<uint32_t>::max()) + 1u;
        EXPECT_EQ(rs.get_field(0, huge_col), "");
    }

    // 2. Root-level array [[...], ...] binding without explicit column names
    morphe::Buffer root_arr;
    root_arr.init_array();
    const size_t ra0 = root_arr.arr_append_arr(0);
    root_arr.arr_append_str(ra0, "alpha");
    root_arr.arr_append_str(ra0, "beta");
    const size_t ra1 = root_arr.arr_append_arr(0);
    root_arr.arr_append_str(ra1, "gamma");
    root_arr.arr_append_str(ra1, "delta");

    rs.bind_buffer(std::move(root_arr));
    EXPECT_EQ(rs.row_count(), 2u);
    EXPECT_EQ(rs.col_count(), 2u);
    EXPECT_EQ(rs.get_field(0, 0), "alpha");
    EXPECT_EQ(rs.get_field(0, 1), "beta");
    EXPECT_EQ(rs.get_field(1, 0), "gamma");
    EXPECT_EQ(rs.get_field(1, 1), "delta");
    EXPECT_EQ(rs.get_field(1, 99), "");

    // 3. Owned rows fallback
    rs.clear();
    EXPECT_TRUE(rs.empty());
    rs.columns = {"USER_NAME", "ZONE_NAME"};
    rs.rows = {{"rods", "tempZone"}, {"alice", "tempZone"}};
    EXPECT_EQ(rs.row_count(), 2u);
    EXPECT_EQ(rs.col_count(), 2u);
    EXPECT_EQ(rs.get_field(0, "USER_NAME"), "rods");
    EXPECT_EQ(rs.get_field(1, 1), "tempZone");
    EXPECT_EQ(rs.get_field(5, 0), "");
    EXPECT_EQ(rs.get_field(0, 5), "");
    EXPECT_EQ(rs.get_field(0, "UNKNOWN"), "");

    // 4. Empty buffer rejection
    rs.bind_buffer(morphe::Buffer{}, {"A"});
    EXPECT_TRUE(rs.empty());
    EXPECT_EQ(rs.row_count(), 0u);

    // 5. Corrupt / non-container buffer rejection
    morphe::Buffer base_obj;
    base_obj.init_object();
    std::vector<uint8_t> corrupt_bytes(base_obj.data(), base_obj.data() + base_obj.size());
    morphe::PackedNodeLayout bad_root{};
    std::memcpy(&bad_root, corrupt_bytes.data(), sizeof(bad_root));
    morphe::MutableNodeView(&bad_root).set_gen_type(0, morphe::Type::Invalid);
    std::memcpy(corrupt_bytes.data(), &bad_root, sizeof(bad_root));
    rs.bind_buffer(morphe::Buffer(std::move(corrupt_bytes)), {"A"});
    EXPECT_TRUE(rs.empty());
    EXPECT_EQ(rs.row_count(), 0u);

    // 6. Forged nrows exceeding buffer capacity must fail closed without allocating
    morphe::Buffer base_arr;
    base_arr.init_array();
    std::vector<uint8_t> forged_bytes(base_arr.data(), base_arr.data() + base_arr.size());
    morphe::PackedNodeLayout forged_root{};
    std::memcpy(&forged_root, forged_bytes.data(), sizeof(forged_root));
    morphe::MutableNodeView(&forged_root).set_size(1'000'000u);
    std::memcpy(forged_bytes.data(), &forged_root, sizeof(forged_root));
    rs.bind_buffer(morphe::Buffer(std::move(forged_bytes)), {"A"});
    EXPECT_TRUE(rs.empty());
    EXPECT_EQ(rs.row_count(), 0u);
}

TEST_F(MorphekvgCatalogFixture, RealServerRoundTripHealthNodeAtomicIncrAndBatch) {
    // 1. Health check
    EXPECT_TRUE(client().health(cluster_id()));

    // 2. put_node + get_node_payload using morphe::Buffer
    const snowflake_id_t obj_sid = make_snowflake_id(
        static_cast<uint16_t>(cluster_id()), EntityType::DataObject, 10001);

    data_object obj;
    obj.id = 10001;
    obj.coll_id = 2001;
    obj.name = "hello.txt";
    obj.coll_name = "/tempZone/home/rods";
    obj.full_path = "/tempZone/home/rods/hello.txt";
    obj.owner_name = "rods";
    obj.owner_zone = "tempZone";
    obj.size = 4096;

    const morphe::Buffer payload = serialize_data_object(obj);
    ASSERT_TRUE(client().put_node(
        cluster_id(),
        obj_sid,
        std::string_view(reinterpret_cast<const char*>(payload.data()), payload.size())));

    const auto fetched = client().get_node_payload(cluster_id(), obj_sid);
    ASSERT_TRUE(fetched.has_value());
    const data_object roundtripped = deserialize_data_object(fetched->view());
    EXPECT_EQ(roundtripped.id, obj.id);
    EXPECT_EQ(roundtripped.name, obj.name);
    EXPECT_EQ(roundtripped.coll_name, obj.coll_name);
    EXPECT_EQ(roundtripped.size, obj.size);

    // 3. Monotonic atomic_incr sequence
    const int64_t seq1 = client().atomic_incr(cluster_id(), "seq:object_id", 1);
    const int64_t seq2 = client().atomic_incr(cluster_id(), "seq:object_id", 1);
    const int64_t seq3 = client().atomic_incr(cluster_id(), "seq:object_id", 5);
    EXPECT_EQ(seq1, 1);
    EXPECT_EQ(seq2, 2);
    EXPECT_EQ(seq3, 7);

    // 4. execute_batch with node, edge, and canonical secondary index keys
    const snowflake_id_t coll_sid = make_snowflake_id(
        static_cast<uint16_t>(cluster_id()), EntityType::Collection, 2001);
    collection coll;
    coll.id = 2001;
    coll.name = "/tempZone/home/rods";
    coll.parent_name = "/tempZone/home";
    coll.owner_name = "rods";
    coll.owner_zone = "tempZone";
    const morphe::Buffer coll_payload = serialize_collection(coll);

    morphekvg::MutationBatch batch;
    batch.put_node(coll_sid, coll_payload);
    batch.add_edge(obj_sid, "IN_COLLECTION", 1.0, coll_sid);
    batch.put_raw(index_key_data_path(obj.coll_name, obj.name), pack_u64_le(obj_sid));
    batch.put_raw(index_key_coll_path(coll.name), pack_u64_le(coll_sid));
    batch.put_raw(index_key_type_entry(EntityType::DataObject, obj_sid), pack_u64_le(obj_sid));

    ASSERT_TRUE(client().execute_batch(cluster_id(), batch));

    // Verify batch artifacts via RemoteClient
    const auto raw_obj_sid = client().get_raw_key(
        cluster_id(), index_key_data_path("/tempZone/home/rods", "hello.txt"));
    ASSERT_TRUE(raw_obj_sid.has_value());
    EXPECT_EQ(unpack_u64_le(*raw_obj_sid), obj_sid);

    const auto neighbors = client().get_neighbors(cluster_id(), obj_sid, "IN_COLLECTION");
    ASSERT_EQ(neighbors.size(), 1u);
    EXPECT_EQ(neighbors[0], coll_sid);

    const auto type_entries = client().get_prefix_entries(
        cluster_id(), index_key_type_prefix(EntityType::DataObject));
    ASSERT_EQ(type_entries.size(), 1u);
    EXPECT_EQ(unpack_u64_le(type_entries[0].second), obj_sid);
}

TEST(MorphekvgServerProcessLifecycle, CleanStartAndTempDirCleanupOnStop) {
    std::string captured_dir;
    {
        MorphekvgServerProcess proc;
        proc.start(9);
        EXPECT_TRUE(proc.is_running());
        EXPECT_GT(proc.port(), 0u);
        captured_dir = proc.db_dir();
        EXPECT_TRUE(std::filesystem::exists(captured_dir));

        morphekvg::RemoteClient cli;
        cli.add_peer(9, proc.endpoint());
        cli.set_timeout_ms(2000);
        EXPECT_TRUE(cli.health(9));

        // Explicit stop resets state and is idempotent on double-stop()
        proc.stop();
        EXPECT_FALSE(proc.is_running());
        EXPECT_EQ(proc.port(), 0u);
        EXPECT_TRUE(proc.endpoint().empty());
        EXPECT_TRUE(proc.db_dir().empty());
        EXPECT_FALSE(std::filesystem::exists(captured_dir));

        proc.stop();
        EXPECT_FALSE(proc.is_running());
        EXPECT_EQ(proc.port(), 0u);
        EXPECT_TRUE(proc.endpoint().empty());
    }
    EXPECT_FALSE(std::filesystem::exists(captured_dir));
}

TEST(MorphekvgServerProcessLifecycle, MoveConstructionAndMoveAssignment) {
    std::string dir_a;
    std::string dir_b;
    {
        MorphekvgServerProcess proc_a;
        proc_a.start(11);
        const pid_t pid_a = proc_a.pid();
        const uint16_t port_a = proc_a.port();
        const std::string ep_a = proc_a.endpoint();
        dir_a = proc_a.db_dir();
        ASSERT_TRUE(proc_a.is_running());

        // Move construct
        MorphekvgServerProcess moved(std::move(proc_a));
        EXPECT_FALSE(proc_a.is_running());
        EXPECT_EQ(proc_a.port(), 0u);
        EXPECT_TRUE(proc_a.endpoint().empty());
        EXPECT_TRUE(proc_a.db_dir().empty());

        EXPECT_TRUE(moved.is_running());
        EXPECT_EQ(moved.pid(), pid_a);
        EXPECT_EQ(moved.port(), port_a);
        EXPECT_EQ(moved.endpoint(), ep_a);
        EXPECT_EQ(moved.db_dir(), dir_a);

        // Move assign onto another running process: target's old server must stop & clean up
        MorphekvgServerProcess proc_b;
        proc_b.start(12);
        dir_b = proc_b.db_dir();
        ASSERT_TRUE(std::filesystem::exists(dir_b));

        proc_b = std::move(moved);
        EXPECT_FALSE(moved.is_running());
        EXPECT_EQ(moved.port(), 0u);
        EXPECT_TRUE(moved.endpoint().empty());
        EXPECT_FALSE(std::filesystem::exists(dir_b));

        EXPECT_TRUE(proc_b.is_running());
        EXPECT_EQ(proc_b.pid(), pid_a);
        EXPECT_EQ(proc_b.port(), port_a);

        morphekvg::RemoteClient cli;
        cli.add_peer(11, proc_b.endpoint());
        cli.set_timeout_ms(2000);
        EXPECT_TRUE(cli.health(11));
    }
    EXPECT_FALSE(std::filesystem::exists(dir_a));
    EXPECT_FALSE(std::filesystem::exists(dir_b));
}
