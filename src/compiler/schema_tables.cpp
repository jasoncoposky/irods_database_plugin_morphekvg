#include "irods/morphekvg/schema_tables.hpp"

#include "irods/rodsGenQuery.h"

#include <array>
#include <cstddef>
#include <cstring>
#include <functional>
#include <vector>

namespace irods::morphekvg_catalog::compiler {

namespace {

using Direction = PathStep::Direction;

constexpr char ascii_upper_char(char c) noexcept {
    return (c >= 'a' && c <= 'z') ? static_cast<char>(c - ('a' - 'A')) : c;
}

bool ascii_iequals(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        if (ascii_upper_char(a[i]) != ascii_upper_char(b[i])) {
            return false;
        }
    }
    return true;
}

bool ascii_istarts_with(std::string_view str, std::string_view prefix) noexcept {
    if (str.size() < prefix.size()) {
        return false;
    }
    for (size_t i = 0; i < prefix.size(); ++i) {
        if (ascii_upper_char(str[i]) != ascii_upper_char(prefix[i])) {
            return false;
        }
    }
    return true;
}

struct RouteKey {
    std::string_view src;
    std::string_view dst;

    bool operator==(const RouteKey& o) const noexcept {
        return src == o.src && dst == o.dst;
    }
};

struct RouteKeyHash {
    size_t operator()(const RouteKey& k) const noexcept {
        const size_t h1 = std::hash<std::string_view>{}(k.src);
        const size_t h2 = std::hash<std::string_view>{}(k.dst);
        return h1 ^ (h2 + 0x9e3779b97f4a7c15ULL + (h1 << 6) + (h1 >> 2));
    }
};

const std::unordered_map<RouteKey, std::vector<PathStep>, RouteKeyHash>& routing_table() noexcept {
    static const std::unordered_map<RouteKey, std::vector<PathStep>, RouteKeyHash> kTable = {
        // DataObject routes
        {{"DataObject", "Collection"},  {{Direction::Out, "IN_COLLECTION", "Collection"}}},
        {{"DataObject", "Replica"},     {{Direction::Out, "HAS_REPLICA", "Replica"}}},
        {{"DataObject", "Resource"},    {{Direction::Out, "HAS_REPLICA", "Replica"},
                                         {Direction::Out, "STORED_ON", "Resource"}}},
        {{"DataObject", "Metadata"},    {{Direction::Out, "HAS_METADATA", "Metadata"}}},
        {{"DataObject", "Access"},      {{Direction::Out, "HAS_ACCESS", "Access"}}},
        {{"DataObject", "User"},        {{Direction::Out, "HAS_ACCESS", "Access"},
                                         {Direction::Out, "GRANTED_TO", "User"}}},
        {{"DataObject", "Group"},       {{Direction::Out, "HAS_ACCESS", "Access"},
                                         {Direction::Out, "GRANTED_TO", "User"},
                                         {Direction::Out, "MEMBER_OF", "Group"}}},
        {{"DataObject", "Zone"},        {{Direction::Out, "HAS_REPLICA", "Replica"},
                                         {Direction::Out, "STORED_ON", "Resource"},
                                         {Direction::In,  "HAS_RESC", "Zone"}}},
        {{"DataObject", "CollAccess"},  {{Direction::Out, "IN_COLLECTION", "Collection"},
                                         {Direction::Out, "HAS_ACCESS", "CollAccess"}}},
        {{"DataObject", "CollUser"},    {{Direction::Out, "IN_COLLECTION", "Collection"},
                                         {Direction::Out, "HAS_ACCESS", "CollAccess"},
                                         {Direction::Out, "GRANTED_TO", "CollUser"}}},
        {{"DataObject", "Ticket"},      {{Direction::In,  "FOR_OBJECT", "Ticket"}}},
        {{"DataObject", "Audit"},       {{Direction::In,  "AUDIT_OF", "Audit"}}},

        // Replica routes
        {{"Replica", "DataObject"},     {{Direction::In,  "HAS_REPLICA", "DataObject"}}},
        {{"Replica", "Resource"},       {{Direction::Out, "STORED_ON", "Resource"}}},
        {{"Replica", "Collection"},     {{Direction::In,  "HAS_REPLICA", "DataObject"},
                                         {Direction::Out, "IN_COLLECTION", "Collection"}}},
        {{"Replica", "Metadata"},       {{Direction::In,  "HAS_REPLICA", "DataObject"},
                                         {Direction::Out, "HAS_METADATA", "Metadata"}}},
        {{"Replica", "Access"},         {{Direction::In,  "HAS_REPLICA", "DataObject"},
                                         {Direction::Out, "HAS_ACCESS", "Access"}}},
        {{"Replica", "User"},           {{Direction::In,  "HAS_REPLICA", "DataObject"},
                                         {Direction::Out, "HAS_ACCESS", "Access"},
                                         {Direction::Out, "GRANTED_TO", "User"}}},
        {{"Replica", "Zone"},           {{Direction::Out, "STORED_ON", "Resource"},
                                         {Direction::In,  "HAS_RESC", "Zone"}}},

        // Collection routes
        {{"Collection", "DataObject"},  {{Direction::In,  "IN_COLLECTION", "DataObject"}}},
        {{"Collection", "Replica"},     {{Direction::In,  "IN_COLLECTION", "DataObject"},
                                         {Direction::Out, "HAS_REPLICA", "Replica"}}},
        {{"Collection", "Resource"},    {{Direction::In,  "IN_COLLECTION", "DataObject"},
                                         {Direction::Out, "HAS_REPLICA", "Replica"},
                                         {Direction::Out, "STORED_ON", "Resource"}}},
        {{"Collection", "Metadata"},    {{Direction::Out, "HAS_METADATA", "Metadata"}}},
        {{"Collection", "CollAccess"},  {{Direction::Out, "HAS_ACCESS", "CollAccess"}}},
        {{"Collection", "CollUser"},    {{Direction::Out, "HAS_ACCESS", "CollAccess"},
                                         {Direction::Out, "GRANTED_TO", "CollUser"}}},
        {{"Collection", "Access"},      {{Direction::Out, "HAS_ACCESS", "Access"}}},
        {{"Collection", "User"},        {{Direction::Out, "HAS_ACCESS", "Access"},
                                         {Direction::Out, "GRANTED_TO", "User"}}},
        {{"Collection", "Group"},       {{Direction::Out, "HAS_ACCESS", "CollAccess"},
                                         {Direction::Out, "GRANTED_TO", "CollUser"},
                                         {Direction::Out, "MEMBER_OF", "Group"}}},
        {{"Collection", "Zone"},        {{Direction::In,  "HAS_ROOT_COLL", "Zone"}}},
        {{"Collection", "Ticket"},      {{Direction::In,  "FOR_OBJECT", "Ticket"}}},

        // CollAccess / CollUser routes
        {{"CollAccess", "CollUser"},    {{Direction::Out, "GRANTED_TO", "CollUser"}}},
        {{"CollUser",   "CollAccess"},  {{Direction::In,  "GRANTED_TO", "CollAccess"}}},
        {{"CollAccess", "Collection"},  {{Direction::In,  "HAS_ACCESS", "Collection"}}},
        {{"CollUser",   "Collection"},  {{Direction::In,  "GRANTED_TO", "CollAccess"},
                                         {Direction::In,  "HAS_ACCESS", "Collection"}}},
        {{"CollUser",   "Group"},       {{Direction::Out, "MEMBER_OF", "Group"}}},

        // User routes
        {{"User", "Access"},            {{Direction::In,  "GRANTED_TO", "Access"}}},
        {{"User", "DataObject"},        {{Direction::In,  "GRANTED_TO", "Access"},
                                         {Direction::In,  "HAS_ACCESS", "DataObject"}}},
        {{"User", "Collection"},        {{Direction::In,  "GRANTED_TO", "Access"},
                                         {Direction::In,  "HAS_ACCESS", "Collection"}}},
        {{"User", "Replica"},           {{Direction::In,  "GRANTED_TO", "Access"},
                                         {Direction::In,  "HAS_ACCESS", "DataObject"},
                                         {Direction::Out, "HAS_REPLICA", "Replica"}}},
        {{"User", "Resource"},          {{Direction::In,  "GRANTED_TO", "Access"},
                                         {Direction::In,  "HAS_ACCESS", "DataObject"},
                                         {Direction::Out, "HAS_REPLICA", "Replica"},
                                         {Direction::Out, "STORED_ON", "Resource"}}},
        {{"User", "Zone"},              {{Direction::In,  "HAS_USER", "Zone"}}},
        {{"User", "Group"},             {{Direction::Out, "MEMBER_OF", "Group"}}},
        {{"User", "Metadata"},          {{Direction::Out, "HAS_METADATA", "Metadata"}}},
        {{"User", "Ticket"},            {{Direction::In,  "OWNED_BY", "Ticket"}}},
        {{"User", "Quota"},             {{Direction::In,  "LIMITS", "Quota"}}},
        {{"User", "Audit"},             {{Direction::In,  "BY_USER", "Audit"}}},
        {{"User", "MSRVC"},             {{Direction::In,  "OWNED_BY", "MSRVC"}}},
        {{"User", "Rule"},              {{Direction::In,  "OWNED_BY", "Rule"}}},

        // Group routes
        {{"Group", "User"},             {{Direction::In,  "MEMBER_OF", "User"}}},
        {{"Group", "Access"},           {{Direction::In,  "MEMBER_OF", "User"},
                                         {Direction::In,  "GRANTED_TO", "Access"}}},
        {{"Group", "DataObject"},       {{Direction::In,  "MEMBER_OF", "User"},
                                         {Direction::In,  "GRANTED_TO", "Access"},
                                         {Direction::In,  "HAS_ACCESS", "DataObject"}}},
        {{"Group", "Collection"},       {{Direction::In,  "MEMBER_OF", "User"},
                                         {Direction::In,  "GRANTED_TO", "Access"},
                                         {Direction::In,  "HAS_ACCESS", "Collection"}}},
        {{"Group", "Replica"},          {{Direction::In,  "MEMBER_OF", "User"},
                                         {Direction::In,  "GRANTED_TO", "Access"},
                                         {Direction::In,  "HAS_ACCESS", "DataObject"},
                                         {Direction::Out, "HAS_REPLICA", "Replica"}}},
        {{"Group", "Metadata"},         {{Direction::Out, "HAS_METADATA", "Metadata"}}},
        {{"Group", "Zone"},             {{Direction::In,  "HAS_USER", "Zone"}}},

        // Access routes
        {{"Access", "User"},            {{Direction::Out, "GRANTED_TO", "User"}}},
        {{"Access", "DataObject"},      {{Direction::In,  "HAS_ACCESS", "DataObject"}}},
        {{"Access", "Collection"},      {{Direction::In,  "HAS_ACCESS", "Collection"}}},
        {{"Access", "Resource"},        {{Direction::In,  "HAS_ACCESS", "Resource"}}},
        {{"Access", "Group"},           {{Direction::Out, "GRANTED_TO", "User"},
                                         {Direction::Out, "MEMBER_OF", "Group"}}},

        // Metadata routes
        {{"Metadata", "DataObject"},    {{Direction::In,  "HAS_METADATA", "DataObject"}}},
        {{"Metadata", "Collection"},    {{Direction::In,  "HAS_METADATA", "Collection"}}},
        {{"Metadata", "User"},          {{Direction::In,  "HAS_METADATA", "User"}}},
        {{"Metadata", "Resource"},      {{Direction::In,  "HAS_METADATA", "Resource"}}},
        {{"Metadata", "Zone"},          {{Direction::In,  "HAS_METADATA", "Zone"}}},
        {{"Metadata", "Replica"},       {{Direction::In,  "HAS_METADATA", "DataObject"},
                                         {Direction::Out, "HAS_REPLICA", "Replica"}}},

        // Resource routes
        {{"Resource", "Replica"},       {{Direction::In,  "STORED_ON", "Replica"}}},
        {{"Resource", "DataObject"},    {{Direction::In,  "STORED_ON", "Replica"},
                                         {Direction::In,  "HAS_REPLICA", "DataObject"}}},
        {{"Resource", "Collection"},    {{Direction::In,  "STORED_ON", "Replica"},
                                         {Direction::In,  "HAS_REPLICA", "DataObject"},
                                         {Direction::Out, "IN_COLLECTION", "Collection"}}},
        {{"Resource", "Metadata"},      {{Direction::Out, "HAS_METADATA", "Metadata"}}},
        {{"Resource", "Zone"},          {{Direction::In,  "HAS_RESC", "Zone"}}},
        {{"Resource", "Access"},        {{Direction::Out, "HAS_ACCESS", "Access"}}},
        {{"Resource", "User"},          {{Direction::Out, "HAS_ACCESS", "Access"},
                                         {Direction::Out, "GRANTED_TO", "User"}}},
        {{"Resource", "Quota"},         {{Direction::In,  "ON_RESC", "Quota"}}},
        {{"Resource", "ServerLoad"},    {{Direction::In,  "LOAD_ON", "ServerLoad"}}},

        // Zone routes
        {{"Zone", "Collection"},        {{Direction::Out, "HAS_ROOT_COLL", "Collection"}}},
        {{"Zone", "DataObject"},        {{Direction::Out, "HAS_ROOT_COLL", "Collection"},
                                         {Direction::In,  "IN_COLLECTION", "DataObject"}}},
        {{"Zone", "Replica"},           {{Direction::Out, "HAS_ROOT_COLL", "Collection"},
                                         {Direction::In,  "IN_COLLECTION", "DataObject"},
                                         {Direction::Out, "HAS_REPLICA", "Replica"}}},
        {{"Zone", "User"},              {{Direction::Out, "HAS_USER", "User"}}},
        {{"Zone", "Resource"},          {{Direction::Out, "HAS_RESC", "Resource"}}},
        {{"Zone", "Metadata"},          {{Direction::Out, "HAS_METADATA", "Metadata"}}},
        {{"Zone", "Rule"},              {{Direction::Out, "HAS_RULE", "Rule"}}},

        // Rule / Ticket / Audit / ServerLoad / Quota / MSRVC routes
        {{"Rule",       "Zone"},        {{Direction::In,  "HAS_RULE", "Zone"}}},
        {{"Rule",       "User"},        {{Direction::Out, "OWNED_BY", "User"}}},
        {{"Ticket",     "DataObject"},  {{Direction::Out, "FOR_OBJECT", "DataObject"}}},
        {{"Ticket",     "Collection"},  {{Direction::Out, "FOR_OBJECT", "Collection"}}},
        {{"Ticket",     "User"},        {{Direction::Out, "OWNED_BY", "User"}}},
        {{"Audit",      "DataObject"},  {{Direction::Out, "AUDIT_OF", "DataObject"}}},
        {{"Audit",      "User"},        {{Direction::Out, "BY_USER", "User"}}},
        {{"ServerLoad", "Resource"},    {{Direction::Out, "LOAD_ON", "Resource"}}},
        {{"Quota",      "User"},        {{Direction::Out, "LIMITS", "User"}}},
        {{"Quota",      "Resource"},    {{Direction::Out, "ON_RESC", "Resource"}}},
        {{"MSRVC",      "User"},        {{Direction::Out, "OWNED_BY", "User"}}},
        {{"MSRVC",      "Access"},      {{Direction::Out, "HAS_ACCESS", "Access"}}},
    };
    return kTable;
}

} // namespace

