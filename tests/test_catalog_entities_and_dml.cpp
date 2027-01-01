#include "irods/morphekvg/catalog_store.hpp"
#include "morphekvg_test_fixture.hpp"

#include "irods/atomic_apply_database_operations.hpp"
#include "irods/genquery2_builder.hpp"
#include "irods/genquery2_dendron_dialect.hpp"
#include "irods/rodsErrorTable.h"
#include "irods/rodsUser.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <string>
#include <vector>

namespace {

using namespace irods::morphekvg_catalog;
using namespace morphe::literals;
namespace gq2 = irods::experimental::genquery2;
namespace b = irods::experimental::genquery2::builder;
namespace dml = irods::experimental::dml;

class CatalogEntitiesTest : public irods::morphekvg_test::MorphekvgCatalogFixture {
protected:
    void SetUp() override {
        MorphekvgCatalogFixture::SetUp();
        CatalogConfig cfg;
        cfg.endpoints = {server().endpoint()};
        cfg.local_cluster_id = static_cast<uint16_t>(cluster_id());
        cfg.local_zone_name = "tempZone";
        cfg.admin_user = "rods";
        cfg.default_resource = "demoResc";
        cfg.default_resource_vault = "/var/lib/irods/Vault";

        store_ = std::make_unique<CatalogStore>(std::move(cfg));
        ASSERT_TRUE(store_->connect().ok());
        ASSERT_TRUE(store_->initialize_catalog().ok());
        ASSERT_TRUE(store_->is_connected());
    }

    void TearDown() override {
        store_.reset();
        MorphekvgCatalogFixture::TearDown();
    }

