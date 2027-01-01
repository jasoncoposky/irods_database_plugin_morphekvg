#include "plugin_test_helpers.hpp"

#include "irods/obf.h"

#include <gtest/gtest.h>

#include <cstring>
#include <string>

namespace {

using namespace irods::morphekvg_catalog;
using namespace irods::morphekvg_test;
namespace gq2 = irods::experimental::genquery2;

class PluginIdentityTest : public MorphekvgPluginTestBase {};

TEST_F(PluginIdentityTest, RegisterModifyGroupAndDeleteUser) {
    int alice_id = 0;
    ASSERT_TRUE(register_user("alice", "rodsuser", "tempZone", &alice_id).ok());
    EXPECT_GT(alice_id, 0);

    // Duplicate user rejected
    EXPECT_FALSE(register_user("alice", "rodsuser", "tempZone").ok());

    int grp_id = 0;
    ASSERT_TRUE(register_user("researchers", "rodsgroup", "tempZone", &grp_id).ok());

    // Modify user attributes & password
    ASSERT_TRUE(call_op(irods::DATABASE_OP_MOD_USER, "alice", "info", "Lab A").ok());
    ASSERT_TRUE(call_op(irods::DATABASE_OP_MOD_USER, "alice", "comment", "bio-team").ok());
    ASSERT_TRUE(call_op(irods::DATABASE_OP_MOD_USER, "alice", "password-unobfuscated", "s3cr3t!").ok());

    // Add & remove group membership
    ASSERT_TRUE(call_op(irods::DATABASE_OP_MOD_GROUP, "researchers", "add", "alice", "tempZone").ok());

    gq2::options admin_opts{};
    admin_opts.admin_mode = true;
    admin_opts.user_name = "rods";
    admin_opts.user_zone = "tempZone";

    nlohmann::json rows;
    ASSERT_TRUE(exec_gq2_json(
                    "SELECT USER_NAME, USER_INFO, USER_COMMENT WHERE USER_NAME = 'alice'",
                    admin_opts,
                    rows)
                    .ok());
    ASSERT_EQ(rows.size(), 1u);
    EXPECT_EQ(rows[0][0], "alice");
    EXPECT_EQ(rows[0][1], "Lab A");
    EXPECT_EQ(rows[0][2], "bio-team");

    ASSERT_TRUE(call_op(irods::DATABASE_OP_MOD_GROUP, "researchers", "remove", "alice", "tempZone").ok());

    // Non-admin cannot delete users
    rsComm_t alice_comm = make_user_comm("alice");
    userInfo_t del_ui{};
    std::strncpy(del_ui.userName, "alice", NAME_LEN - 1);
    std::strncpy(del_ui.rodsZone, "tempZone", NAME_LEN - 1);
    auto non_admin_err = call_op_comm(&alice_comm, irods::DATABASE_OP_DEL_USER_RE, &del_ui);
    EXPECT_EQ(non_admin_err.code(), CAT_INSUFFICIENT_PRIVILEGE_LEVEL);

    // Admin cannot delete themselves
    rsComm_t admin_comm = make_admin_comm("rods");
    userInfo_t self_ui{};
    std::strncpy(self_ui.userName, "rods", NAME_LEN - 1);
    std::strncpy(self_ui.rodsZone, "tempZone", NAME_LEN - 1);
    auto self_err = call_op_comm(&admin_comm, irods::DATABASE_OP_DEL_USER_RE, &self_ui);
    EXPECT_EQ(self_err.code(), CAT_INVALID_USER);

    // Admin deletes alice cleanly
    ASSERT_TRUE(call_op_comm(&admin_comm, irods::DATABASE_OP_DEL_USER_RE, &del_ui).ok());
}

TEST_F(PluginIdentityTest, ChallengeAuthCredentialsPasswordsAndSessionTokens) {
    ASSERT_TRUE(register_user("bob", "rodsuser", "tempZone").ok());
    ASSERT_TRUE(call_op(irods::DATABASE_OP_MOD_USER, "bob", "password-unobfuscated", "bobPass123").ok());

    // 1. Check auth credentials (plaintext before challenge)
    int correct = -1;
    ASSERT_TRUE(call_op(irods::DATABASE_OP_CHECK_AUTH_CREDENTIALS,
                        "bob",
                        "tempZone",
                        "bobPass123",
                        &correct)
                    .ok());
    EXPECT_EQ(correct, 1);

    correct = -1;
    ASSERT_TRUE(call_op(irods::DATABASE_OP_CHECK_AUTH_CREDENTIALS,
                        "bob",
                        "tempZone",
                        "wrongPass",
                        &correct)
                    .ok());
    EXPECT_EQ(correct, 0);

    // 2. Check challenge-response auth (`DATABASE_OP_CHECK_AUTH`)
    static constexpr char kChallengeLiteral[CHALLENGE_LEN + 1] =
        "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
    char challenge[CHALLENGE_LEN + 1]{};
    std::memcpy(challenge, kChallengeLiteral, CHALLENGE_LEN);
    char md5_buf[CHALLENGE_LEN + MAX_PASSWORD_LEN + 2]{};
    std::memcpy(md5_buf, challenge, CHALLENGE_LEN);
    std::strncpy(md5_buf + CHALLENGE_LEN, "bobPass123", MAX_PASSWORD_LEN);
    char response[RESPONSE_LEN + 2]{};
    obfMakeOneWayHash(HASH_TYPE_MD5,
                      reinterpret_cast<unsigned char*>(md5_buf),
                      CHALLENGE_LEN + MAX_PASSWORD_LEN,
                      reinterpret_cast<unsigned char*>(response));
    for (int i = 0; i < RESPONSE_LEN; ++i) {
        if (response[i] == '\0') response[i]++;
    }

    int user_priv = 0;
    int client_priv = 0;
    const char* chal_ptr = challenge;
    const char* resp_ptr = response;
    ASSERT_TRUE(call_op(irods::DATABASE_OP_CHECK_AUTH,
                        "native",
                        chal_ptr,
                        resp_ptr,
                        "bob#tempZone",
                        &user_priv,
                        &client_priv)
                    .ok());
    EXPECT_EQ(user_priv, LOCAL_USER_AUTH);
    EXPECT_EQ(client_priv, LOCAL_USER_AUTH);

    // Wrong response fails auth
    response[0] ^= 0x01;
    auto bad_auth = call_op(irods::DATABASE_OP_CHECK_AUTH,
                            "native",
                            chal_ptr,
                            resp_ptr,
                            "bob#tempZone",
                            &user_priv,
                            &client_priv);
    EXPECT_EQ(bad_auth.code(), CAT_INVALID_AUTHENTICATION);

    // 3. Temp password, limited password, PAM password
    char temp_pw[MAX_PASSWORD_LEN]{};
    ASSERT_TRUE(call_op(irods::DATABASE_OP_MAKE_TEMP_PW, temp_pw, "bob").ok());
    EXPECT_GT(std::strlen(temp_pw), 0u);

    rsComm_t bob_comm = make_user_comm("bob");
    char lim_pw[MAX_PASSWORD_LEN]{};
    ASSERT_TRUE(call_op_comm(&bob_comm, irods::DATABASE_OP_MAKE_LIMITED_PW, 300, lim_pw).ok());
    EXPECT_GT(std::strlen(lim_pw), 0u);

    char pam_buf[MAX_PASSWORD_LEN + 16]{};
    char* pam_ptr = pam_buf;
    ASSERT_TRUE(call_op(irods::DATABASE_OP_UPDATE_PAM_PASSWORD,
                        "bob",
                        3600,
                        "",
                        &pam_ptr,
                        sizeof(pam_buf))
                    .ok());
    EXPECT_GT(std::strlen(pam_buf), 0u);

    // Verify PAM password via DATABASE_OP_CHECK_PASSWORD
    const std::string check_pw_json =
        nlohmann::json{{"user_name", "bob"}, {"zone_name", "tempZone"}, {"password", pam_buf}}.dump();
    int valid_pw = 0;
    ASSERT_TRUE(call_op(irods::DATABASE_OP_CHECK_PASSWORD, check_pw_json.c_str(), &valid_pw).ok());
    EXPECT_EQ(valid_pw, 1);

    // 4. Session tokens: make -> check -> remove -> check invalid
    const std::string make_tok_json =
        nlohmann::json{{"user_name", "bob"}, {"zone_name", "tempZone"}, {"ttl_seconds", 600}}.dump();
    char* tok_raw = nullptr;
    ASSERT_TRUE(call_op(irods::DATABASE_OP_MAKE_SESSION_TOKEN, make_tok_json.c_str(), &tok_raw).ok());
    ASSERT_NE(tok_raw, nullptr);
    const std::string token(tok_raw);
    std::free(tok_raw);
    EXPECT_FALSE(token.empty());

    const std::string chk_tok_json =
        nlohmann::json{{"user_name", "bob"}, {"zone_name", "tempZone"}, {"token", token}}.dump();
    int tok_valid = 0;
    ASSERT_TRUE(call_op(irods::DATABASE_OP_CHECK_SESSION_TOKEN, chk_tok_json.c_str(), &tok_valid).ok());
    EXPECT_EQ(tok_valid, 1);

    const std::string rm_tok_json =
        nlohmann::json{{"user_name", "bob"}, {"zone_name", "tempZone"}}.dump();
    ASSERT_TRUE(call_op(irods::DATABASE_OP_REMOVE_SESSION_TOKENS, rm_tok_json.c_str()).ok());

    tok_valid = 1;
    ASSERT_TRUE(call_op(irods::DATABASE_OP_CHECK_SESSION_TOKEN, chk_tok_json.c_str(), &tok_valid).ok());
    EXPECT_EQ(tok_valid, 0);

    // 5. Remove password
    ASSERT_TRUE(call_op(irods::DATABASE_OP_REMOVE_PASSWORD, rm_tok_json.c_str()).ok());
    valid_pw = 1;
    ASSERT_TRUE(call_op(irods::DATABASE_OP_CHECK_PASSWORD, check_pw_json.c_str(), &valid_pw).ok());
    EXPECT_EQ(valid_pw, 0);
}

TEST_F(PluginIdentityTest, ProxyCheckAuthNonAdminModUserAndSessionTokenInterop) {
    ASSERT_TRUE(register_user("bob", "rodsuser", "tempZone").ok());
    ASSERT_TRUE(register_user("carol", "rodsuser", "tempZone").ok());
    ASSERT_TRUE(call_op(irods::DATABASE_OP_MOD_USER, "rods", "password-unobfuscated", "rodsAdminPw").ok());
    ASSERT_TRUE(call_op(irods::DATABASE_OP_MOD_USER, "bob", "password-unobfuscated", "bobPw123").ok());

    // 1. Proxy vs Client CHECK_AUTH: rodsadmin proxying for rodsuser bob
    static constexpr char kChallengeLiteral[CHALLENGE_LEN + 1] =
        "fedcba9876543210fedcba9876543210fedcba9876543210fedcba9876543210";
    char challenge[CHALLENGE_LEN + 1]{};
    std::memcpy(challenge, kChallengeLiteral, CHALLENGE_LEN);
    char md5_buf[CHALLENGE_LEN + MAX_PASSWORD_LEN + 2]{};
    std::memcpy(md5_buf, challenge, CHALLENGE_LEN);
    std::strncpy(md5_buf + CHALLENGE_LEN, "rodsAdminPw", MAX_PASSWORD_LEN);
    char response[RESPONSE_LEN + 2]{};
    obfMakeOneWayHash(HASH_TYPE_MD5,
                      reinterpret_cast<unsigned char*>(md5_buf),
                      CHALLENGE_LEN + MAX_PASSWORD_LEN,
                      reinterpret_cast<unsigned char*>(response));
    for (int i = 0; i < RESPONSE_LEN; ++i) {
        if (response[i] == '\0') response[i]++;
    }

    rsComm_t proxy_comm = make_admin_comm("rods", "tempZone");
    std::strncpy(proxy_comm.clientUser.userName, "bob", NAME_LEN - 1);
    std::strncpy(proxy_comm.clientUser.rodsZone, "tempZone", NAME_LEN - 1);
    proxy_comm.clientUser.authInfo.authFlag = LOCAL_USER_AUTH;

    int user_priv = 0;
    int client_priv = 0;
    const char* chal_ptr = challenge;
    const char* resp_ptr = response;
    ASSERT_TRUE(call_op_comm(&proxy_comm,
                             irods::DATABASE_OP_CHECK_AUTH,
                             "native",
                             chal_ptr,
                             resp_ptr,
                             "rods#tempZone",
                             &user_priv,
                             &client_priv)
                    .ok());
    EXPECT_EQ(user_priv, LOCAL_PRIV_USER_AUTH);
    EXPECT_EQ(client_priv, LOCAL_USER_AUTH);

    // 2. Non-admin MOD_USER / MAKE_TEMP_PW / MAKE_SESSION_TOKEN restrictions
    rsComm_t bob_comm = make_user_comm("bob", "tempZone");

    // Non-admin cannot promote self to rodsadmin or alter info/comment or modify another user
    EXPECT_EQ(call_op_comm(&bob_comm, irods::DATABASE_OP_MOD_USER, "bob", "type", "rodsadmin").code(),
              CAT_INSUFFICIENT_PRIVILEGE_LEVEL);
    EXPECT_EQ(call_op_comm(&bob_comm, irods::DATABASE_OP_MOD_USER, "bob", "info", "escalated").code(),
              CAT_INSUFFICIENT_PRIVILEGE_LEVEL);
    EXPECT_EQ(call_op_comm(&bob_comm, irods::DATABASE_OP_MOD_USER, "carol", "password", "hijack").code(),
              CAT_INSUFFICIENT_PRIVILEGE_LEVEL);

    // Non-admin cannot generate temp password for rods
    char temp_pw[MAX_PASSWORD_LEN]{};
    EXPECT_EQ(call_op_comm(&bob_comm, irods::DATABASE_OP_MAKE_TEMP_PW, temp_pw, "rods").code(),
              CAT_INSUFFICIENT_PRIVILEGE_LEVEL);

    // Non-admin cannot create non-expiring session token ("expires": false or ttl_seconds: 0)
    const std::string no_exp_json =
        nlohmann::json{{"user_name", "bob"}, {"zone_name", "tempZone"}, {"expires", false}}.dump();
    char* no_exp_tok = nullptr;
    EXPECT_EQ(call_op_comm(&bob_comm,
                           irods::DATABASE_OP_MAKE_SESSION_TOKEN,
                           no_exp_json.c_str(),
                           &no_exp_tok)
                  .code(),
              CAT_INSUFFICIENT_PRIVILEGE_LEVEL);
    EXPECT_EQ(no_exp_tok, nullptr);

    // 3. CHECK_SESSION_TOKEN with iRODS 6 "session_token" JSON key & REMOVE_SESSION_TOKENS expired_only
    const std::string bob_tok_req =
        nlohmann::json{{"user_name", "bob"}, {"zone_name", "tempZone"}, {"ttl_seconds", 600}}.dump();
    char* bob_tok_raw = nullptr;
    ASSERT_TRUE(call_op_comm(&bob_comm,
                             irods::DATABASE_OP_MAKE_SESSION_TOKEN,
                             bob_tok_req.c_str(),
                             &bob_tok_raw)
                    .ok());
    ASSERT_NE(bob_tok_raw, nullptr);
    const std::string bob_tok(bob_tok_raw);
    std::free(bob_tok_raw);

    // Check using canonical iRODS 6 "session_token" key
    const std::string chk_v6_json = nlohmann::json{{"user_name", "bob"},
                                                   {"zone_name", "tempZone"},
                                                   {"auth_scheme", "native"},
                                                   {"session_token", bob_tok}}
                                        .dump();
    int valid = 0;
    ASSERT_TRUE(call_op_comm(&bob_comm, irods::DATABASE_OP_CHECK_SESSION_TOKEN, chk_v6_json.c_str(), &valid).ok());
    EXPECT_EQ(valid, 1);

    // expired_only: true MUST keep unexpired token intact
    const std::string rm_expired_json =
        nlohmann::json{{"user_name", "bob"}, {"zone_name", "tempZone"}, {"expired_only", true}}.dump();
    ASSERT_TRUE(call_op_comm(&bob_comm, irods::DATABASE_OP_REMOVE_SESSION_TOKENS, rm_expired_json.c_str()).ok());
    valid = 0;
    ASSERT_TRUE(call_op_comm(&bob_comm, irods::DATABASE_OP_CHECK_SESSION_TOKEN, chk_v6_json.c_str(), &valid).ok());
    EXPECT_EQ(valid, 1);

    // Non-admin cannot remove all users' tokens or another user's tokens
    const std::string rm_all_json = nlohmann::json{{"expired_only", false}}.dump();
    EXPECT_EQ(call_op_comm(&bob_comm, irods::DATABASE_OP_REMOVE_SESSION_TOKENS, rm_all_json.c_str()).code(),
              CAT_INSUFFICIENT_PRIVILEGE_LEVEL);
    const std::string rm_carol_json =
        nlohmann::json{{"user_name", "carol"}, {"zone_name", "tempZone"}}.dump();
    EXPECT_EQ(call_op_comm(&bob_comm, irods::DATABASE_OP_REMOVE_SESSION_TOKENS, rm_carol_json.c_str()).code(),
              CAT_INSUFFICIENT_PRIVILEGE_LEVEL);

    // Admin removing all tokens clears bob's token
    rsComm_t admin_comm = make_admin_comm("rods", "tempZone");
    ASSERT_TRUE(call_op_comm(&admin_comm, irods::DATABASE_OP_REMOVE_SESSION_TOKENS, rm_all_json.c_str()).ok());
    valid = 1;
    ASSERT_TRUE(call_op_comm(&bob_comm, irods::DATABASE_OP_CHECK_SESSION_TOKEN, chk_v6_json.c_str(), &valid).ok());
    EXPECT_EQ(valid, 0);
}

} // namespace