std::string ascii_to_upper(std::string_view input) {
    std::string out;
    out.reserve(input.size());
    for (const char c : input) {
        out.push_back(ascii_upper_char(c));
    }
    return out;
}

const std::unordered_map<int, GraphMap>& column_id_map() noexcept {
    static const std::unordered_map<int, GraphMap> kColumnMap = {
        // DataObject & Replica
        {COL_D_DATA_ID,         {"DataObject", "id",  true}},
        {COL_D_COLL_ID,         {"Collection", "id",  true}},
        {COL_DATA_NAME,         {"DataObject", "n",   false}},
        {COL_DATA_REPL_NUM,     {"Replica",    "rn",  true}},
        {COL_DATA_VERSION,      {"DataObject", "v",   false}},
        {COL_DATA_TYPE_NAME,    {"DataObject", "t",   false}},
        {COL_DATA_SIZE,         {"Replica",    "sz",  true}},
        {COL_D_RESC_NAME,       {"Resource",   "n",   false}},
        {COL_D_DATA_PATH,       {"Replica",    "pp",  false}},
        {COL_D_OWNER_NAME,      {"DataObject", "own", false}},
        {COL_D_OWNER_ZONE,      {"DataObject", "oz",  false}},
        {COL_D_REPL_STATUS,     {"Replica",    "st",  false}},
        {COL_D_DATA_STATUS,     {"Replica",    "st",  false}},
        {COL_D_DATA_CHECKSUM,   {"Replica",    "cs",  false}},
        {COL_D_EXPIRY,          {"DataObject", "exp", false}},
        {COL_D_MAP_ID,          {"DataObject", "mid", true}},
        {COL_D_COMMENTS,        {"DataObject", "c",   false}},
        {COL_D_CREATE_TIME,     {"DataObject", "ct",  false}},
        {COL_D_MODIFY_TIME,     {"Replica",    "mt",  false}},
        {COL_DATA_MODE,         {"DataObject", "m",   false}},
        {COL_D_RESC_HIER,       {"Replica",    "rh",  false}},
        {COL_D_RESC_ID,         {"Replica",    "rid", true}},
        {COL_D_ACCESS_TIME,     {"Replica",    "at",  false}},

        // Collection
        {COL_COLL_ID,           {"Collection", "id",  true}},
        {COL_COLL_NAME,         {"Collection", "n",   false}},
        {COL_COLL_PARENT_NAME,  {"Collection", "pn",  false}},
        {COL_COLL_OWNER_NAME,   {"Collection", "own", false}},
        {COL_COLL_OWNER_ZONE,   {"Collection", "oz",  false}},
        {COL_COLL_MAP_ID,       {"Collection", "mid", true}},
        {COL_COLL_INHERITANCE,  {"Collection", "inh", false}},
        {COL_COLL_COMMENTS,     {"Collection", "c",   false}},
        {COL_COLL_CREATE_TIME,  {"Collection", "ct",  false}},
        {COL_COLL_MODIFY_TIME,  {"Collection", "mt",  false}},
        {COL_COLL_TYPE,         {"Collection", "t",   false}},
        {COL_COLL_INFO1,        {"Collection", "i1",  false}},
        {COL_COLL_INFO2,        {"Collection", "i2",  false}},

        // User & Group
        {COL_USER_ID,           {"User",       "id",  true}},
        {COL_USER_NAME,         {"User",       "n",   false}},
        {COL_USER_TYPE,         {"User",       "t",   false}},
        {COL_USER_ZONE,         {"User",       "z",   false}},
        {COL_USER_INFO,         {"User",       "i",   false}},
        {COL_USER_COMMENT,      {"User",       "c",   false}},
        {COL_USER_CREATE_TIME,  {"User",       "ct",  false}},
        {COL_USER_MODIFY_TIME,  {"User",       "mt",  false}},
        {COL_USER_DN,           {"User",       "dn",  false}},
        {COL_USER_GROUP_ID,     {"Group",      "id",  true}},
        {COL_USER_GROUP_NAME,   {"Group",      "n",   false}},

        // Resource
        {COL_R_RESC_ID,         {"Resource",   "id",  true}},
        {COL_R_RESC_NAME,       {"Resource",   "n",   false}},
        {COL_R_ZONE_NAME,       {"Resource",   "z",   false}},
        {COL_R_TYPE_NAME,       {"Resource",   "t",   false}},
        {COL_R_CLASS_NAME,      {"Resource",   "cl",  false}},
        {COL_R_LOC,             {"Resource",   "loc", false}},
        {COL_R_VAULT_PATH,      {"Resource",   "vp",  false}},
        {COL_R_FREE_SPACE,      {"Resource",   "fs",  false}},
        {COL_R_FREE_SPACE_TIME, {"Resource",   "fst", false}},
        {COL_R_RESC_INFO,       {"Resource",   "i",   false}},
        {COL_R_RESC_COMMENT,    {"Resource",   "c",   false}},
        {COL_R_CREATE_TIME,     {"Resource",   "ct",  false}},
        {COL_R_MODIFY_TIME,     {"Resource",   "mt",  false}},
        {COL_R_RESC_STATUS,     {"Resource",   "st",  true}},
        {COL_R_RESC_CHILDREN,   {"Resource",   "ch",  false}},
        {COL_R_RESC_CONTEXT,    {"Resource",   "ctx", false}},
        {COL_R_RESC_PARENT,     {"Resource",   "p",   false}},
        {COL_R_RESC_PARENT_CONTEXT, {"Resource", "pc", false}},

        // Zone
        {COL_ZONE_ID,           {"Zone",       "id",  true}},
        {COL_ZONE_NAME,         {"Zone",       "n",   false}},
        {COL_ZONE_TYPE,         {"Zone",       "t",   false}},
        {COL_ZONE_CONNECTION,   {"Zone",       "conn",false}},
        {COL_ZONE_COMMENT,      {"Zone",       "c",   false}},
        {COL_ZONE_CREATE_TIME,  {"Zone",       "ct",  false}},
        {COL_ZONE_MODIFY_TIME,  {"Zone",       "mt",  false}},

        // Metadata (AVUs)
        {COL_META_DATA_ATTR_NAME,  {"Metadata", "a",  false}},
        {COL_META_DATA_ATTR_VALUE, {"Metadata", "v",  false}},
        {COL_META_DATA_ATTR_UNITS, {"Metadata", "u",  false}},
        {COL_META_DATA_ATTR_ID,    {"Metadata", "id", true}},
        {COL_META_DATA_CREATE_TIME,{"Metadata", "ct", false}},
        {COL_META_DATA_MODIFY_TIME,{"Metadata", "mt", false}},
        {COL_META_COLL_ATTR_NAME,  {"Metadata", "a",  false}},
        {COL_META_COLL_ATTR_VALUE, {"Metadata", "v",  false}},
        {COL_META_COLL_ATTR_UNITS, {"Metadata", "u",  false}},
        {COL_META_COLL_ATTR_ID,    {"Metadata", "id", true}},
        {COL_META_COLL_CREATE_TIME,{"Metadata", "ct", false}},
        {COL_META_COLL_MODIFY_TIME,{"Metadata", "mt", false}},
        {COL_META_RESC_ATTR_NAME,  {"Metadata", "a",  false}},
        {COL_META_RESC_ATTR_VALUE, {"Metadata", "v",  false}},
        {COL_META_RESC_ATTR_UNITS, {"Metadata", "u",  false}},
        {COL_META_RESC_ATTR_ID,    {"Metadata", "id", true}},
        {COL_META_RESC_CREATE_TIME,{"Metadata", "ct", false}},
        {COL_META_RESC_MODIFY_TIME,{"Metadata", "mt", false}},
        {COL_META_USER_ATTR_NAME,  {"Metadata", "a",  false}},
        {COL_META_USER_ATTR_VALUE, {"Metadata", "v",  false}},
        {COL_META_USER_ATTR_UNITS, {"Metadata", "u",  false}},
        {COL_META_USER_ATTR_ID,    {"Metadata", "id", true}},
        {COL_META_USER_CREATE_TIME,{"Metadata", "ct", false}},
        {COL_META_USER_MODIFY_TIME,{"Metadata", "mt", false}},

        // Access
        {COL_DATA_ACCESS_TYPE,     {"Access",     "l",       false}},
        {COL_DATA_ACCESS_NAME,     {"Access",     "l",       false}},
        {COL_DATA_TOKEN_NAMESPACE, {"Access",     "t",       false}},
        {COL_DATA_ACCESS_USER_ID,  {"Access",     "user_id", true}},
        {COL_DATA_ACCESS_DATA_ID,  {"DataObject", "id",      true}},
        {COL_COLL_ACCESS_TYPE,     {"CollAccess", "l",       false}},
        {COL_COLL_ACCESS_NAME,     {"CollAccess", "l",       false}},
        {COL_COLL_TOKEN_NAMESPACE, {"CollAccess", "t",       false}},
        {COL_COLL_ACCESS_USER_ID,  {"CollAccess", "user_id", true}},
        {COL_COLL_ACCESS_COLL_ID,  {"Collection", "id",      true}},
        {COL_COLL_USER_NAME,       {"CollUser",   "n",       false}},
        {COL_COLL_USER_ZONE,       {"CollUser",   "z",       false}},
        {COL_DATA_USER_NAME,       {"User",       "n",       false}},
        {COL_DATA_USER_ZONE,       {"User",       "z",       false}},

        // Rule Exec
        {COL_RULE_EXEC_ID,                 {"Rule", "id",   true}},
        {COL_RULE_EXEC_NAME,               {"Rule", "n",    false}},
        {COL_RULE_EXEC_REI_FILE_PATH,      {"Rule", "rfp",  false}},
        {COL_RULE_EXEC_USER_NAME,          {"Rule", "un",   false}},
        {COL_RULE_EXEC_ADDRESS,            {"Rule", "addr", false}},
        {COL_RULE_EXEC_TIME,               {"Rule", "et",   false}},
        {COL_RULE_EXEC_FREQUENCY,          {"Rule", "freq", false}},
        {COL_RULE_EXEC_PRIORITY,           {"Rule", "pri",  false}},
        {COL_RULE_EXEC_ESTIMATED_EXE_TIME, {"Rule", "est",  false}},
        {COL_RULE_EXEC_NOTIFICATION_ADDR,  {"Rule", "na",   false}},
        {COL_RULE_EXEC_LAST_EXE_TIME,      {"Rule", "let",  false}},
        {COL_RULE_EXEC_STATUS,             {"Rule", "st",   false}},
        {COL_RULE_EXEC_CONTEXT,            {"Rule", "ctx",  false}},
        {COL_RULE_EXEC_LOCK_HOST,          {"Rule", "lh",   false}},
        {COL_RULE_EXEC_LOCK_HOST_PID,      {"Rule", "lhp",  false}},
        {COL_RULE_EXEC_LOCK_TIME,          {"Rule", "lt",   false}},

        // Token
        {COL_TOKEN_NAMESPACE,  {"Token", "ns", false}},
        {COL_TOKEN_ID,         {"Token", "id", true}},
        {COL_TOKEN_NAME,       {"Token", "n",  false}},
        {COL_TOKEN_VALUE,      {"Token", "v",  false}},
        {COL_TOKEN_VALUE2,     {"Token", "v2", false}},
        {COL_TOKEN_VALUE3,     {"Token", "v3", false}},
        {COL_TOKEN_COMMENT,    {"Token", "c",  false}},

        // Quota
        {COL_QUOTA_USER_ID,    {"Quota",    "uid", true}},
        {COL_QUOTA_RESC_ID,    {"Resource", "id",  true}},
        {COL_QUOTA_LIMIT,      {"Quota",    "l",   true}},
        {COL_QUOTA_OVER,       {"Quota",    "o",   true}},
        {COL_QUOTA_USAGE,      {"Quota",    "u",   true}},

        // Ticket
        {COL_TICKET_ID,               {"Ticket", "id",  true}},
        {COL_TICKET_STRING,           {"Ticket", "s",   false}},
        {COL_TICKET_TYPE,             {"Ticket", "t",   false}},
        {COL_TICKET_USER_ID,          {"Ticket", "uid", true}},
        {COL_TICKET_OBJECT_ID,        {"Ticket", "oid", true}},
        {COL_TICKET_OBJECT_TYPE,      {"Ticket", "ot",  false}},
        {COL_TICKET_USES_LIMIT,       {"Ticket", "ul",  true}},
        {COL_TICKET_USES_COUNT,       {"Ticket", "uc",  true}},
        {COL_TICKET_WRITE_FILE_COUNT, {"Ticket", "wfc", true}},
        {COL_TICKET_WRITE_FILE_LIMIT, {"Ticket", "wfl", true}},
        {COL_TICKET_WRITE_BYTE_COUNT, {"Ticket", "wbc", true}},
        {COL_TICKET_WRITE_BYTE_LIMIT, {"Ticket", "wbl", true}},
        {COL_TICKET_EXPIRY_TS,        {"Ticket", "ex",  false}},
    };
    return kColumnMap;
}