    std::unique_ptr<CatalogStore> store_;
};

TEST_F(CatalogEntitiesTest, BootstrapIsIdempotentAndSequencesAreMonotonic) {
    int version = 0;
    ASSERT_TRUE(store_->get_catalog_version(version).ok());
    EXPECT_EQ(version, 12);

    // Calling initialize_catalog a second time must be idempotent
    ASSERT_TRUE(store_->initialize_catalog().ok());

    EXPECT_NE(store_->get_zone_id("tempZone"), 0u);
    EXPECT_NE(store_->resolve_user("rods", "tempZone"), 0u);
    EXPECT_NE(store_->resolve_user("public", "tempZone"), 0u);

    snowflake_id_t home_sid = 0;
    EntityType home_type = EntityType::DataObject;
    ASSERT_TRUE(store_->resolve_path("/tempZone/home/rods", home_sid, home_type).ok());
    EXPECT_NE(home_sid, 0u);
    EXPECT_EQ(home_type, EntityType::Collection);

    uint64_t s1 = 0, s2 = 0, s3 = 0;
    ASSERT_TRUE(store_->get_next_sequence_value("test_seq", s1).ok());
    ASSERT_TRUE(store_->get_next_sequence_value("test_seq", s2).ok());
    ASSERT_TRUE(store_->get_next_sequence_value("test_seq", s3).ok());
    EXPECT_EQ(s2, s1 + 1);
    EXPECT_EQ(s3, s2 + 1);
}

TEST_F(CatalogEntitiesTest, ZonesLifecycleAndRenameLocalZone) {
    zone rz;
    rz.name = "remoteZone";
    rz.type = "remote";
    rz.connection = "remote.host:1247";
    rz.comment = "federated peer";
    ASSERT_TRUE(store_->register_zone(rz).ok());
    EXPECT_EQ(store_->register_zone(rz).code(), CATALOG_ALREADY_HAS_ITEM_BY_THAT_NAME);
    EXPECT_NE(store_->get_zone_id("remoteZone"), 0u);

    ASSERT_TRUE(store_->modify_zone("remoteZone", "comment", "updated peer").ok());
    ASSERT_TRUE(store_->delete_zone("remoteZone").ok());
    EXPECT_EQ(store_->get_zone_id("remoteZone"), 0u);

    // Rename local zone updates zone node + root collection path + local users' zone & indexes
    ASSERT_TRUE(store_->rename_local_zone("tempZone", "renamedZone").ok());
    EXPECT_EQ(store_->get_local_zone_name(), "renamedZone");
    EXPECT_NE(store_->get_zone_id("renamedZone"), 0u);

    int priv = 0;
    ASSERT_TRUE(store_->check_auth("rods", "renamedZone", priv).ok());
    EXPECT_EQ(priv, LOCAL_PRIV_USER_AUTH);
    EXPECT_NE(store_->resolve_user("rods", "renamedZone"), 0u);
    EXPECT_EQ(store_->resolve_user("rods", "tempZone"), 0u);

    snowflake_id_t new_home = 0;
    EntityType et = EntityType::DataObject;
    ASSERT_TRUE(store_->resolve_path("/renamedZone/home/rods", new_home, et).ok());
    EXPECT_EQ(et, EntityType::Collection);
}

TEST_F(CatalogEntitiesTest, UsersGroupsPasswordsAndSessionTokens) {
    user alice;
    alice.name = "alice";
    alice.zone = "tempZone";
    alice.type = "rodsuser";
    user_id_t alice_id = 0;
    ASSERT_TRUE(store_->register_user(alice, alice_id).ok());
    EXPECT_GT(alice_id, 0u);
    EXPECT_EQ(store_->register_user(alice, alice_id).code(), CATALOG_ALREADY_HAS_ITEM_BY_THAT_NAME);

    user sci_group;
    sci_group.name = "scientists";
    sci_group.zone = "tempZone";
    sci_group.type = "rodsgroup";
    user_id_t grp_id = 0;
    ASSERT_TRUE(store_->register_user(sci_group, grp_id).ok());
    ASSERT_TRUE(store_->add_user_to_group("alice", "tempZone", "scientists").ok());

    int priv = 0;
    ASSERT_TRUE(store_->check_auth("alice", "tempZone", priv).ok());
    EXPECT_EQ(priv, LOCAL_USER_AUTH);
    ASSERT_TRUE(store_->check_auth("rods", "tempZone", priv).ok());
    EXPECT_EQ(priv, LOCAL_PRIV_USER_AUTH);

    // Passwords, temp password, PAM password, session tokens
    ASSERT_TRUE(store_->modify_user("alice", "password", "secret123", "tempZone").ok());
    bool ok = false;
    ASSERT_TRUE(store_->check_auth_credentials("alice", "tempZone", "secret123", ok).ok());
    EXPECT_TRUE(ok);
    ASSERT_TRUE(store_->check_auth_credentials("alice", "tempZone", "wrong", ok).ok());
    EXPECT_FALSE(ok);

    std::string stored_pw;
    ASSERT_TRUE(store_->get_user_password_and_priv("alice", "tempZone", stored_pw, priv).ok());
    EXPECT_EQ(stored_pw, "secret123");
    EXPECT_EQ(priv, LOCAL_USER_AUTH);

    std::string tpw;
    ASSERT_TRUE(store_->make_temp_password("alice", "tempZone", tpw).ok());
    ASSERT_FALSE(tpw.empty());
    ASSERT_TRUE(store_->check_auth_credentials("alice", "tempZone", tpw, ok).ok());
    EXPECT_TRUE(ok);

    ASSERT_TRUE(store_->update_pam_password("alice", "tempZone", "pam_pw_99", 300).ok());
    ASSERT_TRUE(store_->check_auth_credentials("alice", "tempZone", "pam_pw_99", ok).ok());
    EXPECT_TRUE(ok);

    ASSERT_TRUE(store_->make_session_token("alice", "tempZone", "tok_abc", 600).ok());
    bool tok_ok = false;
    ASSERT_TRUE(store_->check_session_token("alice", "tempZone", "tok_abc", tok_ok).ok());
    EXPECT_TRUE(tok_ok);
    ASSERT_TRUE(store_->remove_session_tokens("alice", "tempZone").ok());
    ASSERT_TRUE(store_->check_session_token("alice", "tempZone", "tok_abc", tok_ok).ok());
    EXPECT_FALSE(tok_ok);

    ASSERT_TRUE(store_->remove_password("alice", "tempZone").ok());
    ASSERT_TRUE(store_->check_auth_credentials("alice", "tempZone", "pam_pw_99", ok).ok());
    EXPECT_FALSE(ok);

    // Negative TTLs must be rejected
    std::string bad_pw;
    EXPECT_EQ(store_->make_limited_password("alice", "tempZone", -10, bad_pw).code(), CAT_INVALID_ARGUMENT);
    EXPECT_EQ(store_->update_pam_password("alice", "tempZone", "pw", -1).code(), CAT_INVALID_ARGUMENT);
    EXPECT_EQ(store_->make_session_token("alice", "tempZone", "tok_neg", -5).code(), CAT_INVALID_ARGUMENT);

    ASSERT_TRUE(store_->remove_user_from_group("alice", "tempZone", "scientists").ok());
    ASSERT_TRUE(store_->delete_user("alice", "tempZone").ok());
    EXPECT_EQ(store_->resolve_user("alice", "tempZone"), 0u);
}

TEST_F(CatalogEntitiesTest, ResourcesAndHierarchy) {
    resource root_r;
    root_r.name = "ptResc";
    root_r.type = "passthru";
    resc_id_t root_id = 0;
    ASSERT_TRUE(store_->register_resource(root_r, root_id).ok());

    resource mid_r;
    mid_r.name = "replResc";
    mid_r.type = "replication";
    resc_id_t mid_id = 0;
    ASSERT_TRUE(store_->register_resource(mid_r, mid_id).ok());

    resource leaf_r;
    leaf_r.name = "ufsLeaf";
    leaf_r.type = "unixfilesystem";
    leaf_r.location = "node1.local";
    leaf_r.vault_path = "/vault/ufsLeaf";
    resc_id_t leaf_id = 0;
    ASSERT_TRUE(store_->register_resource(leaf_r, leaf_id).ok());

    ASSERT_TRUE(store_->add_child_resource("ptResc", "replResc", "").ok());
    ASSERT_TRUE(store_->add_child_resource("replResc", "ufsLeaf", "read=1.0").ok());
    // Duplicate child & ancestor cycle must be rejected
    EXPECT_EQ(store_->add_child_resource("ptResc", "replResc", "").code(), HIERARCHY_ERROR);
    EXPECT_EQ(store_->add_child_resource("ufsLeaf", "ptResc", "").code(), HIERARCHY_ERROR);

    std::string hier;
    ASSERT_TRUE(store_->get_hierarchy_for_resource("ufsLeaf", hier).ok());
    EXPECT_EQ(hier, "ptResc;replResc;ufsLeaf");

    snowflake_id_t leaf_sid = 0;
    ASSERT_TRUE(store_->resolve_resource_name("ufsLeaf", leaf_sid).ok());
    ASSERT_TRUE(store_->modify_resource(leaf_sid, "comments", "fast nvme").ok());
    ASSERT_TRUE(store_->update_resource_object_count(leaf_id, 5).ok());
    ASSERT_TRUE(store_->update_resource_object_count(leaf_id, -2).ok());

    ASSERT_TRUE(store_->remove_child_resource("replResc", "ufsLeaf").ok());
    ASSERT_TRUE(store_->get_hierarchy_for_resource("ufsLeaf", hier).ok());
    EXPECT_EQ(hier, "ufsLeaf");

    ASSERT_TRUE(store_->delete_resource(leaf_sid).ok());
    EXPECT_FALSE(store_->resolve_resource_name("ufsLeaf", leaf_sid).ok());
}

TEST_F(CatalogEntitiesTest, CollectionsDataObjectsReplicasAndMoves) {
    collection c1;
    c1.name = "/tempZone/home/rods/projA";
    c1.owner_name = "rods";
    coll_id_t c1_id = 0;
    ASSERT_TRUE(store_->register_collection(c1, c1_id).ok());

    collection c2;
    c2.name = "/tempZone/home/rods/projB";
    c2.owner_name = "rods";
    coll_id_t c2_id = 0;
    ASSERT_TRUE(store_->register_collection(c2, c2_id).ok());

    bool empty = false;
    ASSERT_TRUE(store_->is_collection_empty(c1_id, empty).ok());
    EXPECT_TRUE(empty);

    snowflake_id_t resc_sid = 0;
    ASSERT_TRUE(store_->resolve_resource_name("demoResc", resc_sid).ok());
    auto resc_buf = client().get_node_payload(cluster_id(), resc_sid);
    ASSERT_TRUE(resc_buf.has_value());
    const resc_id_t resc_id = static_cast<resc_id_t>(resc_buf->view().try_get_i64(0, "id"_hk).value_or(0));

    data_object dobj;
    dobj.name = "sample.bin";
    dobj.coll_name = "/tempZone/home/rods/projA";
    dobj.owner_name = "rods";
    dobj.size = 1024;

    replica r0;
    r0.replica_number = 0;
    r0.resource_id = resc_id;
    r0.physical_path = "/vault/sample.bin";
    r0.resc_hier = "demoResc";
    r0.size = 1024;
    r0.status = "1";

    data_id_t did = 0;
    ASSERT_TRUE(store_->register_data_object(dobj, did, &r0).ok());
    EXPECT_GT(did, 0u);

    ASSERT_TRUE(store_->is_collection_empty(c1_id, empty).ok());
    EXPECT_FALSE(empty);
    EXPECT_EQ(store_->delete_collection(c1_id).code(), CAT_COLLECTION_NOT_EMPTY);

    // Add second replica, finalize, update access time
    EXPECT_EQ(store_->get_next_replica_number(did), 1u);
    replica r1 = r0;
    r1.data_id = did;
    r1.replica_number = 1;
    r1.physical_path = "/vault/sample.bin.r1";
    ASSERT_TRUE(store_->register_replica(r1).ok());
    EXPECT_EQ(store_->get_next_replica_number(did), 2u);

    // Registering a DataObject in a nonexistent collection must fail with CAT_UNKNOWN_COLLECTION
    {
        data_object orphan;
        orphan.name = "orphan.dat";
        orphan.coll_name = "/tempZone/home/rods/does_not_exist";
        orphan.owner_name = "rods";
        data_id_t orphan_id = 0;
        EXPECT_EQ(store_->register_data_object(orphan, orphan_id).code(), CAT_UNKNOWN_COLLECTION);
    }

    ASSERT_TRUE(store_->finalize_data_object(did, 1, 2048, "sha2:abcd", "1").ok());
    // Finalizing a nonexistent replica number must fail with CAT_NO_ROWS_FOUND
    EXPECT_EQ(store_->finalize_data_object(did, 99, 4096, "sha2:nope", "1").code(), CAT_NO_ROWS_FOUND);
    ASSERT_TRUE(store_->update_replica_access_time(did, 1, "01700001234").ok());
    ASSERT_TRUE(store_->unregister_replica(did, 1).ok());

    // Rename data object + move to projB + rename collection
    ASSERT_TRUE(store_->rename_object(did, "renamed.bin").ok());
    snowflake_id_t rsid = 0;
    EntityType rtype = EntityType::Collection;
    ASSERT_TRUE(store_->resolve_path("/tempZone/home/rods/projA/renamed.bin", rsid, rtype).ok());
    EXPECT_EQ(rtype, EntityType::DataObject);

    ASSERT_TRUE(store_->move_data_object(did, c2_id).ok());
    ASSERT_TRUE(store_->resolve_path("/tempZone/home/rods/projB/renamed.bin", rsid, rtype).ok());

    ASSERT_TRUE(store_->is_collection_empty(c1_id, empty).ok());
    EXPECT_TRUE(empty);
    ASSERT_TRUE(store_->delete_collection(c1_id).ok());

    ASSERT_TRUE(store_->rename_collection("/tempZone/home/rods/projB", "/tempZone/home/rods/projC").ok());
    ASSERT_TRUE(store_->resolve_path("/tempZone/home/rods/projC/renamed.bin", rsid, rtype).ok());

    ASSERT_TRUE(store_->delete_data_object(did).ok());
    ASSERT_TRUE(store_->delete_collection(c2_id).ok());
}

TEST_F(CatalogEntitiesTest, AclsInheritanceGroupsAndTickets) {
    user bob;
    bob.name = "bob";
    bob.zone = "tempZone";
    bob.type = "rodsuser";
    user_id_t bob_id = 0;
    ASSERT_TRUE(store_->register_user(bob, bob_id).ok());

    user team;
    team.name = "bio_team";
    team.zone = "tempZone";
    team.type = "rodsgroup";
    user_id_t team_id = 0;
    ASSERT_TRUE(store_->register_user(team, team_id).ok());
    ASSERT_TRUE(store_->add_user_to_group("bob", "tempZone", "bio_team").ok());

    collection col;
    col.name = "/tempZone/home/rods/shared";
    col.owner_name = "rods";
    coll_id_t cid = 0;
    ASSERT_TRUE(store_->register_collection(col, cid).ok());

    data_object dobj;
    dobj.name = "genome.fa";
    dobj.coll_name = "/tempZone/home/rods/shared";
    dobj.owner_name = "rods";
    data_id_t did = 0;
    ASSERT_TRUE(store_->register_data_object(dobj, did).ok());

    const snowflake_id_t bob_sid = store_->resolve_user("bob", "tempZone");
    const snowflake_id_t data_sid = store_->make_id(EntityType::DataObject, did);

    bool allowed = true;
    ASSERT_TRUE(store_->check_permission(bob_sid, data_sid, "read_object", allowed).ok());
    EXPECT_FALSE(allowed);

    // Grant group access on collection + enable inheritance
    ASSERT_TRUE(store_->set_access("bio_team", "tempZone", "/tempZone/home/rods/shared", "modify_object", false).ok());
    ASSERT_TRUE(store_->set_access("rods", "tempZone", "/tempZone/home/rods/shared", "inherit", false).ok());

    ASSERT_TRUE(store_->check_permission(bob_sid, data_sid, "read_object", allowed).ok());
    EXPECT_TRUE(allowed);
    ASSERT_TRUE(store_->check_permission_to_modify_data_object(bob_sid, data_sid, allowed).ok());
    EXPECT_TRUE(allowed);

    std::vector<AclEntry> acls;
    ASSERT_TRUE(store_->get_collection_acls("/tempZone/home/rods/shared", acls).ok());
    ASSERT_EQ(acls.size(), 1u);
    EXPECT_EQ(acls[0].user_name, "bio_team");
    EXPECT_EQ(acls[0].access_name, "modify_object");

    // Ticket creation, restrictions, validation, uses & write-byte enforcement
    const snowflake_id_t rods_sid = store_->resolve_user("rods", "tempZone");
    ASSERT_TRUE(store_->create_ticket(0, "tkt_xyz_123", "write", data_sid, EntityType::DataObject,
                                      rods_sid, "rods", "/tempZone/home/rods/shared/genome.fa").ok());
    // Empty calling_user with is_admin=false MUST be rejected!
    EXPECT_EQ(store_->modify_ticket("tkt_xyz_123", "add", "host", "10.0.0.5").code(),
              CAT_INSUFFICIENT_PRIVILEGE_LEVEL);
    EXPECT_EQ(store_->delete_ticket("tkt_xyz_123", "", false).code(),
              CAT_INSUFFICIENT_PRIVILEGE_LEVEL);

    // Negative limits and comma-injected CSV values must be rejected
    EXPECT_EQ(store_->modify_ticket("tkt_xyz_123", "uses", "-1", "", "rods", false).code(),
              CAT_INVALID_ARGUMENT);
    EXPECT_EQ(store_->modify_ticket("tkt_xyz_123", "write-file", "-5", "", "rods", false).code(),
              CAT_INVALID_ARGUMENT);
    EXPECT_EQ(store_->modify_ticket("tkt_xyz_123", "write-byte", "-10", "", "rods", false).code(),
              CAT_INVALID_ARGUMENT);
    EXPECT_EQ(store_->modify_ticket("tkt_xyz_123", "add", "host", "10.0.0.1,10.0.0.2", "rods", false).code(),
              CAT_INVALID_ARGUMENT);

    ASSERT_TRUE(store_->modify_ticket("tkt_xyz_123", "add", "host", "10.0.0.5", "rods", false).ok());
    ASSERT_TRUE(store_->modify_ticket("tkt_xyz_123", "add", "user", "bob", "rods", false).ok());
    ASSERT_TRUE(store_->modify_ticket("tkt_xyz_123", "add", "group", "bio_team", "rods", false).ok());
    ASSERT_TRUE(store_->modify_ticket("tkt_xyz_123", "uses", "2", "", "rods", false).ok());
    ASSERT_TRUE(store_->modify_ticket("tkt_xyz_123", "write-byte", "100", "", "rods", false).ok());

    std::vector<std::pair<std::string, std::string>> restr;
    ASSERT_TRUE(store_->get_ticket_restrictions("tkt_xyz_123", "host", restr).ok());
    ASSERT_EQ(restr.size(), 1u);
    EXPECT_EQ(restr[0].second, "10.0.0.5");

    EXPECT_EQ(store_->validate_ticket("tkt_xyz_123", "bob", "192.168.1.1").code(), CAT_TICKET_HOST_EXCLUDED);
    EXPECT_EQ(store_->validate_ticket("tkt_xyz_123", "eve", "10.0.0.5").code(), CAT_TICKET_USER_EXCLUDED);

    std::string tpath, ttype;
    ASSERT_TRUE(store_->validate_ticket("tkt_xyz_123", "bob", "10.0.0.5", &tpath, &ttype).ok());
    EXPECT_EQ(tpath, "/tempZone/home/rods/shared/genome.fa");
    EXPECT_EQ(ttype, "data");

    ASSERT_TRUE(store_->check_ticket_access("tkt_xyz_123", data_sid, "write", "bob", "10.0.0.5").ok());
    EXPECT_EQ(store_->update_ticket_write_bytes("tkt_xyz_123", data_sid, -1).code(),
              CAT_INVALID_ARGUMENT);
    ASSERT_TRUE(store_->update_ticket_write_bytes("tkt_xyz_123", data_sid, 60).ok());
    EXPECT_EQ(store_->update_ticket_write_bytes("tkt_xyz_123", data_sid, 50).code(),
              CAT_TICKET_WRITE_BYTES_EXCEEDED);

    ASSERT_TRUE(store_->increment_ticket_uses("tkt_xyz_123", did).ok());
    ASSERT_TRUE(store_->increment_ticket_uses("tkt_xyz_123", did).ok());
    EXPECT_EQ(store_->increment_ticket_uses("tkt_xyz_123", did).code(), CAT_TICKET_USES_EXCEEDED);

    store_->reset_ticket_session_state();
    ASSERT_TRUE(store_->delete_ticket("tkt_xyz_123", "rods", true).ok());
    EXPECT_EQ(store_->validate_ticket("tkt_xyz_123", "bob", "10.0.0.5").code(), CAT_TICKET_INVALID);
}

TEST_F(CatalogEntitiesTest, TicketHardeningLimitsExpiryReadOnlyAndRenamedCollIsolation) {
    const snowflake_id_t rods_sid = store_->resolve_user("rods", "tempZone");

    collection orig_c;
    orig_c.name = "/tempZone/home/rods/tkt_orig";
    orig_c.owner_name = "rods";
    coll_id_t orig_cid = 0;
    ASSERT_TRUE(store_->register_collection(orig_c, orig_cid).ok());
    const snowflake_id_t orig_coll_sid = store_->make_id(EntityType::Collection, orig_cid);

    data_object inside_obj;
    inside_obj.name = "inside.dat";
    inside_obj.coll_name = "/tempZone/home/rods/tkt_orig";
    inside_obj.owner_name = "rods";
    data_id_t inside_did = 0;
    ASSERT_TRUE(store_->register_data_object(inside_obj, inside_did).ok());
    const snowflake_id_t inside_sid = store_->make_id(EntityType::DataObject, inside_did);

    // 1. Write-file limit retry MUST still be rejected (no session-file poisoning on failure!)
    ASSERT_TRUE(store_->create_ticket(0, "tkt_wfl_1", "write", orig_coll_sid, EntityType::Collection,
                                      rods_sid, "rods", "/tempZone/home/rods/tkt_orig").ok());
    ASSERT_TRUE(store_->modify_ticket("tkt_wfl_1", "write-file", "1", "", "rods", false).ok());
    ASSERT_TRUE(store_->increment_ticket_uses("tkt_wfl_1", 101).ok());
    EXPECT_EQ(store_->increment_ticket_uses("tkt_wfl_1", 202).code(), CAT_TICKET_WRITE_USES_EXCEEDED);
    // Retrying the same rejected file ID MUST STILL fail!
    EXPECT_EQ(store_->increment_ticket_uses("tkt_wfl_1", 202).code(), CAT_TICKET_WRITE_USES_EXCEEDED);

    // 2. Read-only ticket rejects modify_metadata, create_metadata, delete_metadata, "1120", "1200", ""
    ASSERT_TRUE(store_->create_ticket(0, "tkt_ro_1", "read", orig_coll_sid, EntityType::Collection,
                                      rods_sid, "rods", "/tempZone/home/rods/tkt_orig").ok());
    ASSERT_TRUE(store_->check_ticket_access("tkt_ro_1", inside_sid, "read_object", "rods", "127.0.0.1").ok());
    ASSERT_TRUE(store_->check_ticket_access("tkt_ro_1", inside_sid, "read_metadata", "rods", "127.0.0.1").ok());
    EXPECT_EQ(store_->check_ticket_access("tkt_ro_1", inside_sid, "modify_metadata", "rods", "127.0.0.1").code(),
              CAT_NO_ACCESS_PERMISSION);
    EXPECT_EQ(store_->check_ticket_access("tkt_ro_1", inside_sid, "create_metadata", "rods", "127.0.0.1").code(),
              CAT_NO_ACCESS_PERMISSION);
    EXPECT_EQ(store_->check_ticket_access("tkt_ro_1", inside_sid, "delete_metadata", "rods", "127.0.0.1").code(),
              CAT_NO_ACCESS_PERMISSION);
    EXPECT_EQ(store_->check_ticket_access("tkt_ro_1", inside_sid, "1120", "rods", "127.0.0.1").code(),
              CAT_NO_ACCESS_PERMISSION);
    EXPECT_EQ(store_->check_ticket_access("tkt_ro_1", inside_sid, "1200", "rods", "127.0.0.1").code(),
              CAT_NO_ACCESS_PERMISSION);
    EXPECT_EQ(store_->check_ticket_access("tkt_ro_1", inside_sid, "bogus_level", "rods", "127.0.0.1").code(),
              CAT_INVALID_ARGUMENT);
    EXPECT_EQ(store_->check_ticket_access("tkt_ro_1", 0, "read_object", "rods", "127.0.0.1").code(),
              CAT_NO_ACCESS_PERMISSION);

    // 3. Expiry parsing (iRODS YYYY-MM-DD.HH:MM:SS + numeric epoch) and fail-closed on unparseable
    ASSERT_TRUE(store_->modify_ticket("tkt_ro_1", "expire", "2099-01-01.00:00:00", "", "rods", false).ok());
    ASSERT_TRUE(store_->validate_ticket("tkt_ro_1", "rods", "127.0.0.1").ok());

    EXPECT_EQ(store_->modify_ticket("tkt_ro_1", "expire", "not-a-timestamp", "", "rods", false).code(),
              CAT_INVALID_ARGUMENT);

    ASSERT_TRUE(store_->modify_ticket("tkt_ro_1", "expire", "2020-01-01.00:00:00", "", "rods", false).ok());
    EXPECT_EQ(store_->validate_ticket("tkt_ro_1", "rods", "127.0.0.1").code(), CAT_TICKET_EXPIRED);

    // Inject an unparseable expiry directly into the ticket node -> validate_ticket MUST fail closed!
    {
        const snowflake_id_t tsid = store_->resolve_id_from_index(EntityType::Ticket, "str", "tkt_ro_1");
        ASSERT_NE(tsid, 0u);
        auto tbuf = client().get_node_payload(cluster_id(), tsid);
        ASSERT_TRUE(tbuf.has_value());
        tbuf->set_str(0, "ex"_hk, "corrupt_date_xyz");
        morphekvg::MutationBatch b;
        b.put_node(tsid, *tbuf);
        ASSERT_TRUE(client().execute_batch(cluster_id(), b));
        EXPECT_EQ(store_->validate_ticket("tkt_ro_1", "rods", "127.0.0.1").code(), CAT_TICKET_EXPIRED);
    }

    // Clear expiry so we can test renamed-collection graph-ancestry isolation
    ASSERT_TRUE(store_->modify_ticket("tkt_ro_1", "expire", "", "", "rods", false).ok());

    // 4. Renamed-collection ticket isolation via graph ancestry (never trust creation-time `tp` string!)
    ASSERT_TRUE(store_->rename_collection("/tempZone/home/rods/tkt_orig",
                                          "/tempZone/home/rods/tkt_moved").ok());

    // Create a brand-new collection at the OLD path `/tempZone/home/rods/tkt_orig` with a spoofed file
    collection spoof_c;
    spoof_c.name = "/tempZone/home/rods/tkt_orig";
    spoof_c.owner_name = "rods";
    coll_id_t spoof_cid = 0;
    ASSERT_TRUE(store_->register_collection(spoof_c, spoof_cid).ok());

    data_object spoof_obj;
    spoof_obj.name = "spoof.dat";
    spoof_obj.coll_name = "/tempZone/home/rods/tkt_orig";
    spoof_obj.owner_name = "rods";
    data_id_t spoof_did = 0;
    ASSERT_TRUE(store_->register_data_object(spoof_obj, spoof_did).ok());
    const snowflake_id_t spoof_sid = store_->make_id(EntityType::DataObject, spoof_did);

    // Original file (now at /tempZone/home/rods/tkt_moved/inside.dat) is STILL covered via graph edge
    ASSERT_TRUE(store_->check_ticket_access("tkt_ro_1", inside_sid, "read_object", "rods", "127.0.0.1").ok());
    // Spoofed file at the old path MUST be rejected!
    EXPECT_EQ(store_->check_ticket_access("tkt_ro_1", spoof_sid, "read_object", "rods", "127.0.0.1").code(),
              CAT_NO_ACCESS_PERMISSION);
}

TEST_F(CatalogEntitiesTest, TokensQuotasServerLoadGridConfigRulesSpecificQueries) {
    // Tokens
    ASSERT_TRUE(store_->register_token("custom_tok", "val1", "my_ns").ok());
    ASSERT_TRUE(store_->delete_token("custom_tok", "my_ns").ok());
    EXPECT_EQ(store_->delete_token("custom_tok", "my_ns").code(), CAT_NO_ROWS_FOUND);

    // Quotas & Logical Quotas
    collection qcoll;
    qcoll.name = "/tempZone/home/rods/qdir";
    qcoll.owner_name = "rods";
    coll_id_t qcid = 0;
    ASSERT_TRUE(store_->register_collection(qcoll, qcid).ok());

    data_object qobj;
    qobj.name = "big.dat";
    qobj.coll_name = "/tempZone/home/rods/qdir";
    qobj.owner_name = "rods";
    qobj.size = 4096;
    data_id_t qdid = 0;
    ASSERT_TRUE(store_->register_data_object(qobj, qdid).ok());

    ASSERT_TRUE(store_->set_quota("rods", "total", 10000).ok());
    int64_t usage = 0, limit = 0;
    ASSERT_TRUE(store_->check_quota("rods", "total", usage, limit).ok());
    EXPECT_EQ(limit, 10000);
    EXPECT_GE(usage, 4096);

    ASSERT_TRUE(store_->set_logical_quota("/tempZone/home/rods/qdir", 8192).ok());
    ASSERT_TRUE(store_->check_logical_quota("/tempZone/home/rods/qdir", usage, limit).ok());
    EXPECT_EQ(limit, 8192);
    EXPECT_EQ(usage, 4096);

    // Server load
    ASSERT_TRUE(store_->register_server_load("host1.local", 42).ok());
    ASSERT_TRUE(store_->purge_server_load("host1.local").ok());

    // Grid config
    ASSERT_TRUE(store_->set_grid_configuration_value("delay_server:sleep_time", "15").ok());
    std::string val;
    ASSERT_TRUE(store_->get_grid_configuration_value("delay_server:sleep_time", val).ok());
    EXPECT_EQ(val, "15");

    // Rule execution + lock/unlock
    rule_exec re;
    re.name = "check_replicas";
    re.rei_file_path = "/tmp/rei_1";
    re.user_name = "rods";
    re.exec_time = "01700000000";
    uint64_t rid = 0;
    ASSERT_TRUE(store_->register_rule_execution(re, rid).ok());
    ASSERT_TRUE(store_->lock_rule_execution(rid, "delay-host", 12345).ok());
    EXPECT_EQ(store_->lock_rule_execution(rid, "other-host", 999).code(), SYS_FS_LOCK_ERR);

    rule_exec fetched;
    ASSERT_TRUE(store_->get_rule_execution(rid, fetched).ok());
    EXPECT_EQ(fetched.lock_host, "delay-host");
    EXPECT_EQ(fetched.lock_host_pid, "12345");

    ASSERT_TRUE(store_->unlock_rule_execution(rid).ok());
    ASSERT_TRUE(store_->get_rule_execution(rid, fetched).ok());
    EXPECT_TRUE(fetched.lock_host.empty());
    ASSERT_TRUE(store_->delete_rule_execution(rid).ok());

    // Specific queries
    ASSERT_TRUE(store_->register_specific_query("list_all_colls", "SELECT COLL_NAME").ok());
    bool has = false;
    ASSERT_TRUE(store_->has_specific_query("list_all_colls", has).ok());
    EXPECT_TRUE(has);
    ASSERT_TRUE(store_->has_specific_query("SELECT COLL_NAME", has).ok());
    EXPECT_TRUE(has);
    ASSERT_TRUE(store_->delete_specific_query("list_all_colls").ok());
    ASSERT_TRUE(store_->has_specific_query("list_all_colls", has).ok());
    EXPECT_FALSE(has);
}

TEST_F(CatalogEntitiesTest, DendronDmlSingleAndAtomicBatch) {
    // 1. Single INSERT via irods.dml.insert
    auto ins_ast = b::insert_into("R_DATA_MAIN")
                       .set("DATA_NAME", "dml_file.txt")
                       .set("COLL_NAME", "/tempZone/home/rods")
                       .set("DATA_OWNER_NAME", "rods")
                       .set("DATA_COMMENTS", "v1")
                       .build_dendron();

    morphe::Buffer dml_out;
    ASSERT_TRUE(store_->execute_dendron_dml(ins_ast, dml_out).ok());
    EXPECT_EQ(dml_out.view().try_get_i64(0, "affected_rows"_hk).value_or(0), 1);

    snowflake_id_t dsid = 0;
    EntityType dtype = EntityType::Collection;
    ASSERT_TRUE(store_->resolve_path("/tempZone/home/rods/dml_file.txt", dsid, dtype).ok());
    EXPECT_EQ(dtype, EntityType::DataObject);

    // 2. Single UPDATE via irods.dml.update
    auto upd_ast = b::update("R_DATA_MAIN")
                       .set("DATA_COMMENTS", "v2_updated")
                       .where(b::col("COLL_NAME") == "/tempZone/home/rods" &&
                              b::col("DATA_NAME") == "dml_file.txt")
                       .build_dendron();
    ASSERT_TRUE(store_->execute_dendron_dml(upd_ast, dml_out).ok());
    EXPECT_EQ(dml_out.view().try_get_i64(0, "affected_rows"_hk).value_or(0), 1);

    // Verify via SELECT
    auto sel_ast = b::select({"DATA_COMMENTS"})
                       .where(b::col("COLL_NAME") == "/tempZone/home/rods" &&
                              b::col("DATA_NAME") == "dml_file.txt")
                       .build_dendron();

    ResultSet rs;
    ASSERT_TRUE(store_->execute_dendron_query_to_resultset(sel_ast, rs).ok());
    ASSERT_EQ(rs.row_count(), 1u);
    EXPECT_EQ(rs.get_field(0, 0), "v2_updated");

    // 3. Atomic DML batch via dml_batch_to_dendron_ast (INSERT + UPDATE + REMOVE in 1 commit!)
    dml::insert_op b_ins{"R_DATA_MAIN",
                         {dml::column{"DATA_NAME", "batch_item.bin"},
                          dml::column{"COLL_NAME", "/tempZone/home/rods"},
                          dml::column{"DATA_COMMENTS", "initial"}}};

    dml::update_op b_upd{"R_DATA_MAIN",
                         {dml::column{"DATA_COMMENTS", "patched_in_same_batch"}},
                         {dml::condition{"COLL_NAME", "=", {"/tempZone/home/rods"}},
                          dml::condition{"DATA_NAME", "=", {"batch_item.bin"}}}};

    dml::delete_op b_del{"R_DATA_MAIN",
                         {dml::condition{"COLL_NAME", "=", {"/tempZone/home/rods"}},
                          dml::condition{"DATA_NAME", "=", {"dml_file.txt"}}}};

    std::vector<dml::operation_type> ops = {b_ins, b_upd, b_del};
    auto batch_ast = gq2::dml_batch_to_dendron_ast(ops);
    ASSERT_TRUE(batch_ast.ok());

    ASSERT_TRUE(store_->execute_dendron_dml_batch(batch_ast.value()).ok());

    // Old file removed, batch file created AND patched atomically
    EXPECT_FALSE(store_->resolve_path("/tempZone/home/rods/dml_file.txt", dsid, dtype).ok());
    ASSERT_TRUE(store_->resolve_path("/tempZone/home/rods/batch_item.bin", dsid, dtype).ok());

    auto sel2_ast = b::select({"DATA_COMMENTS"})
                        .where(b::col("COLL_NAME") == "/tempZone/home/rods" &&
                               b::col("DATA_NAME") == "batch_item.bin")
                        .build_dendron();
    ASSERT_TRUE(store_->execute_dendron_query_to_resultset(sel2_ast, rs).ok());
    ASSERT_EQ(rs.row_count(), 1u);
    EXPECT_EQ(rs.get_field(0, 0), "patched_in_same_batch");
}

} // namespace
