#include "irods/morphekvg/binary_key.hpp"
#include "irods/morphekvg/catalog_models.hpp"
#include "morphekvg_test_fixture.hpp"

#include <morphekvg/mutation_batch.hpp>

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <filesystem>
#include <set>
#include <string>
#include <string_view>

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

    // String-keyed Snowflake IDs are deterministic and cluster-tagged.
    const snowflake_id_t sk1 = make_snowflake_id_from_key(cid1, EntityType::Access, "u1:obj9");
    const snowflake_id_t sk2 = make_snowflake_id_from_key(cid1, EntityType::Access, "u1:obj9");
    const snowflake_id_t sk3 = make_snowflake_id_from_key(cid1, EntityType::Token, "u1:obj9");
    EXPECT_EQ(sk1, sk2);
    EXPECT_EQ(extract_cluster_id(sk1), cid1);
    EXPECT_NE(sk1, sk3);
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

    const std::string av_key = index_key_avu_av("temperature", "98.6");
    EXPECT_EQ(av_key, std::string("idx:Metadata:av:temperature\x1f") + "98.6");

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

    // DataObject round-trip via morphe::Buffer / morphe::BufferView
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
    obj.status = "1";
    obj.checksum = "sha2:abc";

    const morphe::Buffer obj_buf = serialize_data_object(obj);
    const data_object decoded_obj = deserialize_data_object(obj_buf.view());
    EXPECT_EQ(decoded_obj.id, obj.id);
    EXPECT_EQ(decoded_obj.coll_id, obj.coll_id);
    EXPECT_EQ(decoded_obj.name, obj.name);
    EXPECT_EQ(decoded_obj.coll_name, obj.coll_name);
    EXPECT_EQ(decoded_obj.full_path, obj.full_path);
    EXPECT_EQ(decoded_obj.size, obj.size);
    EXPECT_EQ(decoded_obj.checksum, obj.checksum);

    // AVU round-trip
    avu m{77, "sensor_temp", "42.5", "celsius", "1700000000", "1700000001"};
    const morphe::Buffer avu_buf = serialize_avu(m);
    const avu decoded_avu = deserialize_avu(avu_buf.view());
    EXPECT_EQ(decoded_avu.id, m.id);
    EXPECT_EQ(decoded_avu.attribute, m.attribute);
    EXPECT_EQ(decoded_avu.value, m.value);
    EXPECT_EQ(decoded_avu.units, m.units);

    // ResultSet flat-row morphe::Buffer binding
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
    EXPECT_EQ(rs.row_count(), 2u);
    EXPECT_EQ(rs.col_count(), 2u);
    EXPECT_EQ(rs.get_field(0, 0), "/tempZone/home/rods");
    EXPECT_EQ(rs.get_field(0, "DATA_NAME"), "sample.bin");
    EXPECT_EQ(rs.get_field(1, "DATA_NAME"), "other.bin");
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
    }
    EXPECT_FALSE(std::filesystem::exists(captured_dir));
}