const std::unordered_map<std::string_view, GraphMap>& column_name_map() noexcept {
    static const std::unordered_map<std::string_view, GraphMap> kNameMap = {
        // DataObject & Replica
        {"DATA_ID",                  {"DataObject", "id",  true}},
        {"DATA_COLL_ID",             {"Collection", "id",  true}},
        {"DATA_NAME",                {"DataObject", "n",   false}},
        {"DATA_SIZE",                {"Replica",    "sz",  true}},
        {"DATA_MODE",                {"DataObject", "m",   false}},
        {"DATA_VERSION",             {"DataObject", "v",   false}},
        {"DATA_TYPE_NAME",           {"DataObject", "t",   false}},
        {"DATA_OWNER_NAME",          {"DataObject", "own", false}},
        {"DATA_OWNER_ZONE",          {"DataObject", "oz",  false}},
        {"DATA_CREATE_TIME",         {"DataObject", "ct",  false}},
        {"DATA_MODIFY_TIME",         {"Replica",    "mt",  false}},
        {"DATA_CHECKSUM",            {"Replica",    "cs",  false}},
        {"DATA_EXPIRY",              {"DataObject", "exp", false}},
        {"DATA_MAP_ID",              {"DataObject", "mid", true}},
        {"DATA_COMMENTS",            {"DataObject", "c",   false}},
        {"DATA_RESC_NAME",           {"Resource",   "n",   false}},
        {"D_RESC_NAME",              {"Resource",   "n",   false}},
        {"DATA_STATUS",              {"Replica",    "st",  false}},
        {"DATA_DATA_STATUS",         {"Replica",    "st",  false}},
        {"D_RESC_ID",                {"Replica",    "rid", true}},
        {"DATA_RESC_ID",             {"Replica",    "rid", true}},
        {"DATA_REPL_NUM",            {"Replica",    "rn",  true}},
        {"DATA_PATH",                {"Replica",    "pp",  false}},
        {"DATA_REPL_STATUS",         {"Replica",    "st",  false}},
        {"D_RESC_HIER",              {"Replica",    "rh",  false}},
        {"DATA_RESC_HIER",           {"Replica",    "rh",  false}},
        {"DATA_ACCESS_TIME",         {"Replica",    "at",  false}},
        {"ACCESS_TS",                {"Replica",    "at",  false}},
        {"DATA_IS_DIRTY",            {"Replica",    "st",  false}},
        {"RESC_GROUP_NAME",          {"Resource",   "n",   false}},
        {"DATA_RESC_GROUP_NAME",     {"Resource",   "n",   false}},

        // Collection
        {"COLL_ID",                  {"Collection", "id",  true}},
        {"COLL_NAME",                {"Collection", "n",   false}},
        {"COLL_PARENT_NAME",         {"Collection", "pn",  false}},
        {"COLL_OWNER_NAME",          {"Collection", "own", false}},
        {"COLL_OWNER_ZONE",          {"Collection", "oz",  false}},
        {"COLL_MAP_ID",              {"Collection", "mid", true}},
        {"COLL_INHERITANCE",         {"Collection", "inh", false}},
        {"COLL_COMMENTS",            {"Collection", "c",   false}},
        {"COLL_CREATE_TIME",         {"Collection", "ct",  false}},
        {"COLL_MODIFY_TIME",         {"Collection", "mt",  false}},
        {"COLL_TYPE",                {"Collection", "t",   false}},
        {"COLL_INFO1",               {"Collection", "i1",  false}},
        {"COLL_INFO2",               {"Collection", "i2",  false}},
        {"COLL_INFO_1",              {"Collection", "i1",  false}},
        {"COLL_INFO_2",              {"Collection", "i2",  false}},

        // User & Group
        {"USER_ID",                  {"User",       "id",  true}},
        {"USER_NAME",                {"User",       "n",   false}},
        {"USER_TYPE",                {"User",       "t",   false}},
        {"USER_ZONE",                {"User",       "z",   false}},
        {"USER_INFO",                {"User",       "i",   false}},
        {"USER_COMMENT",             {"User",       "c",   false}},
        {"USER_CREATE_TIME",         {"User",       "ct",  false}},
        {"USER_MODIFY_TIME",         {"User",       "mt",  false}},
        {"USER_DN",                  {"User",       "dn",  false}},
        {"USER_AUTH_ID",             {"User",       "id",  true}},
        {"USER_DN_INVALID",          {"User",       "c",   false}},
        {"USER_GROUP_ID",            {"Group",      "id",  true}},
        {"USER_GROUP_NAME",          {"Group",      "n",   false}},

        // Resource
        {"RESC_ID",                  {"Resource",   "id",  true}},
        {"RESC_NAME",                {"Resource",   "n",   false}},
        {"RESC_ZONE_NAME",           {"Resource",   "z",   false}},
        {"RESC_TYPE_NAME",           {"Resource",   "t",   false}},
        {"RESC_CLASS_NAME",          {"Resource",   "cl",  false}},
        {"RESC_LOC",                 {"Resource",   "loc", false}},
        {"RESC_HOSTNAME",            {"Resource",   "loc", false}},
        {"RESC_VAULT_PATH",          {"Resource",   "vp",  false}},
        {"RESC_FREE_SPACE",          {"Resource",   "fs",  false}},
        {"RESC_FREE_SPACE_TIME",     {"Resource",   "fst", false}},
        {"RESC_INFO",                {"Resource",   "i",   false}},
        {"RESC_COMMENT",             {"Resource",   "c",   false}},
        {"RESC_STATUS",              {"Resource",   "st",  true}},
        {"RESC_CHILDREN",            {"Resource",   "ch",  false}},
        {"RESC_CONTEXT",             {"Resource",   "ctx", false}},
        {"RESC_PARENT",              {"Resource",   "p",   false}},
        {"RESC_PARENT_ID",           {"Resource",   "p",   false}},
        {"RESC_PARENT_CONTEXT",      {"Resource",   "pc",  false}},
        {"RESC_CREATE_TIME",         {"Resource",   "ct",  false}},
        {"RESC_MODIFY_TIME",         {"Resource",   "mt",  false}},
        {"RESC_MODIFY_TIME_MILLIS",  {"Resource",   "mt_ms", true}},

        // Zone
        {"ZONE_ID",                  {"Zone",       "id",  true}},
        {"ZONE_NAME",                {"Zone",       "n",   false}},
        {"ZONE_TYPE",                {"Zone",       "t",   false}},
        {"ZONE_TYPE_NAME",           {"Zone",       "t",   false}},
        {"ZONE_CONNECTION",          {"Zone",       "conn",false}},
        {"ZONE_CONN_STRING",         {"Zone",       "conn",false}},
        {"ZONE_COMMENT",             {"Zone",       "c",   false}},
        {"ZONE_CREATE_TIME",         {"Zone",       "ct",  false}},
        {"ZONE_MODIFY_TIME",         {"Zone",       "mt",  false}},

        // Metadata (AVUs)
        {"META_DATA_ATTR_NAME",            {"Metadata", "a",  false}},
        {"META_DATA_ATTR_VALUE",           {"Metadata", "v",  false}},
        {"META_DATA_ATTR_UNITS",           {"Metadata", "u",  false}},
        {"META_DATA_ATTR_ID",              {"Metadata", "id", true}},
        {"META_DATA_CREATE_TIME",          {"Metadata", "ct", false}},
        {"META_DATA_MODIFY_TIME",          {"Metadata", "mt", false}},
        {"META_DATA_ATTACHED_CREATE_TIME", {"Metadata", "ct", false}},
        {"META_DATA_ATTACHED_MODIFY_TIME", {"Metadata", "mt", false}},

        {"META_COLL_ATTR_NAME",            {"Metadata", "a",  false}},
        {"META_COLL_ATTR_VALUE",           {"Metadata", "v",  false}},
        {"META_COLL_ATTR_UNITS",           {"Metadata", "u",  false}},
        {"META_COLL_ATTR_ID",              {"Metadata", "id", true}},
        {"META_COLL_CREATE_TIME",          {"Metadata", "ct", false}},
        {"META_COLL_MODIFY_TIME",          {"Metadata", "mt", false}},
        {"META_COLL_ATTACHED_CREATE_TIME", {"Metadata", "ct", false}},
        {"META_COLL_ATTACHED_MODIFY_TIME", {"Metadata", "mt", false}},

        {"META_RESC_ATTR_NAME",            {"Metadata", "a",  false}},
        {"META_RESC_ATTR_VALUE",           {"Metadata", "v",  false}},
        {"META_RESC_ATTR_UNITS",           {"Metadata", "u",  false}},
        {"META_RESC_ATTR_ID",              {"Metadata", "id", true}},
        {"META_RESC_CREATE_TIME",          {"Metadata", "ct", false}},
        {"META_RESC_MODIFY_TIME",          {"Metadata", "mt", false}},
        {"META_RESC_ATTACHED_CREATE_TIME", {"Metadata", "ct", false}},
        {"META_RESC_ATTACHED_MODIFY_TIME", {"Metadata", "mt", false}},

        {"META_USER_ATTR_NAME",            {"Metadata", "a",  false}},
        {"META_USER_ATTR_VALUE",           {"Metadata", "v",  false}},
        {"META_USER_ATTR_UNITS",           {"Metadata", "u",  false}},
        {"META_USER_ATTR_ID",              {"Metadata", "id", true}},
        {"META_USER_CREATE_TIME",          {"Metadata", "ct", false}},
        {"META_USER_MODIFY_TIME",          {"Metadata", "mt", false}},
        {"META_USER_ATTACHED_CREATE_TIME", {"Metadata", "ct", false}},
        {"META_USER_ATTACHED_MODIFY_TIME", {"Metadata", "mt", false}},

        // Access Control
        {"DATA_ACCESS_NAME",         {"Access",     "l",       false}},
        {"DATA_ACCESS_TYPE",         {"Access",     "l",       false}},
        {"DATA_ACCESS_PERM_NAME",    {"Access",     "l",       false}},
        {"DATA_ACCESS_PERM_ID",      {"Access",     "l",       false}},
        {"COLL_ACCESS_NAME",         {"CollAccess", "l",       false}},
        {"COLL_ACCESS_TYPE",         {"CollAccess", "l",       false}},
        {"COLL_ACCESS_PERM_NAME",    {"CollAccess", "l",       false}},
        {"COLL_ACCESS_PERM_ID",      {"CollAccess", "l",       false}},
        {"DATA_TOKEN_NAMESPACE",     {"Access",     "t",       false}},
        {"COLL_TOKEN_NAMESPACE",     {"CollAccess", "t",       false}},
        {"DATA_ACCESS_DATA_ID",      {"DataObject", "id",      true}},
        {"COLL_ACCESS_COLL_ID",      {"Collection", "id",      true}},
        {"COLL_COLL_ACCESS_COLL_ID", {"Collection", "id",      true}},
        {"DATA_ACCESS_USER_ID",      {"Access",     "user_id", true}},
        {"DATA_ACCESS_USER_NAME",    {"User",       "n",       false}},
        {"DATA_ACCESS_USER_ZONE",    {"User",       "z",       false}},
        {"DATA_ACCESS_USER_TYPE",    {"User",       "t",       false}},
        {"COLL_ACCESS_USER_ID",      {"CollAccess", "user_id", true}},
        {"COLL_ACCESS_USER_NAME",    {"CollUser",   "n",       false}},
        {"COLL_ACCESS_USER_ZONE",    {"CollUser",   "z",       false}},
        {"COLL_ACCESS_USER_TYPE",    {"CollUser",   "t",       false}},
        {"COLL_USER_NAME",           {"CollUser",   "n",       false}},
        {"COLL_USER_ZONE",           {"CollUser",   "z",       false}},
        {"COLL_ZONE_NAME",           {"CollUser",   "z",       false}},
        {"DATA_USER_NAME",           {"User",       "n",       false}},
        {"DATA_USER_ZONE",           {"User",       "z",       false}},
        {"DATA_ZONE_NAME",           {"User",       "z",       false}},
        {"RESC_ACCESS_TYPE",         {"Access",     "l",       false}},
        {"RESC_ACCESS_NAME",         {"Access",     "l",       false}},
        {"RESC_TOKEN_NAMESPACE",     {"Access",     "t",       false}},
        {"RESC_ACCESS_USER_ID",      {"Access",     "user_id", true}},
        {"RESC_ACCESS_RESC_ID",      {"Resource",   "id",      true}},
        {"RESC_USER_NAME",           {"User",       "n",       false}},
        {"RESC_USER_ZONE",           {"User",       "z",       false}},

        // Ticket
        {"TICKET_ID",                      {"Ticket",     "id",  true}},
        {"TICKET_STRING",                  {"Ticket",     "s",   false}},
        {"TICKET_TYPE",                    {"Ticket",     "t",   false}},
        {"TICKET_USES_LIMIT",              {"Ticket",     "ul",  true}},
        {"TICKET_USES_COUNT",              {"Ticket",     "uc",  true}},
        {"TICKET_EXPIRY_TS",               {"Ticket",     "ex",  false}},
        {"TICKET_EXPIRY_TIME",             {"Ticket",     "ex",  false}},
        {"TICKET_EXPIRY",                  {"Ticket",     "ex",  false}},
        {"TICKET_CREATE_TIME",             {"Ticket",     "ct",  false}},
        {"TICKET_MODIFY_TIME",             {"Ticket",     "mt",  false}},
        {"TICKET_WRITE_FILE_COUNT",        {"Ticket",     "wfc", true}},
        {"TICKET_WRITE_FILE_LIMIT",        {"Ticket",     "wfl", true}},
        {"TICKET_WRITE_BYTE_COUNT",        {"Ticket",     "wbc", true}},
        {"TICKET_WRITE_BYTE_LIMIT",        {"Ticket",     "wbl", true}},
        {"TICKET_DATA_NAME",               {"DataObject", "n",   false}},
        {"TICKET_COLL_NAME",               {"Collection", "n",   false}},
        {"TICKET_OWNER_NAME",              {"User",       "n",   false}},
        {"TICKET_ALLOWED_HOST_TICKET_ID",  {"Ticket",     "id",  true}},
        {"TICKET_ALLOWED_HOST",            {"Ticket",     "h",   false}},
        {"TICKET_ALLOWED_USER_TICKET_ID",  {"Ticket",     "id",  true}},
        {"TICKET_ALLOWED_USER_NAME",       {"User",       "n",   false}},
        {"TICKET_ALLOWED_GROUP_TICKET_ID", {"Ticket",     "id",  true}},
        {"TICKET_ALLOWED_GROUP_NAME",      {"User",       "n",   false}},
        {"TICKET_USER_ID",                 {"Ticket",     "uid", true}},
        {"TICKET_OBJECT_ID",               {"Ticket",     "oid", true}},
        {"TICKET_OBJECT_TYPE",             {"Ticket",     "ot",  false}},
        {"TICKET_DATA_COLL_NAME",          {"DataObject", "pn",  false}},
        {"TICKET_OWNER_ZONE",              {"User",       "z",   false}},

        // Microservices
        {"MSRVC_ID",                 {"MSRVC",  "id",   true}},
        {"MSRVC_NAME",               {"MSRVC",  "n",    false}},
        {"MSRVC_SIGNATURE",          {"MSRVC",  "s",    false}},
        {"MSRVC_DOXYGEN",            {"MSRVC",  "d",    false}},
        {"MSRVC_VARIATIONS",         {"MSRVC",  "v",    false}},
        {"MSRVC_STATUS",             {"MSRVC",  "st",   false}},
        {"MSRVC_OWNER_NAME",         {"User",   "n",    false}},
        {"MSRVC_OWNER_ZONE",         {"User",   "z",    false}},
        {"MSRVC_COMMENT",            {"MSRVC",  "c",    false}},
        {"MSRVC_CREATE_TIME",        {"MSRVC",  "ct",   false}},
        {"MSRVC_MODIFY_TIME",        {"MSRVC",  "mt",   false}},
        {"MSRVC_VERSION",            {"MSRVC",  "ver",  false}},
        {"MSRVC_HOST",               {"MSRVC",  "h",    false}},
        {"MSRVC_LOCATION",           {"MSRVC",  "l",    false}},
        {"MSRVC_LANGUAGE",           {"MSRVC",  "lang", false}},
        {"MSRVC_TYPE_NAME",          {"MSRVC",  "t",    false}},
        {"MSRVC_MODULE_NAME",        {"MSRVC",  "mod",  false}},
        {"MSRVC_VER_OWNER_NAME",     {"MSRVC",  "vo",   false}},
        {"MSRVC_VER_OWNER_ZONE",     {"MSRVC",  "vz",   false}},
        {"MSRVC_VER_COMMENT",        {"MSRVC",  "vc",   false}},
        {"MSRVC_VER_CREATE_TIME",    {"MSRVC",  "vct",  false}},
        {"MSRVC_VER_MODIFY_TIME",    {"MSRVC",  "vmt",  false}},
        {"MSRVC_ACCESS_TYPE",        {"Access", "l",    false}},
        {"MSRVC_ACCESS_NAME",        {"User",   "n",    false}},
        {"MSRVC_TOKEN_NAMESPACE",    {"Access", "t",    false}},

        // Audit
        {"AUDIT_OBJ_ID",             {"Audit",  "oid",  true}},
        {"AUDIT_USER_ID",            {"Audit",  "uid",  true}},
        {"AUDIT_ACTION_ID",          {"Audit",  "aid",  true}},
        {"AUDIT_COMMENT",            {"Audit",  "m",    false}},
        {"AUDIT_CREATE_TIME",        {"Audit",  "ct",   false}},
        {"AUDIT_MODIFY_TIME",        {"Audit",  "mt",   false}},

        // Server Load & Digest
        {"SL_HOST_NAME",             {"ServerLoad", "h",    false}},
        {"SL_RESC_NAME",             {"ServerLoad", "rn",   false}},
        {"SL_CPU_USED",              {"ServerLoad", "cpu",  true}},
        {"SL_MEM_USED",              {"ServerLoad", "mem",  true}},
        {"SL_SWAP_USED",             {"ServerLoad", "swp",  true}},
        {"SL_RUNQ_LOAD",             {"ServerLoad", "runq", true}},
        {"SL_DISK_SPACE",            {"ServerLoad", "dsk",  true}},
        {"SL_NET_INPUT",             {"ServerLoad", "neti", true}},
        {"SL_NET_OUTPUT",            {"ServerLoad", "neto", true}},
        {"SL_CREATE_TIME",           {"ServerLoad", "ct",   false}},
        {"SERVER_LOAD_HOST_NAME",    {"ServerLoad", "h",    false}},
        {"SERVER_LOAD_RESC_NAME",    {"ServerLoad", "rn",   false}},
        {"SERVER_LOAD_CPU_USED",     {"ServerLoad", "cpu",  true}},
        {"SERVER_LOAD_MEM_USED",     {"ServerLoad", "mem",  true}},
        {"SERVER_LOAD_SWAP_USED",    {"ServerLoad", "swp",  true}},
        {"SERVER_LOAD_RUNQ_LOAD",    {"ServerLoad", "runq", true}},
        {"SERVER_LOAD_DISK_SPACE",   {"ServerLoad", "dsk",  true}},
        {"SERVER_LOAD_NET_INPUT",    {"ServerLoad", "neti", true}},
        {"SERVER_LOAD_NET_OUTPUT",   {"ServerLoad", "neto", true}},
        {"SERVER_LOAD_CREATE_TIME",  {"ServerLoad", "ct",   false}},
        {"SLD_RESC_NAME",            {"ServerLoad", "rn",   false}},
        {"SLD_LOAD_FACTOR",          {"ServerLoad", "lf",   true}},
        {"SLD_CREATE_TIME",          {"ServerLoad", "ct",   false}},

        // Rules & Delayed Rules
        {"RULE_ID",                       {"Rule", "id",   true}},
        {"RULE_NAME",                     {"Rule", "n",    false}},
        {"RULE_BODY",                     {"Rule", "b",    false}},
        {"RULE_OWNER_NAME",               {"User", "n",    false}},
        {"RULE_CREATE_TIME",              {"Rule", "ct",   false}},
        {"RULE_MODIFY_TIME",              {"Rule", "mt",   false}},
        {"RULE_EXEC_ID",                  {"Rule", "id",   true}},
        {"RULE_EXEC_NAME",                {"Rule", "n",    false}},
        {"RULE_EXEC_REI_FILE_PATH",       {"Rule", "rfp",  false}},
        {"RULE_EXEC_USER_NAME",           {"Rule", "un",   false}},
        {"RULE_EXEC_ADDRESS",             {"Rule", "addr", false}},
        {"RULE_EXEC_TIME",                {"Rule", "et",   false}},
        {"RULE_EXEC_FREQUENCY",           {"Rule", "freq", false}},
        {"RULE_EXEC_PRIORITY",            {"Rule", "pri",  false}},
        {"RULE_EXEC_ESTIMATED_EXE_TIME",  {"Rule", "est",  false}},
        {"RULE_EXEC_NOTIFICATION_ADDR",   {"Rule", "na",   false}},
        {"RULE_EXEC_LAST_EXE_TIME",       {"Rule", "let",  false}},
        {"RULE_EXEC_STATUS",              {"Rule", "st",   false}},
        {"RULE_EXEC_CONTEXT",             {"Rule", "ctx",  false}},
        {"RULE_EXEC_LOCK_HOST",           {"Rule", "lh",   false}},
        {"RULE_EXEC_LOCK_HOST_PID",       {"Rule", "lhp",  false}},
        {"RULE_EXEC_LOCK_TIME",           {"Rule", "lt",   false}},
        {"DELAY_RULE_ID",                 {"Rule", "id",   true}},
        {"DELAY_RULE_NAME",               {"Rule", "n",    false}},
        {"DELAY_RULE_REI_FILE_PATH",      {"Rule", "rfp",  false}},
        {"DELAY_RULE_USER_NAME",          {"Rule", "un",   false}},
        {"DELAY_RULE_EXE_ADDRESS",        {"Rule", "addr", false}},
        {"DELAY_RULE_EXE_TIME",           {"Rule", "et",   false}},
        {"DELAY_RULE_TIME",               {"Rule", "et",   false}},
        {"DELAY_RULE_EXE_FREQUENCY",      {"Rule", "freq", false}},
        {"DELAY_RULE_PRIORITY",           {"Rule", "pri",  false}},
        {"DELAY_RULE_ESTIMATED_EXE_TIME", {"Rule", "est",  false}},
        {"DELAY_RULE_NOTIFICATION_ADDR",  {"Rule", "na",   false}},
        {"DELAY_RULE_LAST_EXE_TIME",      {"Rule", "let",  false}},
        {"DELAY_RULE_STATUS",             {"Rule", "st",   false}},
        {"DELAY_RULE_LOCK_HOST",          {"Rule", "lh",   false}},
        {"DELAY_RULE_LOCK_HOST_PID",      {"Rule", "lhp",  false}},
        {"DELAY_RULE_LOCK_TIME",          {"Rule", "lt",   false}},
        {"EXE_LOCK_HOST",                 {"Rule", "lh",   false}},
        {"LOCK_HOST",                     {"Rule", "lh",   false}},
        {"EXE_LOCK_HOST_PID",             {"Rule", "lhp",  false}},
        {"LOCK_HOST_PID",                 {"Rule", "lhp",  false}},
        {"EXE_LOCK_TIME",                 {"Rule", "lt",   false}},
        {"LOCK_TS",                       {"Rule", "lt",   false}},
        {"REI_FILE_PATH",                 {"Rule", "rfp",  false}},
        {"EXE_ADDRESS",                   {"Rule", "addr", false}},
        {"EXE_TIME",                      {"Rule", "et",   false}},
        {"EXE_FREQUENCY",                 {"Rule", "freq", false}},
        {"PRIORITY",                      {"Rule", "pri",  false}},
        {"ESTIMATE_EXE_TIME",             {"Rule", "est",  false}},
        {"NOTIFICATION_ADDR",             {"Rule", "na",   false}},
        {"LAST_EXE_TIME",                 {"Rule", "let",  false}},
        {"EXE_STATUS",                    {"Rule", "st",   false}},
        {"EXE_CONTEXT",                   {"Rule", "ctx",  false}},

        // DVM & FNM
        {"DVM_ID",                   {"DVM", "id", true}},
        {"DVM_BASE_NAME",            {"DVM", "bn", false}},
        {"DVM_EXT_VAR_NAME",         {"DVM", "ev", false}},
        {"DVM_INT_MAP_PATH",         {"DVM", "im", false}},
        {"FNM_ID",                   {"FNM", "id", true}},
        {"FNM_BASE_NAME",            {"FNM", "bn", false}},
        {"FNM_EXT_FUNC_NAME",        {"FNM", "ef", false}},
        {"FNM_INT_FUNC_NAME",        {"FNM", "if", false}},

        // Quota
        {"QUOTA_USER_ID",            {"Quota",    "uid", true}},
        {"QUOTA_USER_NAME",          {"User",     "n",   false}},
        {"QUOTA_USER_ZONE",          {"User",     "z",   false}},
        {"QUOTA_RESC_ID",            {"Resource", "id",  true}},
        {"QUOTA_RESC_NAME",          {"Resource", "n",   false}},
        {"QUOTA_LIMIT",              {"Quota",    "l",   true}},
        {"QUOTA_OVER",               {"Quota",    "o",   true}},
        {"QUOTA_USAGE",              {"Quota",    "u",   true}},

        // Token
        {"TOKEN_NAMESPACE",          {"Token", "ns", false}},
        {"TOKEN_ID",                 {"Token", "id", true}},
        {"TOKEN_NAME",               {"Token", "n",  false}},
        {"TOKEN_VALUE",              {"Token", "v",  false}},
        {"TOKEN_VALUE2",             {"Token", "v2", false}},
        {"TOKEN_VALUE3",             {"Token", "v3", false}},
        {"TOKEN_COMMENT",            {"Token", "c",  false}},
        {"TOKEN_CREATE_TIME",        {"Token", "ct", false}},
        {"TOKEN_MODIFY_TIME",        {"Token", "mt", false}},

        // Specific Query
        {"SPECIFIC_QUERY_ALIAS",       {"SpecificQuery", "alias", false}},
        {"SPECIFIC_QUERY_SQL",         {"SpecificQuery", "sql",   false}},
        {"SPECIFIC_QUERY_CREATE_TIME", {"SpecificQuery", "ct",    false}},

        // Grid Configuration
        {"GRID_CONFIGURATION_NAMESPACE",    {"GridConfig", "ns",  false}},
        {"GRID_CONFIGURATION_OPTION_NAME",  {"GridConfig", "opt", false}},
        {"GRID_CONFIGURATION_OPTION_VALUE", {"GridConfig", "val", false}},
    };
    return kNameMap;
}

const std::unordered_map<std::string_view, std::string_view>& dml_entity_map() noexcept {
    static const std::unordered_map<std::string_view, std::string_view> kEntityMap = {
        // DataObject
        {"DATA_OBJECT",             "DataObject"},
        {"DATAOBJECT",              "DataObject"},
        {"DATA_NAME",               "DataObject"},
        {"DATA",                    "DataObject"},
        {"DATAOBJECTS",             "DataObject"},
        {"R_DATA_MAIN",             "DataObject"},

        // Replica
        {"REPLICA",                 "Replica"},
        {"REPL",                    "Replica"},
        {"REPLICAS",                "Replica"},
        {"DATA_REPLICA",            "Replica"},
        {"R_DATA_REPLICA",          "Replica"},

        // Collection
        {"COLLECTION",              "Collection"},
        {"COLL",                    "Collection"},
        {"COLL_NAME",               "Collection"},
        {"COLLECTIONS",             "Collection"},
        {"R_COLL_MAIN",             "Collection"},

        // User
        {"USER",                    "User"},
        {"USER_NAME",               "User"},
        {"USERS",                   "User"},
        {"R_USER_MAIN",             "User"},
        {"USER_AUTH",               "User"},
        {"R_USER_AUTH",             "User"},
        {"USER_PASSWORD",           "User"},
        {"R_USER_PASSWORD",         "User"},
        {"USER_CREDENTIALS",        "User"},
        {"R_USER_CREDENTIALS",      "User"},
        {"USER_SESSION_KEY",        "User"},
        {"R_USER_SESSION_KEY",      "User"},

        // Group
        {"GROUP",                   "Group"},
        {"GROUPS",                  "Group"},
        {"USER_GROUP",              "Group"},
        {"USER_GROUPS",             "Group"},
        {"R_USER_GROUP",            "Group"},

        // Resource
        {"RESOURCE",                "Resource"},
        {"RESC",                    "Resource"},
        {"RESC_NAME",               "Resource"},
        {"RESOURCES",               "Resource"},
        {"R_RESC_MAIN",             "Resource"},
        {"RESOURCE_PARENT",         "Resource"},
        {"R_RESC_PARENTS",          "Resource"},
        {"RESOURCE_GROUP",          "Resource"},
        {"R_RESC_GROUP",            "Resource"},

        // Zone
        {"ZONE",                    "Zone"},
        {"ZONE_NAME",               "Zone"},
        {"ZONES",                   "Zone"},
        {"R_ZONE_MAIN",             "Zone"},

        // Metadata
        {"METADATA",                "Metadata"},
        {"METADATA_MAP",            "Metadata"},
        {"AVU",                     "Metadata"},
        {"META",                    "Metadata"},
        {"R_META_MAIN",             "Metadata"},
        {"R_META_MAP",              "Metadata"},
        {"R_OBJT_METAMAP",          "Metadata"},

        // Access
        {"ACCESS",                  "Access"},
        {"R_OBJT_ACCESS",           "Access"},

        // Ticket
        {"TICKET",                  "Ticket"},
        {"TICKETS",                 "Ticket"},
        {"R_TICKET_MAIN",           "Ticket"},
        {"TICKET_ALLOWED_HOSTS",    "Ticket"},
        {"R_TICKET_ALLOWED_HOSTS",  "Ticket"},
        {"TICKET_ALLOWED_USERS",    "Ticket"},
        {"R_TICKET_ALLOWED_USERS",  "Ticket"},
        {"TICKET_ALLOWED_GROUPS",   "Ticket"},
        {"R_TICKET_ALLOWED_GROUPS", "Ticket"},

        // Rule
        {"RULE",                    "Rule"},
        {"RULES",                   "Rule"},
        {"RULE_EXEC",               "Rule"},
        {"R_RULE_EXEC",             "Rule"},
        {"R_RULE_MAIN",             "Rule"},
        {"RULE_BASE_MAP",           "Rule"},
        {"R_RULE_BASE_MAP",         "Rule"},

        // Token
        {"TOKEN",                   "Token"},
        {"TOKENS",                  "Token"},
        {"R_TOKN_MAIN",             "Token"},

        // Quota
        {"QUOTA",                   "Quota"},
        {"QUOTA_USAGE",             "Quota"},
        {"R_QUOTA_MAIN",            "Quota"},
        {"R_QUOTA_USAGE",           "Quota"},

        // Grid Configuration
        {"GRIDCONFIG",              "GridConfig"},
        {"GRID_CONFIG",             "GridConfig"},
        {"GRID_CONFIGURATION",      "GridConfig"},
        {"R_GRID_CONFIGURATION",    "GridConfig"},

        // Specific Query
        {"SPECIFICQUERY",           "SpecificQuery"},
        {"SPECIFIC_QUERY",          "SpecificQuery"},
        {"R_SPECIFIC_QUERY",        "SpecificQuery"},

        // ServerLoad / Audit / MSRVC / DVM / FNM
        {"SERVERLOAD",              "ServerLoad"},
        {"SERVER_LOAD",             "ServerLoad"},
        {"SERVER_LOAD_DIGEST",      "ServerLoad"},
        {"R_SERVER_LOAD",           "ServerLoad"},
        {"R_SERVER_LOAD_DIGEST",    "ServerLoad"},
        {"AUDIT",                   "Audit"},
        {"R_OBJT_AUDIT",            "Audit"},
        {"MSRVC",                   "MSRVC"},
        {"MICROSERVICE",            "MSRVC"},
        {"MICROSERVICE_VER",        "MSRVC"},
        {"R_MICROSRVC_MAIN",        "MSRVC"},
        {"R_MICROSRVC_VER",         "MSRVC"},
        {"DVM",                     "DVM"},
        {"RULE_DVM",                "DVM"},
        {"R_RULE_DVM",              "DVM"},
        {"RULE_DVM_MAP",            "DVM"},
        {"R_RULE_DVM_MAP",          "DVM"},
        {"FNM",                     "FNM"},
        {"RULE_FNM",                "FNM"},
        {"R_RULE_FNM",              "FNM"},
        {"RULE_FNM_MAP",            "FNM"},
        {"R_RULE_FNM_MAP",          "FNM"},
    };
    return kEntityMap;
}

const GraphMap* resolve_column(std::string_view col_name) noexcept {
    if (col_name.empty()) {
        return nullptr;
    }
    const auto& map = column_name_map();
    if (auto it = map.find(col_name); it != map.end()) {
        return &it->second;
    }
    // Stack buffer fast path to avoid heap allocation for typical identifiers.
    if (col_name.size() <= 128) {
        std::array<char, 128> buf{};
        for (size_t i = 0; i < col_name.size(); ++i) {
            buf[i] = ascii_upper_char(col_name[i]);
        }
        const std::string_view upper(buf.data(), col_name.size());
        if (auto it = map.find(upper); it != map.end()) {
            return &it->second;
        }
        return nullptr;
    }
    const std::string upper = ascii_to_upper(col_name);
    if (auto it = map.find(upper); it != map.end()) {
        return &it->second;
    }
    return nullptr;
}

const GraphMap* resolve_column_id(int col_id) noexcept {
    const auto& map = column_id_map();
    if (auto it = map.find(col_id); it != map.end()) {
        return &it->second;
    }
    return nullptr;
}

std::string_view resolve_dml_entity(std::string_view raw_entity) noexcept {
    if (raw_entity.empty()) {
        return {};
    }
    const auto& map = dml_entity_map();
    if (auto it = map.find(raw_entity); it != map.end()) {
        return it->second;
    }
    if (raw_entity.size() <= 128) {
        std::array<char, 128> buf{};
        for (size_t i = 0; i < raw_entity.size(); ++i) {
            buf[i] = ascii_upper_char(raw_entity[i]);
        }
        const std::string_view upper(buf.data(), raw_entity.size());
        if (auto it = map.find(upper); it != map.end()) {
            return it->second;
        }
        return {};
    }
    const std::string upper = ascii_to_upper(raw_entity);
    if (auto it = map.find(upper); it != map.end()) {
        return it->second;
    }
    return {};
}

std::span<const PathStep> find_route(std::string_view src, std::string_view dst) noexcept {
    if (src.empty() || dst.empty() || src == dst) {
        return {};
    }
    const auto& table = routing_table();
    if (auto it = table.find(RouteKey{src, dst}); it != table.end()) {
        return std::span<const PathStep>(it->second.data(), it->second.size());
    }
    return {};
}

std::string_view avu_target_entity_for_column(std::string_view col_name) noexcept {
    if (ascii_istarts_with(col_name, "META_DATA_")) {
        return "DataObject";
    }
    if (ascii_istarts_with(col_name, "META_COLL_")) {
        return "Collection";
    }
    if (ascii_istarts_with(col_name, "META_USER_")) {
        return "User";
    }
    if (ascii_istarts_with(col_name, "META_RESC_")) {
        return "Resource";
    }
    if (ascii_istarts_with(col_name, "META_ZONE_")) {
        return "Zone";
    }
    return {};
}

std::string map_dml_column(std::string_view entity_type, std::string_view col_name) {
    if (col_name.empty()) {
        return {};
    }

    if (entity_type == "DataObject") {
        if (ascii_iequals(col_name, "COLL_NAME") || ascii_iequals(col_name, "PARENT_COLL")) {
            return "pn";
        }
        if (ascii_iequals(col_name, "COLL_ID") || ascii_iequals(col_name, "DATA_COLL_ID")) {
            return "cid";
        }
    }

    if (const GraphMap* gm = resolve_column(col_name); gm != nullptr) {
        return std::string(gm->field_key);
    }

    return std::string(col_name);
}

} // namespace irods::morphekvg_catalog::compiler
