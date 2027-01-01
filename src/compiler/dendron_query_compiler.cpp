#include "irods/morphekvg/dendron_query_compiler.hpp"
#include "irods/morphekvg/catalog_models.hpp"

#include "morphekvg/dendron_query.hpp"
#include "morphekvg/rpc_protocol.hpp"

#include "dendron/codec_lite3.hpp"
#include "dendron/lens_lite3.hpp"
#include "dendron/validator.hpp"

#ifdef MORPHEKVG_PLUGIN_ENABLE_Z3
#include "dendron/smt_z3.hpp"
#endif

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace irods::morphekvg_catalog::compiler {

namespace {

using namespace morphe::literals;
namespace gq2 = irods::experimental::genquery2;

constexpr size_t kMaxTraversalSteps = morphekvg::dendron_detail::kMaxSteps;         // 16
constexpr size_t kMaxInlineAliases = morphekvg::dendron_detail::kMaxInlineAliases;  // 16
constexpr size_t kMaxLogicChunkArity = 256;
constexpr uint32_t kMaxZ3AstNodes = 256;
constexpr unsigned kZ3TimeoutMs = 25u;
constexpr int64_t kMaxExactDoubleInt = 1LL << 53; // 9007199254740992LL

// ============================================================================
// Frozen Schema OpId Caches
// ============================================================================

dendron::OpId require_op(const dendron::Schema& schema, std::string_view name) {
    auto id = schema.find_op(name);
    if (!id.has_value()) {
        throw std::runtime_error("Missing required Dendron op: " + std::string(name));
    }
    return *id;
}

struct IrodsOpIds {
    dendron::OpId lit_null = dendron::kInvalidOp;
    dendron::OpId lit_str = dendron::kInvalidOp;

    dendron::OpId logic_all_of = dendron::kInvalidOp;
    dendron::OpId logic_any_of = dendron::kInvalidOp;
    dendron::OpId logic_not = dendron::kInvalidOp;

    dendron::OpId cmp_eq = dendron::kInvalidOp;
    dendron::OpId cmp_neq = dendron::kInvalidOp;
    dendron::OpId cmp_lt = dendron::kInvalidOp;
    dendron::OpId cmp_lte = dendron::kInvalidOp;
    dendron::OpId cmp_gt = dendron::kInvalidOp;
    dendron::OpId cmp_gte = dendron::kInvalidOp;

    dendron::OpId gq_select = dendron::kInvalidOp;
    dendron::OpId gq_col = dendron::kInvalidOp;
    dendron::OpId gq_fn = dendron::kInvalidOp;
    dendron::OpId gq_like = dendron::kInvalidOp;
    dendron::OpId gq_between = dendron::kInvalidOp;
    dendron::OpId gq_is_null = dendron::kInvalidOp;
    dendron::OpId gq_in_list = dendron::kInvalidOp;
    dendron::OpId gq_sort_expr = dendron::kInvalidOp;
    dendron::OpId gq_range = dendron::kInvalidOp;
    dendron::OpId gq_list = dendron::kInvalidOp;
    dendron::OpId gq_group = dendron::kInvalidOp;

    dendron::OpId dml_batch = dendron::kInvalidOp;
    dendron::OpId dml_insert = dendron::kInvalidOp;
    dendron::OpId dml_update = dendron::kInvalidOp;
    dendron::OpId dml_remove = dendron::kInvalidOp;
    dendron::OpId dml_assign = dendron::kInvalidOp;
};

const IrodsOpIds& irods_ops() {
    static const IrodsOpIds kIds = [] {
        const auto schema = gq2::dendron_schema();
        IrodsOpIds ids;
        ids.lit_null = require_op(*schema, "core.literal.null");
        ids.lit_str = require_op(*schema, "core.literal.str");
        ids.logic_all_of = require_op(*schema, "core.logic.all_of");
        ids.logic_any_of = require_op(*schema, "core.logic.any_of");
        ids.logic_not = require_op(*schema, "core.logic.not");
        ids.cmp_eq = require_op(*schema, "core.cmp.eq");
        ids.cmp_neq = require_op(*schema, "core.cmp.neq");
        ids.cmp_lt = require_op(*schema, "core.cmp.lt");
        ids.cmp_lte = require_op(*schema, "core.cmp.lte");
        ids.cmp_gt = require_op(*schema, "core.cmp.gt");
        ids.cmp_gte = require_op(*schema, "core.cmp.gte");
        ids.gq_select = require_op(*schema, "irods.genquery.select");
        ids.gq_col = require_op(*schema, "irods.genquery.col");
        ids.gq_fn = require_op(*schema, "irods.genquery.fn");
        ids.gq_like = require_op(*schema, "irods.genquery.like");
        ids.gq_between = require_op(*schema, "irods.genquery.between");
        ids.gq_is_null = require_op(*schema, "irods.genquery.is_null");
        ids.gq_in_list = require_op(*schema, "irods.genquery.in_list");
        ids.gq_sort_expr = require_op(*schema, "irods.genquery.sort_expr");
        ids.gq_range = require_op(*schema, "irods.genquery.range");
        ids.gq_list = require_op(*schema, "irods.genquery.list");
        ids.gq_group = require_op(*schema, "irods.genquery.group");
        ids.dml_batch = require_op(*schema, "irods.dml.batch");
        ids.dml_insert = require_op(*schema, "irods.dml.insert");
        ids.dml_update = require_op(*schema, "irods.dml.update");
        ids.dml_remove = require_op(*schema, "irods.dml.remove");
        ids.dml_assign = require_op(*schema, "irods.dml.assign");
        return ids;
    }();
    return kIds;
}

struct RowOpIds {
    dendron::OpId lit_i64 = dendron::kInvalidOp;
    dendron::OpId lit_f64 = dendron::kInvalidOp;
    dendron::OpId lit_str = dendron::kInvalidOp;
    dendron::OpId lit_bool = dendron::kInvalidOp;

    dendron::OpId logic_all_of = dendron::kInvalidOp;
    dendron::OpId logic_any_of = dendron::kInvalidOp;
    dendron::OpId logic_not = dendron::kInvalidOp;

    dendron::OpId cmp_eq = dendron::kInvalidOp;
    dendron::OpId cmp_neq = dendron::kInvalidOp;
    dendron::OpId cmp_lt = dendron::kInvalidOp;
    dendron::OpId cmp_lte = dendron::kInvalidOp;
    dendron::OpId cmp_gt = dendron::kInvalidOp;
    dendron::OpId cmp_gte = dendron::kInvalidOp;

    dendron::OpId row_field = dendron::kInvalidOp;
    dendron::OpId row_ctx_field = dendron::kInvalidOp;
    dendron::OpId row_like = dendron::kInvalidOp;
    dendron::OpId row_is_null = dendron::kInvalidOp;
    dendron::OpId row_has_edge = dendron::kInvalidOp;
};

const RowOpIds& row_ops() {
    static const RowOpIds kIds = [] {
        const auto schema = morphekvg::morphekvg_row_schema();
        RowOpIds ids;
        ids.lit_i64 = require_op(*schema, "core.literal.i64");
        ids.lit_f64 = require_op(*schema, "core.literal.f64");
        ids.lit_str = require_op(*schema, "core.literal.str");
        ids.lit_bool = require_op(*schema, "core.literal.bool");
        ids.logic_all_of = require_op(*schema, "core.logic.all_of");
        ids.logic_any_of = require_op(*schema, "core.logic.any_of");
        ids.logic_not = require_op(*schema, "core.logic.not");
        ids.cmp_eq = require_op(*schema, "core.cmp.eq");
        ids.cmp_neq = require_op(*schema, "core.cmp.neq");
        ids.cmp_lt = require_op(*schema, "core.cmp.lt");
        ids.cmp_lte = require_op(*schema, "core.cmp.lte");
        ids.cmp_gt = require_op(*schema, "core.cmp.gt");
        ids.cmp_gte = require_op(*schema, "core.cmp.gte");
        ids.row_field = require_op(*schema, "morphekvg.row.field");
        ids.row_ctx_field = require_op(*schema, "morphekvg.row.ctx_field");
        ids.row_like = require_op(*schema, "morphekvg.row.like");
        ids.row_is_null = require_op(*schema, "morphekvg.row.is_null");
        ids.row_has_edge = require_op(*schema, "morphekvg.row.has_edge");
        return ids;
    }();
    return kIds;
}

struct LensOpIds {
    dendron::OpId control_seq = dendron::kInvalidOp;
    dendron::OpId copy_field = dendron::kInvalidOp;
};

const LensOpIds& lens_ops() {
    static const LensOpIds kIds = [] {
        const auto schema = dendron::default_lens_schema();
        LensOpIds ids;
        ids.control_seq = require_op(*schema, "core.control.seq");
        ids.copy_field = require_op(*schema, "lite3.lens.copy_field");
        return ids;
    }();
    return kIds;
}

// ============================================================================
// Attribute & Literal Parsing Helpers
// ============================================================================

std::string_view get_str_attr(dendron::NodeView node,
                              std::string_view key,
                              std::string_view fallback = {}) noexcept {
    const dendron::AttrEntry* e = node.find_attr(key);
    if (e != nullptr && e->value.type_id() == dendron::kTypeString) {
        return e->value.as_string_view();
    }
    return fallback;
}

bool get_bool_attr(dendron::NodeView node, std::string_view key, bool fallback = false) noexcept {
    const dendron::AttrEntry* e = node.find_attr(key);
    if (e != nullptr && e->value.type_id() == dendron::kTypeBool) {
        return e->value.as_bool();
    }
    return fallback;
}

std::optional<int64_t> try_parse_i64(std::string_view sv) noexcept {
    if (sv.empty()) {
        return std::nullopt;
    }
    int64_t val = 0;
    const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), val, 10);
    if (ec != std::errc{} || ptr != sv.data() + sv.size()) {
        return std::nullopt;
    }
    return val;
}

std::optional<uint64_t> try_parse_u64(std::string_view sv) noexcept {
    if (sv.empty() || sv.front() < '0' || sv.front() > '9') {
        return std::nullopt;
    }
    uint64_t val = 0;
    const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), val, 10);
    if (ec != std::errc{} || ptr != sv.data() + sv.size()) {
        return std::nullopt;
    }
    return val;
}

std::optional<size_t> try_parse_size(std::string_view sv) noexcept {
    if (sv.empty() || sv.front() < '0' || sv.front() > '9') {
        return std::nullopt;
    }
    size_t val = 0;
    const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), val, 10);
    if (ec != std::errc{} || ptr != sv.data() + sv.size()) {
        return std::nullopt;
    }
    return val;
}

std::string_view access_owner_entity_for_column(std::string_view upper) noexcept {
    if ((upper.starts_with("DATA_ACCESS_") && upper != "DATA_ACCESS_TIME") ||
        upper == "DATA_TOKEN_NAMESPACE") {
        return "DataObject";
    }
    if (upper.starts_with("COLL_ACCESS_") || upper == "COLL_COLL_ACCESS_COLL_ID" ||
        upper == "COLL_TOKEN_NAMESPACE") {
        return "Collection";
    }
    if (upper.starts_with("RESC_ACCESS_") || upper == "RESC_TOKEN_NAMESPACE") {
        return "Resource";
    }
    if (upper.starts_with("MSRVC_ACCESS_") || upper == "MSRVC_TOKEN_NAMESPACE") {
        return "MSRVC";
    }
    return {};
}

std::string normalize_coll_path(std::string_view raw) {
    while (raw.size() > 1 && raw.back() == '/') {
        raw.remove_suffix(1);
    }
    return std::string(raw);
}

std::string make_dir_prefix(std::string_view prefix_base, std::string_view normalized_path) {
    std::string out;
    out.reserve(prefix_base.size() + normalized_path.size() + 1);
    out.append(prefix_base);
    out.append(normalized_path);
    if (normalized_path != "/") {
        out.push_back('/');
    }
    return out;
}

std::string format_diag_error(const std::vector<dendron::Diagnostic>& diags,
                              std::string_view fallback) {
    if (diags.empty() || diags.front().message.empty()) {
        return std::string(fallback);
    }
    return diags.front().message;
}

std::span<const std::byte> buffer_as_bytes(const morphe::Buffer& buf) noexcept {
    return {reinterpret_cast<const std::byte*>(buf.data()), buf.size()};
}

int entity_anchor_priority(std::string_view et) noexcept {
    if (et == "Rule") return 10;
    if (et == "Ticket") return 8;
    if (et == "DataObject") return 5;
    if (et == "Collection" || et == "Group") return 4;
    if (et == "User" || et == "Resource") return 3;
    if (et == "Zone") return 2;
    if (et == "Metadata" || et == "Token" || et == "SpecificQuery" || et == "GridConfig" ||
        et == "Quota" || et == "ServerLoad" || et == "Audit" || et == "MSRVC") {
        return 1;
    }
    return 0;
}

bool is_data_object_coll_denorm_col(std::string_view upper_col) noexcept {
    return upper_col == "COLL_NAME" || upper_col == "COLL_ID" || upper_col == "DATA_COLL_ID";
}

bool is_cmp_op(dendron::OpId op, const IrodsOpIds& ids) noexcept {
    return op == ids.cmp_eq || op == ids.cmp_neq || op == ids.cmp_lt ||
           op == ids.cmp_lte || op == ids.cmp_gt || op == ids.cmp_gte;
}

std::string_view cmp_op_token(dendron::OpId op, const IrodsOpIds& ids) noexcept {
    if (op == ids.cmp_eq) return "=";
    if (op == ids.cmp_neq) return "!=";
    if (op == ids.cmp_lt) return "<";
    if (op == ids.cmp_lte) return "<=";
    if (op == ids.cmp_gt) return ">";
    if (op == ids.cmp_gte) return ">=";
    return {};
}

// Extract the primary column name from a col or fn NodeView (walks NodeView directly).
std::string_view extract_col_name_from_expr(const dendron::AstModule& mod,
                                            dendron::NodeView node,
                                            const IrodsOpIds& ids) noexcept {
    if (node.op() == ids.gq_col) {
        return get_str_attr(node, "name");
    }
    if (node.op() == ids.gq_fn) {
        for (const dendron::NodeId cid : node.children()) {
            const std::string_view found =
                extract_col_name_from_expr(mod, dendron::NodeView(&mod, cid), ids);
            if (!found.empty()) {
                return found;
            }
        }
    }
    return {};
}

dendron::NodeView unwrap_group(const dendron::AstModule& mod,
                               dendron::NodeView node,
                               const IrodsOpIds& ids) noexcept {
    while (node.valid() && node.op() == ids.gq_group && !node.children().empty()) {
        node = dendron::NodeView(&mod, node.children()[0]);
    }
    return node;
}

// ============================================================================
// Resolved Column Mapping (accounting for DataObject denormalization & Group/User)
// ============================================================================

struct ResolvedCol {
    std::string alias;
    std::string field;
    bool is_numeric = false;
    bool is_meta = false;
};

struct SelectAnalysis {
    std::string explicit_from_entity;
    bool has_data_object_ref = false;
    bool has_coll_only_ref = false;
    bool has_user_ref = false;
    bool has_group_ref = false;
    bool has_metadata_in_non_where = false;
    bool can_elide_collection_hop = false;

    std::vector<std::string> ordered_entities;
    std::unordered_set<std::string> entity_set;
    std::string avu_target_entity;
    std::string access_owner_entity;

    void add_entity(std::string_view et) {
        if (et.empty()) {
            return;
        }
        std::string s(et);
        if (entity_set.insert(s).second) {
            ordered_entities.push_back(std::move(s));
        }
    }

    ResolvedCol resolve(std::string_view raw_col_name, bool for_where = false) const {
        (void)for_where;
        const GraphMap* gm = resolve_column(raw_col_name);
        if (gm == nullptr) {
            throw std::invalid_argument("Unknown GenQuery2 column: " + std::string(raw_col_name));
        }
        const std::string upper = ascii_to_upper(raw_col_name);
        std::string alias(gm->entity_type);
        std::string field(gm->field_key);
        bool is_num = gm->is_numeric;

        if (can_elide_collection_hop) {
            if (upper == "COLL_NAME") {
                alias = "DataObject";
                field = "pn";
                is_num = false;
            } else if (upper == "COLL_ID" || upper == "DATA_COLL_ID") {
                alias = "DataObject";
                field = "cid";
                is_num = true;
            }
        }

        if (upper == "USER_TYPE" && has_group_ref && !has_user_ref) {
            alias = "Group";
        }

        return ResolvedCol{std::move(alias), std::move(field), is_num, gm->entity_type == "Metadata"};
    }
};

// ============================================================================
// Pass 1: Reference Collection & Seed Extraction
// ============================================================================

void collect_expr_refs(const dendron::AstModule& mod,
                       dendron::NodeView node,
                       const IrodsOpIds& ids,
                       bool in_where,
                       SelectAnalysis& out) {
    if (!node.valid()) {
        return;
    }
    const dendron::OpId op = node.op();
    if (op == ids.gq_col) {
        const std::string_view col_name = get_str_attr(node, "name");
        const GraphMap* gm = resolve_column(col_name);
        if (gm == nullptr) {
            throw std::invalid_argument("Unknown GenQuery2 column: " + std::string(col_name));
        }
        const std::string upper = ascii_to_upper(col_name);

        if (const std::string_view avu_target = avu_target_entity_for_column(upper);
            !avu_target.empty()) {
            if (out.avu_target_entity.empty()) {
                out.avu_target_entity = std::string(avu_target);
            } else if (out.avu_target_entity != avu_target) {
                throw std::invalid_argument(
                    "Query cannot mix AVU metadata columns for different target entities ('" +
                    out.avu_target_entity + "' and '" + std::string(avu_target) + "')");
            }
            if (avu_target == "DataObject") out.has_data_object_ref = true;
            if (avu_target == "Collection") out.has_coll_only_ref = true;
            if (avu_target == "User") out.has_user_ref = true;
        }

        if (const std::string_view access_owner = access_owner_entity_for_column(upper);
            !access_owner.empty() && out.access_owner_entity.empty()) {
            out.access_owner_entity = std::string(access_owner);
        }

        if (gm->entity_type == "Metadata" && !in_where) {
            out.has_metadata_in_non_where = true;
        }

        if (gm->entity_type == "DataObject" || gm->entity_type == "Replica" ||
            (upper.starts_with("DATA_ACCESS_") && upper != "DATA_ACCESS_TIME")) {
            out.has_data_object_ref = true;
        }

        if (gm->entity_type == "Collection") {
            if (!is_data_object_coll_denorm_col(upper)) {
                out.has_coll_only_ref = true;
            }
        } else if (gm->entity_type == "CollAccess" || gm->entity_type == "CollUser") {
            out.has_coll_only_ref = true;
        }

        if (gm->entity_type == "User" && upper != "USER_TYPE") {
            out.has_user_ref = true;
        }
        if (gm->entity_type == "Group") {
            out.has_group_ref = true;
        }
        return;
    }

    for (const dendron::NodeId cid : node.children()) {
        collect_expr_refs(mod, dendron::NodeView(&mod, cid), ids, in_where, out);
    }
}

void collect_resolved_entities(const dendron::AstModule& mod,
                               dendron::NodeView node,
                               const IrodsOpIds& ids,
                               const std::unordered_set<dendron::NodeId>& skip_nodes,
                               SelectAnalysis& out) {
    if (!node.valid() || skip_nodes.count(node.id()) != 0) {
        return;
    }
    const dendron::OpId op = node.op();
    if (op == ids.gq_col) {
        const std::string_view col_name = get_str_attr(node, "name");
        const std::string upper = ascii_to_upper(col_name);
        if (const std::string_view avu_target = avu_target_entity_for_column(upper);
            !avu_target.empty()) {
            out.add_entity(avu_target);
        }
        if ((upper.starts_with("DATA_ACCESS_") && upper != "DATA_ACCESS_TIME" &&
             upper != "DATA_ACCESS_DATA_ID") ||
            upper == "DATA_TOKEN_NAMESPACE") {
            out.add_entity("DataObject");
            out.add_entity("Access");
        } else if ((upper.starts_with("COLL_ACCESS_") && upper != "COLL_ACCESS_COLL_ID" &&
                    upper != "COLL_COLL_ACCESS_COLL_ID") ||
                   upper == "COLL_TOKEN_NAMESPACE") {
            out.add_entity("Collection");
            out.add_entity("CollAccess");
        } else if ((upper.starts_with("RESC_ACCESS_") && upper != "RESC_ACCESS_RESC_ID") ||
                   upper == "RESC_TOKEN_NAMESPACE") {
            out.add_entity("Resource");
            out.add_entity("Access");
        } else if (upper.starts_with("MSRVC_ACCESS_") || upper == "MSRVC_TOKEN_NAMESPACE") {
            out.add_entity("MSRVC");
            out.add_entity("Access");
        }
        const ResolvedCol rc = out.resolve(col_name);
        out.add_entity(rc.alias);
        return;
    }
    for (const dendron::NodeId cid : node.children()) {
        collect_resolved_entities(mod, dendron::NodeView(&mod, cid), ids, skip_nodes, out);
    }
}

void flatten_top_level_and(const dendron::AstModule& mod,
                           dendron::NodeView node,
                           const IrodsOpIds& ids,
                           std::vector<dendron::NodeId>& terms) {
    node = unwrap_group(mod, node, ids);
    if (!node.valid()) {
        return;
    }
    if (node.op() == ids.logic_all_of) {
        for (const dendron::NodeId cid : node.children()) {
            flatten_top_level_and(mod, dendron::NodeView(&mod, cid), ids, terms);
        }
        return;
    }
    terms.push_back(node.id());
}

struct SubtreeMatch {
    bool matched = false;
    bool has_exact_root = false;
    std::string normalized_path;
};

// Check whether `pat` is `<prefix>/%` with no `%` or `_` inside `<prefix>`.
std::optional<std::string> match_subtree_like_pattern(std::string_view pat) {
    if (pat.size() < 2 || pat.back() != '%') {
        return std::nullopt;
    }
    std::string_view body = pat.substr(0, pat.size() - 1);
    // Reject trailing wildcards beyond a single trailing '%' if inner wildcards remain.
    if (body.empty() || body.back() != '/') {
        return std::nullopt;
    }
    if (body.find('%') != std::string_view::npos || body.find('_') != std::string_view::npos) {
        return std::nullopt;
    }
    return normalize_coll_path(body);
}

SubtreeMatch try_match_subtree_term(const dendron::AstModule& mod,
                                    dendron::NodeView term,
                                    const IrodsOpIds& ids) {
    term = unwrap_group(mod, term, ids);
    if (!term.valid()) {
        return {};
    }

    auto extract_coll_eq = [&](dendron::NodeView n) -> std::optional<std::string> {
        n = unwrap_group(mod, n, ids);
        if (n.op() != ids.cmp_eq || n.children().size() != 2) {
            return std::nullopt;
        }
        const dendron::NodeView lhs(&mod, n.children()[0]);
        const dendron::NodeView rhs(&mod, n.children()[1]);
        if (lhs.op() != ids.gq_col || rhs.op() != ids.lit_str) {
            return std::nullopt;
        }
        if (ascii_to_upper(get_str_attr(lhs, "name")) != "COLL_NAME") {
            return std::nullopt;
        }
        const std::string_view val = get_str_attr(rhs, "value");
        if (val.empty() || val.find('%') != std::string_view::npos ||
            val.find('_') != std::string_view::npos) {
            return std::nullopt;
        }
        return normalize_coll_path(val);
    };

    auto extract_coll_like = [&](dendron::NodeView n) -> std::optional<std::string> {
        n = unwrap_group(mod, n, ids);
        if (n.op() != ids.gq_like || n.children().size() != 1 ||
            get_bool_attr(n, "negated", false)) {
            return std::nullopt;
        }
        const dendron::NodeView lhs(&mod, n.children()[0]);
        if (lhs.op() != ids.gq_col || ascii_to_upper(get_str_attr(lhs, "name")) != "COLL_NAME") {
            return std::nullopt;
        }
        return match_subtree_like_pattern(get_str_attr(n, "pattern"));
    };

    // Pattern A: COLL_NAME = 'P' OR COLL_NAME LIKE 'P/%'
    if (term.op() == ids.logic_any_of && term.children().size() == 2) {
        const dendron::NodeView c0(&mod, term.children()[0]);
        const dendron::NodeView c1(&mod, term.children()[1]);
        if (auto eq_p = extract_coll_eq(c0), lk_p = extract_coll_like(c1);
            eq_p.has_value() && lk_p.has_value() && *eq_p == *lk_p) {
            return SubtreeMatch{true, true, std::move(*eq_p)};
        }
        if (auto eq_p = extract_coll_eq(c1), lk_p = extract_coll_like(c0);
            eq_p.has_value() && lk_p.has_value() && *eq_p == *lk_p) {
            return SubtreeMatch{true, true, std::move(*eq_p)};
        }
    }

    // Pattern B: COLL_NAME LIKE 'P/%'
    if (auto lk_p = extract_coll_like(term); lk_p.has_value()) {
        return SubtreeMatch{true, false, std::move(*lk_p)};
    }

    return {};
}

struct AvuSeedCandidate {
    bool valid = false;
    bool range_unsat = false;
    std::string target_entity;
    std::string scope;
    morphekvg::PropertyQuery query;
    std::vector<dendron::NodeId> satisfied_nodes;
};

AvuSeedCandidate try_extract_avu_seed(const dendron::AstModule& mod,
                                      const std::vector<dendron::NodeId>& conj_terms,
                                      const IrodsOpIds& ids) {
    struct TargetAvuTerms {
        std::string target_entity;
        std::string attr_name;
        dendron::NodeId attr_node = dendron::kInvalidNode;

        bool has_eq = false;
        std::string eq_val;
        dendron::NodeId eq_node = dendron::kInvalidNode;

        bool has_prefix = false;
        std::string prefix_val;
        dendron::NodeId prefix_node = dendron::kInvalidNode;

        bool has_unit = false;
        std::string unit_val;
        dendron::NodeId unit_node = dendron::kInvalidNode;

        bool has_num_min = false;
        double num_min = -std::numeric_limits<double>::infinity();
        bool min_inclusive = true;

        bool has_num_max = false;
        double num_max = std::numeric_limits<double>::infinity();
        bool max_inclusive = true;

        std::vector<dendron::NodeId> num_nodes;
    };

    std::unordered_map<std::string, TargetAvuTerms> by_target;
    std::vector<std::string> target_order;

    auto get_or_create = [&](std::string_view target) -> TargetAvuTerms& {
        std::string key(target);
        auto it = by_target.find(key);
        if (it == by_target.end()) {
            target_order.push_back(key);
            it = by_target.emplace(key, TargetAvuTerms{}).first;
            it->second.target_entity = key;
        }
        return it->second;
    };

    for (const dendron::NodeId tid : conj_terms) {
        const dendron::NodeView term = unwrap_group(mod, dendron::NodeView(&mod, tid), ids);
        if (!term.valid() || term.children().empty()) {
            continue;
        }
        const dendron::NodeView lhs(&mod, term.children()[0]);
        if (lhs.op() != ids.gq_col) {
            continue;
        }
        const std::string col_upper = ascii_to_upper(get_str_attr(lhs, "name"));
        const std::string_view target_sv = avu_target_entity_for_column(col_upper);
        if (target_sv.empty() || target_sv == "Zone") {
            continue;
        }

        const bool is_attr_name = col_upper.ends_with("_ATTR_NAME");
        const bool is_attr_val = col_upper.ends_with("_ATTR_VALUE");
        const bool is_attr_units = col_upper.ends_with("_ATTR_UNITS");
        if (!is_attr_name && !is_attr_val && !is_attr_units) {
            continue;
        }

        TargetAvuTerms& t = get_or_create(target_sv);
        const dendron::OpId op = term.op();

        if (is_attr_name && op == ids.cmp_eq && term.children().size() == 2) {
            const dendron::NodeView rhs(&mod, term.children()[1]);
            if (rhs.op() == ids.lit_str) {
                const std::string_view v = get_str_attr(rhs, "value");
                if (!v.empty() && t.attr_name.empty()) {
                    t.attr_name.assign(v);
                    t.attr_node = tid;
                }
            }
            continue;
        }

        if (is_attr_units && op == ids.cmp_eq && term.children().size() == 2) {
            const dendron::NodeView rhs(&mod, term.children()[1]);
            if (rhs.op() == ids.lit_str) {
                const std::string_view v = get_str_attr(rhs, "value");
                if (!v.empty() && !t.has_unit) {
                    t.has_unit = true;
                    t.unit_val.assign(v);
                    t.unit_node = tid;
                }
            }
            continue;
        }

        if (!is_attr_val) {
            continue;
        }

        if (op == ids.cmp_eq && term.children().size() == 2) {
            const dendron::NodeView rhs(&mod, term.children()[1]);
            if (rhs.op() == ids.lit_str && !t.has_eq) {
                t.has_eq = true;
                t.eq_val.assign(get_str_attr(rhs, "value"));
                t.eq_node = tid;
            }
        } else if (op == ids.gq_like && !get_bool_attr(term, "negated", false)) {
            const std::string_view pat = get_str_attr(term, "pattern");
            if (!pat.empty() && pat.back() == '%') {
                std::string_view pfx = pat;
                while (!pfx.empty() && pfx.back() == '%') {
                    pfx.remove_suffix(1);
                }
                if (!pfx.empty() && pfx.find('%') == std::string_view::npos &&
                    pfx.find('_') == std::string_view::npos &&
                    pfx.find(':') == std::string_view::npos && !t.has_prefix) {
                    t.has_prefix = true;
                    t.prefix_val.assign(pfx);
                    t.prefix_node = tid;
                }
            }
        } else if ((op == ids.cmp_gt || op == ids.cmp_gte || op == ids.cmp_lt ||
                    op == ids.cmp_lte) &&
                   term.children().size() == 2) {
            const dendron::NodeView rhs(&mod, term.children()[1]);
            if (rhs.op() == ids.lit_str) {
                if (const auto num = try_parse_strict_double(get_str_attr(rhs, "value"))) {
                    if (op == ids.cmp_gt || op == ids.cmp_gte) {
                        const bool inc = (op == ids.cmp_gte);
                        if (!t.has_num_min || *num > t.num_min ||
                            (*num == t.num_min && !inc)) {
                            t.has_num_min = true;
                            t.num_min = *num;
                            t.min_inclusive = inc;
                        }
                    } else {
                        const bool inc = (op == ids.cmp_lte);
                        if (!t.has_num_max || *num < t.num_max ||
                            (*num == t.num_max && !inc)) {
                            t.has_num_max = true;
                            t.num_max = *num;
                            t.max_inclusive = inc;
                        }
                    }
                    t.num_nodes.push_back(tid);
                }
            }
        } else if (op == ids.gq_between && !get_bool_attr(term, "negated", false)) {
            const auto lo = try_parse_strict_double(get_str_attr(term, "low"));
            const auto hi = try_parse_strict_double(get_str_attr(term, "high"));
            if (lo.has_value() && hi.has_value()) {
                if (!t.has_num_min || *lo > t.num_min) {
                    t.has_num_min = true;
                    t.num_min = *lo;
                    t.min_inclusive = true;
                }
                if (!t.has_num_max || *hi < t.num_max) {
                    t.has_num_max = true;
                    t.num_max = *hi;
                    t.max_inclusive = true;
                }
                t.num_nodes.push_back(tid);
            }
        }
    }

    for (const std::string& target_name : target_order) {
        const TargetAvuTerms& t = by_target[target_name];
        if (t.attr_name.empty()) {
            continue;
        }
        const auto et = parse_entity_type(target_name);
        if (!et.has_value()) {
            continue;
        }

        AvuSeedCandidate cand;
        cand.target_entity = target_name;
        cand.scope = avu_property_scope(*et);
        cand.query.attr = t.attr_name;

        const bool has_num_range = t.has_num_min || t.has_num_max;
        if (t.has_num_min && t.has_num_max) {
            if (t.num_min > t.num_max ||
                (t.num_min == t.num_max && (!t.min_inclusive || !t.max_inclusive))) {
                cand.range_unsat = true;
            }
        }

        if (t.has_eq) {
            cand.valid = true;
            cand.query.op = morphekvg::PropertyOp::Eq;
            cand.query.val = t.eq_val;
            cand.satisfied_nodes.push_back(t.attr_node);
            cand.satisfied_nodes.push_back(t.eq_node);
            return cand;
        }
        if (has_num_range) {
            cand.valid = true;
            if (t.has_num_min && t.has_num_max) {
                cand.query.op = morphekvg::PropertyOp::Between;
                cand.query.num_min = t.num_min;
                cand.query.num_max = t.num_max;
                cand.query.min_inclusive = t.min_inclusive;
                cand.query.max_inclusive = t.max_inclusive;
            } else if (t.has_num_min) {
                cand.query.op = t.min_inclusive ? morphekvg::PropertyOp::Gte
                                                : morphekvg::PropertyOp::Gt;
                cand.query.num_min = t.num_min;
                cand.query.min_inclusive = t.min_inclusive;
            } else {
                cand.query.op = t.max_inclusive ? morphekvg::PropertyOp::Lte
                                                : morphekvg::PropertyOp::Lt;
                cand.query.num_max = t.num_max;
                cand.query.max_inclusive = t.max_inclusive;
            }
            cand.satisfied_nodes.push_back(t.attr_node);
            for (const dendron::NodeId nid : t.num_nodes) {
                cand.satisfied_nodes.push_back(nid);
            }
            return cand;
        }
        if (t.has_prefix) {
            cand.valid = true;
            cand.query.op = morphekvg::PropertyOp::Prefix;
            cand.query.val = t.prefix_val;
            cand.satisfied_nodes.push_back(t.attr_node);
            cand.satisfied_nodes.push_back(t.prefix_node);
            return cand;
        }
        if (t.has_unit) {
            cand.valid = true;
            cand.query.op = morphekvg::PropertyOp::UnitEq;
            cand.query.val = t.unit_val;
            cand.satisfied_nodes.push_back(t.attr_node);
            cand.satisfied_nodes.push_back(t.unit_node);
            return cand;
        }
    }

    return {};
}

// ============================================================================
// Pass 3: morphekvg.row@1 Predicate Lowering
// ============================================================================

class RowPredicateLowerer {
public:
    RowPredicateLowerer(const dendron::AstModule& src,
                        const SelectAnalysis& analysis,
                        const std::unordered_set<dendron::NodeId>& skip_nodes)
        : src_(src)
        , analysis_(analysis)
        , skip_nodes_(skip_nodes)
        , iids_(irods_ops())
        , rids_(row_ops()) {
        builder_.set_schema_fingerprint(morphekvg::morphekvg_row_schema()->fingerprint());
    }

    std::optional<dendron::AstModule> lower(dendron::NodeView where_root) {
        auto root_id = lower_pred(where_root);
        if (!root_id.has_value()) {
            return std::nullopt;
        }
        builder_.add_root(*root_id);
        dendron::AstModule mod = builder_.build_mutable();
        const auto schema = morphekvg::morphekvg_row_schema();
        auto vr = dendron::Validator::validate(mod, *schema);
        if (!vr.ok()) {
            const bool is_user_limit = std::any_of(
                vr.diagnostics.begin(), vr.diagnostics.end(), [](const dendron::Diagnostic& d) {
                    return d.code == dendron::ErrorCode::DepthLimitExceeded ||
                           d.code == dendron::ErrorCode::NodeLimitExceeded;
                });
            if (is_user_limit) {
                throw std::invalid_argument(
                    "WHERE predicate exceeds Dendron AST limits: " +
                    format_diag_error(vr.diagnostics, "limit exceeded"));
            }
            throw std::runtime_error("Internal compiler error: invalid morphekvg.row@1 predicate: " +
                                     format_diag_error(vr.diagnostics, "validation failed"));
        }
        return mod;
    }

private:
    dendron::NodeId emit_field(const ResolvedCol& rc) {
        return builder_.node(rids_.row_field, dendron::NodeCategory::Expr)
            .attr("name", dendron::Value::from_string_view(rc.field))
            .attr("alias", dendron::Value::from_string_view(rc.alias))
            .build();
    }

    dendron::NodeId emit_typed_literal(std::string_view raw, bool is_numeric) {
        if (is_numeric) {
            if (auto iv = try_parse_i64(raw)) {
                return builder_.node(rids_.lit_i64, dendron::NodeCategory::Expr)
                    .attr("value", dendron::Value::from_i64(*iv))
                    .build();
            }
            if (auto fv = try_parse_strict_double(raw)) {
                return builder_.node(rids_.lit_f64, dendron::NodeCategory::Expr)
                    .attr("value", dendron::Value::from_f64(*fv))
                    .build();
            }
        }
        return builder_.node(rids_.lit_str, dendron::NodeCategory::Expr)
            .attr("value", dendron::Value::from_string_view(raw))
            .build();
    }

    static bool is_meta_value_col(const ResolvedCol& rc) noexcept {
        return rc.is_meta && rc.field == "v";
    }

    dendron::NodeId emit_meta_vn_not_null(const ResolvedCol& rc) {
        const ResolvedCol vn_rc{rc.alias, "vn", true, true};
        const dendron::NodeId vn_field = emit_field(vn_rc);
        const dendron::NodeId is_null_id =
            builder_.node(rids_.row_is_null, dendron::NodeCategory::Expr)
                .child(vn_field)
                .build();
        return builder_.node(rids_.logic_not, dendron::NodeCategory::Expr)
            .child(is_null_id)
            .build();
    }

    dendron::NodeId emit_chunked_logic(dendron::OpId logic_op,
                                       std::vector<dendron::NodeId> terms) {
        if (terms.size() == 1) {
            return terms[0];
        }
        while (terms.size() > 1) {
            if (terms.size() <= kMaxLogicChunkArity) {
                auto nb = builder_.node(logic_op, dendron::NodeCategory::Expr);
                for (const dendron::NodeId id : terms) {
                    nb.child(id);
                }
                return nb.build();
            }
            std::vector<dendron::NodeId> next;
            for (size_t i = 0; i < terms.size(); i += kMaxLogicChunkArity) {
                const size_t end = std::min(i + kMaxLogicChunkArity, terms.size());
                if (end - i == 1) {
                    next.push_back(terms[i]);
                } else {
                    auto nb = builder_.node(logic_op, dendron::NodeCategory::Expr);
                    for (size_t j = i; j < end; ++j) {
                        nb.child(terms[j]);
                    }
                    next.push_back(nb.build());
                }
            }
            terms = std::move(next);
        }
        return terms[0];
    }

    dendron::NodeId wrap_not_if(dendron::NodeId id, bool negated) {
        if (!negated) {
            return id;
        }
        return builder_.node(rids_.logic_not, dendron::NodeCategory::Expr)
            .child(id)
            .build();
    }

    dendron::OpId map_cmp_op(dendron::OpId src_op) const noexcept {
        if (src_op == iids_.cmp_eq) return rids_.cmp_eq;
        if (src_op == iids_.cmp_neq) return rids_.cmp_neq;
        if (src_op == iids_.cmp_lt) return rids_.cmp_lt;
        if (src_op == iids_.cmp_lte) return rids_.cmp_lte;
        if (src_op == iids_.cmp_gt) return rids_.cmp_gt;
        if (src_op == iids_.cmp_gte) return rids_.cmp_gte;
        return dendron::kInvalidOp;
    }

    ResolvedCol resolve_lhs(dendron::NodeView lhs_node) const {
        lhs_node = unwrap_group(src_, lhs_node, iids_);
        if (!lhs_node.valid() || lhs_node.op() != iids_.gq_col) {
            throw std::invalid_argument(
                "WHERE predicate LHS must be a direct column reference (functions are not supported)");
        }
        const std::string_view col_name = get_str_attr(lhs_node, "name");
        if (col_name.empty()) {
            throw std::invalid_argument("WHERE predicate LHS must reference a column");
        }
        return analysis_.resolve(col_name, true);
    }

    std::optional<dendron::NodeId> lower_pred(dendron::NodeView node) {
        if (!node.valid() || skip_nodes_.count(node.id()) != 0) {
            return std::nullopt;
        }
        const dendron::OpId op = node.op();
        const auto children = node.children();

        if (op == iids_.gq_group) {
            if (children.empty()) {
                return std::nullopt;
            }
            return lower_pred(dendron::NodeView(&src_, children[0]));
        }

        if (op == iids_.logic_all_of || op == iids_.logic_any_of) {
            std::vector<dendron::NodeId> lowered;
            lowered.reserve(children.size());
            for (const dendron::NodeId cid : children) {
                if (auto sub = lower_pred(dendron::NodeView(&src_, cid))) {
                    lowered.push_back(*sub);
                }
            }
            if (lowered.empty()) {
                return std::nullopt;
            }
            return emit_chunked_logic(
                op == iids_.logic_all_of ? rids_.logic_all_of : rids_.logic_any_of,
                std::move(lowered));
        }

        if (op == iids_.logic_not) {
            if (children.empty()) {
                return std::nullopt;
            }
            auto sub = lower_pred(dendron::NodeView(&src_, children[0]));
            if (!sub.has_value()) {
                return std::nullopt;
            }
            return wrap_not_if(*sub, true);
        }

        if (const dendron::OpId row_cmp = map_cmp_op(op); row_cmp != dendron::kInvalidOp) {
            if (children.size() != 2) {
                throw std::invalid_argument("Comparison predicate requires 2 children");
            }
            const ResolvedCol rc = resolve_lhs(dendron::NodeView(&src_, children[0]));
            const std::string_view rhs_str = get_str_attr(dendron::NodeView(&src_, children[1]), "value");
            const bool is_ordered_cmp =
                (op == iids_.cmp_lt || op == iids_.cmp_lte || op == iids_.cmp_gt || op == iids_.cmp_gte);
            if (is_ordered_cmp && is_meta_value_col(rc)) {
                if (const auto num = try_parse_strict_double(rhs_str)) {
                    const ResolvedCol vn_rc{rc.alias, "vn", true, true};
                    const dendron::NodeId not_null_id = emit_meta_vn_not_null(rc);
                    const dendron::NodeId lhs_id = emit_field(vn_rc);
                    const dendron::NodeId rhs_id =
                        builder_.node(rids_.lit_f64, dendron::NodeCategory::Expr)
                            .attr("value", dendron::Value::from_f64(*num))
                            .build();
                    const dendron::NodeId cmp_id =
                        builder_.node(row_cmp, dendron::NodeCategory::Expr)
                            .child(lhs_id)
                            .child(rhs_id)
                            .build();
                    return builder_.node(rids_.logic_all_of, dendron::NodeCategory::Expr)
                        .child(not_null_id)
                        .child(cmp_id)
                        .build();
                }
            }
            const dendron::NodeId lhs_id = emit_field(rc);
            const dendron::NodeId rhs_id = emit_typed_literal(rhs_str, rc.is_numeric);
            return builder_.node(row_cmp, dendron::NodeCategory::Expr)
                .child(lhs_id)
                .child(rhs_id)
                .build();
        }

        if (op == iids_.gq_like) {
            if (children.size() != 1) {
                throw std::invalid_argument("LIKE predicate requires 1 child");
            }
            const ResolvedCol rc = resolve_lhs(dendron::NodeView(&src_, children[0]));
            const std::string_view pattern = get_str_attr(node, "pattern");
            const bool negated = get_bool_attr(node, "negated", false);
            const dendron::NodeId lhs_id = emit_field(rc);
            const dendron::NodeId like_id = builder_.node(rids_.row_like, dendron::NodeCategory::Expr)
                                                .attr("pattern", dendron::Value::from_string_view(pattern))
                                                .attr("icase", dendron::Value::from_bool(false))
                                                .child(lhs_id)
                                                .build();
            return wrap_not_if(like_id, negated);
        }

        if (op == iids_.gq_between) {
            if (children.size() != 1) {
                throw std::invalid_argument("BETWEEN predicate requires 1 child");
            }
            const ResolvedCol rc = resolve_lhs(dendron::NodeView(&src_, children[0]));
            const std::string_view low = get_str_attr(node, "low");
            const std::string_view high = get_str_attr(node, "high");
            const bool negated = get_bool_attr(node, "negated", false);

            if (is_meta_value_col(rc)) {
                const auto lo = try_parse_strict_double(low);
                const auto hi = try_parse_strict_double(high);
                if (lo.has_value() && hi.has_value()) {
                    const ResolvedCol vn_rc{rc.alias, "vn", true, true};
                    const dendron::NodeId not_null_id = emit_meta_vn_not_null(rc);

                    const dendron::NodeId f_lo = emit_field(vn_rc);
                    const dendron::NodeId lit_lo =
                        builder_.node(rids_.lit_f64, dendron::NodeCategory::Expr)
                            .attr("value", dendron::Value::from_f64(*lo))
                            .build();
                    const dendron::NodeId gte_id =
                        builder_.node(rids_.cmp_gte, dendron::NodeCategory::Expr)
                            .child(f_lo)
                            .child(lit_lo)
                            .build();

                    const dendron::NodeId f_hi = emit_field(vn_rc);
                    const dendron::NodeId lit_hi =
                        builder_.node(rids_.lit_f64, dendron::NodeCategory::Expr)
                            .attr("value", dendron::Value::from_f64(*hi))
                            .build();
                    const dendron::NodeId lte_id =
                        builder_.node(rids_.cmp_lte, dendron::NodeCategory::Expr)
                            .child(f_hi)
                            .child(lit_hi)
                            .build();

                    const dendron::NodeId range_id =
                        builder_.node(rids_.logic_all_of, dendron::NodeCategory::Expr)
                            .child(gte_id)
                            .child(lte_id)
                            .build();
                    const dendron::NodeId cmp_part = wrap_not_if(range_id, negated);
                    return builder_.node(rids_.logic_all_of, dendron::NodeCategory::Expr)
                        .child(not_null_id)
                        .child(cmp_part)
                        .build();
                }
            }

            // Emit two distinct field nodes to guarantee strict tree structure (no shared NodeId).
            const dendron::NodeId f_lo = emit_field(rc);
            const dendron::NodeId lit_lo = emit_typed_literal(low, rc.is_numeric);
            const dendron::NodeId gte_id = builder_.node(rids_.cmp_gte, dendron::NodeCategory::Expr)
                                               .child(f_lo)
                                               .child(lit_lo)
                                               .build();

            const dendron::NodeId f_hi = emit_field(rc);
            const dendron::NodeId lit_hi = emit_typed_literal(high, rc.is_numeric);
            const dendron::NodeId lte_id = builder_.node(rids_.cmp_lte, dendron::NodeCategory::Expr)
                                               .child(f_hi)
                                               .child(lit_hi)
                                               .build();

            const dendron::NodeId all_id = builder_.node(rids_.logic_all_of, dendron::NodeCategory::Expr)
                                               .child(gte_id)
                                               .child(lte_id)
                                               .build();
            return wrap_not_if(all_id, negated);
        }

        if (op == iids_.gq_is_null) {
            if (children.size() != 1) {
                throw std::invalid_argument("IS NULL predicate requires 1 child");
            }
            const ResolvedCol rc = resolve_lhs(dendron::NodeView(&src_, children[0]));
            const bool negated = get_bool_attr(node, "negated", false);
            const dendron::NodeId lhs_id = emit_field(rc);
            const dendron::NodeId is_null_id =
                builder_.node(rids_.row_is_null, dendron::NodeCategory::Expr)
                    .child(lhs_id)
                    .build();
            return wrap_not_if(is_null_id, negated);
        }

        if (op == iids_.gq_in_list) {
            if (children.size() != 2) {
                throw std::invalid_argument("IN predicate requires 2 children");
            }
            const ResolvedCol rc = resolve_lhs(dendron::NodeView(&src_, children[0]));
            const bool negated = get_bool_attr(node, "negated", false);
            const dendron::NodeView vals_list(&src_, children[1]);
            if (vals_list.children().empty()) {
                throw std::invalid_argument("IN predicate list must be non-empty");
            }
            std::vector<dendron::NodeId> eq_terms;
            eq_terms.reserve(vals_list.children().size());
            for (const dendron::NodeId vid : vals_list.children()) {
                const std::string_view v = get_str_attr(dendron::NodeView(&src_, vid), "value");
                const dendron::NodeId f_id = emit_field(rc);
                const dendron::NodeId lit_id = emit_typed_literal(v, rc.is_numeric);
                eq_terms.push_back(builder_.node(rids_.cmp_eq, dendron::NodeCategory::Expr)
                                       .child(f_id)
                                       .child(lit_id)
                                       .build());
            }
            const dendron::NodeId any_id = emit_chunked_logic(rids_.logic_any_of, std::move(eq_terms));
            return wrap_not_if(any_id, negated);
        }

        throw std::invalid_argument("Unsupported WHERE predicate op in DendronQueryCompiler");
    }

    const dendron::AstModule& src_;
    const SelectAnalysis& analysis_;
    const std::unordered_set<dendron::NodeId>& skip_nodes_;
    const IrodsOpIds& iids_;
    const RowOpIds& rids_;
    dendron::AstBuilder builder_;
};

// ============================================================================
// Pass 3: Optional Z3 Contradiction Short-Circuit
// ============================================================================

#ifdef MORPHEKVG_PLUGIN_ENABLE_Z3
bool check_row_predicate_unsat_z3(const dendron::AstModule& pred_mod) noexcept {
    if (pred_mod.roots.size() != 1 || pred_mod.nodes.empty() ||
        pred_mod.nodes.size() > kMaxZ3AstNodes) {
        return false;
    }

    try {
        const auto schema = morphekvg::morphekvg_row_schema();
        const RowOpIds& rids = row_ops();

        enum class FieldSort : uint8_t { Unknown = 0, Real = 1, String = 2, Conflict = 3 };
        struct FieldInfo {
            FieldSort sort = FieldSort::Unknown;
            bool has_f64 = false;
        };
        std::unordered_map<std::string, FieldInfo> field_info;

        auto make_field_key = [](dendron::NodeView fnode) -> std::string {
            const std::string_view alias = get_str_attr(fnode, "alias");
            const std::string_view name = get_str_attr(fnode, "name");
            std::string key;
            key.reserve(alias.size() + 1 + name.size());
            key.append(alias);
            key.push_back('.');
            key.append(name);
            return key;
        };

        auto merge_sort = [](FieldSort cur, FieldSort incoming) -> FieldSort {
            if (cur == FieldSort::Unknown) return incoming;
            if (cur == incoming) return cur;
            return FieldSort::Conflict;
        };

        // Pre-scan comparisons to infer Z3 sort per field; fail-open on mixed/ambiguous sorts.
        // All numeric fields use Z3 Real sort (never Int) so float-capable fields like
        // SLD_LOAD_FACTOR > 1 AND < 2 remain SAT.
        for (size_t i = 0; i < pred_mod.nodes.size(); ++i) {
            const dendron::NodeView nv(&pred_mod, static_cast<dendron::NodeId>(i));
            const dendron::OpId op = nv.op();
            const bool is_cmp = (op == rids.cmp_eq || op == rids.cmp_neq || op == rids.cmp_lt ||
                                 op == rids.cmp_lte || op == rids.cmp_gt || op == rids.cmp_gte);
            if (!is_cmp || nv.children().size() != 2) {
                continue;
            }
            const dendron::NodeView lhs(&pred_mod, nv.children()[0]);
            const dendron::NodeView rhs(&pred_mod, nv.children()[1]);
            if (lhs.op() != rids.row_field) {
                continue;
            }
            FieldSort rhs_sort = FieldSort::Unknown;
            bool rhs_is_f64 = false;
            if (rhs.op() == rids.lit_i64) {
                rhs_sort = FieldSort::Real;
            } else if (rhs.op() == rids.lit_f64) {
                rhs_sort = FieldSort::Real;
                rhs_is_f64 = true;
            } else if (rhs.op() == rids.lit_str) {
                rhs_sort = FieldSort::String;
            } else {
                return false;
            }

            const std::string fkey = make_field_key(lhs);
            auto& slot = field_info[fkey];
            slot.sort = merge_sort(slot.sort, rhs_sort);
            if (rhs_is_f64) {
                slot.has_f64 = true;
            }
            if (slot.sort == FieldSort::Conflict) {
                return false;
            }
        }

        z3::context zctx;
        dendron::smt::Z3LoweringContext lctx(zctx, *schema);
        lctx.set_dialect_lowerer(
            [&](dendron::smt::Z3LoweringContext& ctx,
                dendron::NodeView node) -> std::optional<dendron::smt::LowerResult> {
                const dendron::OpId op = node.op();
                if (op == rids.row_field) {
                    const std::string fkey = make_field_key(node);
                    const auto it = field_info.find(fkey);
                    const FieldSort fs =
                        (it != field_info.end()) ? it->second.sort : FieldSort::String;
                    switch (fs) {
                        case FieldSort::Real:
                            return dendron::smt::LowerResult::success(ctx.real_var(fkey));
                        case FieldSort::String:
                            return dendron::smt::LowerResult::success(ctx.string_var(fkey));
                        default:
                            return dendron::smt::LowerResult::failure(node.id(), "ambiguous field sort");
                    }
                }
                // Sound over-approximation for LIKE / IS NULL / has_edge:
                // replace with a fresh unconstrained boolean variable per AST node.
                // If the relaxed formula is UNSAT, the original formula is provably UNSAT.
                if (op == rids.row_like || op == rids.row_is_null || op == rids.row_has_edge) {
                    ctx.mark_uninterpreted();
                    const std::string uvar = "__uninterp_" + std::to_string(node.id());
                    return dendron::smt::LowerResult::success(ctx.bool_var(uvar), true);
                }
                return dendron::smt::LowerResult::failure(node.id(), "unsupported row op for Z3");
            });

        const auto is_string_ordered_cmp = [&](dendron::NodeView node) -> bool {
            const dendron::OpId op = node.op();
            if ((op != rids.cmp_lt && op != rids.cmp_lte && op != rids.cmp_gt &&
                 op != rids.cmp_gte) ||
                node.children().size() != 2) {
                return false;
            }
            const dendron::NodeView lhs(&pred_mod, node.children()[0]);
            const dendron::NodeView rhs(&pred_mod, node.children()[1]);
            if (rhs.op() == rids.lit_str) {
                return true;
            }
            if (lhs.op() == rids.row_field) {
                const auto it = field_info.find(make_field_key(lhs));
                if (it == field_info.end() || it->second.sort == FieldSort::String) {
                    return true;
                }
            }
            return false;
        };

        const auto is_large_i64_mixed_cmp = [&](dendron::NodeView node) -> bool {
            const dendron::OpId op = node.op();
            const bool is_cmp = (op == rids.cmp_eq || op == rids.cmp_neq || op == rids.cmp_lt ||
                                 op == rids.cmp_lte || op == rids.cmp_gt || op == rids.cmp_gte);
            if (!is_cmp || node.children().size() != 2) {
                return false;
            }
            const dendron::NodeView lhs(&pred_mod, node.children()[0]);
            const dendron::NodeView rhs(&pred_mod, node.children()[1]);
            if (lhs.op() != rids.row_field || rhs.op() != rids.lit_i64) {
                return false;
            }
            const auto it = field_info.find(make_field_key(lhs));
            if (it == field_info.end() || !it->second.has_f64) {
                return false;
            }
            const dendron::AttrEntry* val_attr = rhs.find_attr("value");
            if (val_attr == nullptr || val_attr->value.type_id() != dendron::kTypeInt64) {
                return false;
            }
            const int64_t iv = val_attr->value.as_i64();
            return iv > kMaxExactDoubleInt || iv < -kMaxExactDoubleInt;
        };

        auto lower_pred_node = [&](auto&& self, dendron::NodeId nid) -> dendron::smt::LowerResult {
            const dendron::NodeView nv(&pred_mod, nid);
            const dendron::OpId op = nv.op();

            // Over-approximate ordered comparisons on String fields as unconstrained fresh booleans
            // to match BytecodeVM's `Null < ""` semantics (preventing false UNSAT on e.g.
            // `DATA_COMMENTS < ''`), while still catching string equality/inequality contradictions.
            if (is_string_ordered_cmp(nv)) {
                lctx.mark_uninterpreted();
                const std::string uvar = "__uninterp_str_ord_" + std::to_string(nid);
                return dendron::smt::LowerResult::success(lctx.bool_var(uvar), true);
            }

            // Over-approximate comparisons involving i64 literals outside exact IEEE-754 double
            // precision (|v| > 2^53) on fields that also compare against f64 literals, matching
            // BytecodeVM's i64->f64 mixed comparison rounding.
            if (is_large_i64_mixed_cmp(nv)) {
                lctx.mark_uninterpreted();
                const std::string uvar = "__uninterp_i64_f64_" + std::to_string(nid);
                return dendron::smt::LowerResult::success(lctx.bool_var(uvar), true);
            }

            if (op == rids.logic_all_of) {
                z3::expr_vector args(zctx);
                bool uninterp = false;
                for (const dendron::NodeId cid : nv.children()) {
                    auto r = self(self, cid);
                    if (!r.ok() || !r.expr.has_value()) return r;
                    args.push_back(dendron::smt::coerce_to_bool(zctx, *r.expr));
                    uninterp = uninterp || r.has_uninterpreted;
                }
                if (args.empty()) {
                    return dendron::smt::LowerResult::success(zctx.bool_val(true), uninterp);
                }
                return dendron::smt::LowerResult::success(z3::mk_and(args), uninterp);
            }
            if (op == rids.logic_any_of) {
                z3::expr_vector args(zctx);
                bool uninterp = false;
                for (const dendron::NodeId cid : nv.children()) {
                    auto r = self(self, cid);
                    if (!r.ok() || !r.expr.has_value()) return r;
                    args.push_back(dendron::smt::coerce_to_bool(zctx, *r.expr));
                    uninterp = uninterp || r.has_uninterpreted;
                }
                if (args.empty()) {
                    return dendron::smt::LowerResult::success(zctx.bool_val(false), uninterp);
                }
                return dendron::smt::LowerResult::success(z3::mk_or(args), uninterp);
            }
            if (op == rids.logic_not && nv.children().size() == 1) {
                auto r = self(self, nv.children()[0]);
                if (!r.ok() || !r.expr.has_value()) return r;
                return dendron::smt::LowerResult::success(
                    !dendron::smt::coerce_to_bool(zctx, *r.expr), r.has_uninterpreted);
            }

            return lctx.lower_expr(pred_mod, nid);
        };

        const auto lowered = lower_pred_node(lower_pred_node, pred_mod.roots[0]);
        if (!lowered.ok() || !lowered.expr.has_value() || !lowered.expr->is_bool()) {
            return false;
        }

        z3::solver solver(zctx);
        z3::params params(zctx);
        params.set("timeout", kZ3TimeoutMs);
        solver.set(params);
        solver.add(*lowered.expr);
        return solver.check() == z3::unsat;
    } catch (...) {
        return false;
    }
}
#endif

// ============================================================================
// Pass 3: lite3.lens@1 CompiledLens Generation
// ============================================================================

bool build_projection_lens(const CompiledQuery& cq, morphe::Buffer& lens_out) {
    lens_out.clear();
    if (cq.has_aggregates || !cq.groups.empty()) {
        return false;
    }

    std::vector<std::string_view> root_fields;
    std::unordered_set<std::string_view> seen;
    auto add_field = [&](std::string_view alias, std::string_view prop) {
        if (alias == cq.root_alias && !prop.empty() && seen.insert(prop).second) {
            root_fields.push_back(prop);
        }
    };
    for (const auto& p : cq.projections) {
        add_field(p.alias, p.prop);
    }
    for (const auto& s : cq.sorts) {
        add_field(s.alias, s.prop);
    }
    if (root_fields.empty()) {
        return false;
    }

    const auto lens_schema = dendron::default_lens_schema();
    const LensOpIds& lids = lens_ops();

    dendron::AstBuilder lb;
    lb.set_schema_fingerprint(lens_schema->fingerprint());
    auto seq_builder = lb.node(lids.control_seq, dendron::NodeCategory::Stmt);
    for (const std::string_view field : root_fields) {
        const dendron::NodeId cp = lb.node(lids.copy_field, dendron::NodeCategory::Stmt)
                                       .attr("src", dendron::Value::from_string_view(field))
                                       .attr("dst", dendron::Value::from_string_view(field))
                                       .build();
        seq_builder.child(cp);
    }
    const dendron::NodeId seq_root = seq_builder.build();
    lb.add_root(seq_root);

    dendron::AstModule lens_mod = lb.build_mutable();
    auto vr = dendron::Validator::validate(lens_mod, *lens_schema);
    if (!vr.ok()) {
        throw std::runtime_error("Internal compiler error: invalid lite3.lens@1 AST: " +
                                 format_diag_error(vr.diagnostics, "validation failed"));
    }
    auto enc = dendron::encode_lite3(lens_mod, *lens_schema, lens_out);
    if (!enc.ok()) {
        throw std::runtime_error("Internal compiler error: failed to encode lite3.lens@1 AST: " +
                                 format_diag_error(enc.diagnostics(), "encode failed"));
    }
    return true;
}

// ============================================================================
// Envelope Serialization (exact DendronQueryExecutor::parse_envelope format)
// ============================================================================

void pack_node_ids_bytes(const std::vector<uint64_t>& node_ids,
                         std::vector<std::byte>& out) {
    out.resize(node_ids.size() * sizeof(uint64_t));
    auto* raw = reinterpret_cast<uint8_t*>(out.data());
    for (size_t i = 0; i < node_ids.size(); ++i) {
        morphekvg::rpc_detail::write_u64_le(raw + i * sizeof(uint64_t), node_ids[i]);
    }
}

void serialize_envelope_common(const CompiledQuery& cq,
                               const std::vector<uint64_t>* override_nodes,
                               morphe::Buffer& env) {
    env.clear();
    env.init_object();
    env.set_str(0, "root_alias"_hk, cq.root_alias);

    // 1. seed
    const size_t seed_ofs = env.set_obj(0, "seed"_hk);
    if (override_nodes != nullptr) {
        env.set_str(seed_ofs, "type"_hk, "nodes");
        std::vector<std::byte> packed;
        pack_node_ids_bytes(*override_nodes, packed);
        env.set_bytes(seed_ofs, "ids"_hk, std::span<const std::byte>(packed.data(), packed.size()));
    } else {
        switch (cq.seed.kind) {
            case SeedPlan::Kind::ExplicitNodes: {
                env.set_str(seed_ofs, "type"_hk, "nodes");
                std::vector<std::byte> packed;
                pack_node_ids_bytes(cq.seed.node_ids, packed);
                env.set_bytes(seed_ofs, "ids"_hk,
                              std::span<const std::byte>(packed.data(), packed.size()));
                break;
            }
            case SeedPlan::Kind::ExactKey:
            case SeedPlan::Kind::ExactComposite: {
                // Placeholder empty `nodes` seed; CatalogStore resolves `raw_key` and calls
                // `build_envelope_for_resolved_nodes` with the resolved SID(s).
                env.set_str(seed_ofs, "type"_hk, "nodes");
                env.set_bytes(seed_ofs, "ids"_hk, std::span<const std::byte>{});
                break;
            }
            case SeedPlan::Kind::SubtreePrefix:
            case SeedPlan::Kind::KvPrefix: {
                env.set_str(seed_ofs, "type"_hk, "kv_prefix");
                env.set_str(seed_ofs, "prefix"_hk, cq.seed.kv_prefix);
                env.set_i64(seed_ofs, "limit"_hk, static_cast<int64_t>(cq.seed.scan_limit));
                break;
            }
            case SeedPlan::Kind::PropertyIndexScan: {
                env.set_str(seed_ofs, "type"_hk, "prop_index");
                env.set_str(seed_ofs, "scope"_hk, cq.seed.prop_scope);
                env.set_str(seed_ofs, "attr"_hk, cq.seed.prop_query.attr);
                env.set_i64(seed_ofs, "op"_hk, static_cast<int64_t>(cq.seed.prop_query.op));
                if (!cq.seed.prop_query.val.empty()) {
                    env.set_str(seed_ofs, "val"_hk, cq.seed.prop_query.val);
                }
                if (std::isfinite(cq.seed.prop_query.num_min)) {
                    env.set_f64(seed_ofs, "num_min"_hk, cq.seed.prop_query.num_min);
                }
                if (std::isfinite(cq.seed.prop_query.num_max)) {
                    env.set_f64(seed_ofs, "num_max"_hk, cq.seed.prop_query.num_max);
                }
                env.set_bool(seed_ofs, "min_inclusive"_hk, cq.seed.prop_query.min_inclusive);
                env.set_bool(seed_ofs, "max_inclusive"_hk, cq.seed.prop_query.max_inclusive);
                env.set_i64(seed_ofs, "limit"_hk, static_cast<int64_t>(cq.seed.scan_limit));
                break;
            }
        }
    }

    // 2. steps
    if (!cq.steps.empty()) {
        const size_t steps_ofs = env.set_arr(0, "steps"_hk);
        for (const auto& st : cq.steps) {
            const size_t s_ofs = env.arr_append_obj(steps_ofs);
            env.set_str(s_ofs, "dir"_hk, st.dir == PathStep::Direction::Out ? "out" : "in");
            env.set_str(s_ofs, "label"_hk, st.label);
            env.set_str(s_ofs, "as"_hk, st.as_alias);
            if (!st.from_alias.empty()) {
                env.set_str(s_ofs, "from"_hk, st.from_alias);
            }
        }
    }

    // 3. predicate_l3 / lens_l3 / ctx_l3
    if (cq.has_predicate && cq.predicate_l3.size() > 0) {
        env.set_bytes(0, "predicate_l3"_hk, buffer_as_bytes(cq.predicate_l3));
    }
    if (cq.has_lens && cq.lens_l3.size() > 0) {
        env.set_bytes(0, "lens_l3"_hk, buffer_as_bytes(cq.lens_l3));
    }
    if (cq.ctx_l3.size() > 0) {
        env.set_bytes(0, "ctx_l3"_hk, buffer_as_bytes(cq.ctx_l3));
    }

    // 4. projections
    if (!cq.projections.empty()) {
        const size_t proj_ofs = env.set_arr(0, "projections"_hk);
        for (const auto& p : cq.projections) {
            const size_t p_ofs = env.arr_append_obj(proj_ofs);
            env.set_str(p_ofs, "alias"_hk, p.alias);
            env.set_str(p_ofs, "prop"_hk, p.prop);
            if (p.agg != morphekvg::Query::AggOp::None) {
                env.set_i64(p_ofs, "agg"_hk, static_cast<int64_t>(p.agg));
            }
            if (p.distinct) {
                env.set_bool(p_ofs, "distinct"_hk, true);
            }
        }
    }

    // 5. sorts
    if (!cq.sorts.empty()) {
        const size_t sorts_ofs = env.set_arr(0, "sorts"_hk);
        for (const auto& s : cq.sorts) {
            const size_t s_ofs = env.arr_append_obj(sorts_ofs);
            env.set_str(s_ofs, "alias"_hk, s.alias);
            env.set_str(s_ofs, "prop"_hk, s.prop);
            env.set_bool(s_ofs, "asc"_hk, s.asc);
        }
    }

    // 6. groups
    if (!cq.groups.empty()) {
        const size_t groups_ofs = env.set_arr(0, "groups"_hk);
        for (const auto& g : cq.groups) {
            const size_t g_ofs = env.arr_append_obj(groups_ofs);
            env.set_str(g_ofs, "alias"_hk, g.alias);
            env.set_str(g_ofs, "prop"_hk, g.prop);
        }
    }

    // 7. distinct / limit / offset / flat_rows
    if (cq.is_distinct) {
        env.set_bool(0, "distinct"_hk, true);
    }
    if (cq.limit.has_value()) {
        env.set_i64(0, "limit"_hk, static_cast<int64_t>(*cq.limit));
    }
    if (cq.offset.has_value()) {
        env.set_i64(0, "offset"_hk, static_cast<int64_t>(*cq.offset));
    }
    env.set_bool(0, "flat_rows"_hk, true);
}

// ============================================================================
// DML Compilation Helpers
// ============================================================================

void collect_dml_conditions(const dendron::AstModule& mod,
                            dendron::NodeView node,
                            std::string_view entity_type,
                            const IrodsOpIds& ids,
                            std::vector<DmlCondition>& out) {
    node = unwrap_group(mod, node, ids);
    if (!node.valid()) {
        return;
    }
    const dendron::OpId op = node.op();
    const auto children = node.children();

    if (op == ids.logic_all_of) {
        for (const dendron::NodeId cid : children) {
            collect_dml_conditions(mod, dendron::NodeView(&mod, cid), entity_type, ids, out);
        }
        return;
    }
    if (op == ids.logic_any_of) {
        throw std::invalid_argument("DML WHERE clause does not support logical OR");
    }
    if (op == ids.logic_not) {
        throw std::invalid_argument("DML WHERE clause does not support logical NOT");
    }

    if (children.empty()) {
        throw std::invalid_argument("DML WHERE predicate missing LHS column");
    }
    const dendron::NodeView lhs_node = unwrap_group(mod, dendron::NodeView(&mod, children[0]), ids);
    if (!lhs_node.valid() || lhs_node.op() != ids.gq_col) {
        throw std::invalid_argument(
            "DML WHERE predicate LHS must be a direct column reference (functions are not supported)");
    }
    const std::string_view col_name = get_str_attr(lhs_node, "name");
    if (col_name.empty()) {
        throw std::invalid_argument("DML WHERE predicate LHS must reference a column");
    }
    std::string prop = map_dml_column(entity_type, col_name);

    if (is_cmp_op(op, ids)) {
        if (children.size() != 2) {
            throw std::invalid_argument("DML comparison predicate requires 2 children");
        }
        const std::string_view val = get_str_attr(dendron::NodeView(&mod, children[1]), "value");
        DmlCondition cond;
        cond.property = std::move(prop);
        cond.op = std::string(cmp_op_token(op, ids));
        cond.value = std::string(val);
        out.push_back(std::move(cond));
        return;
    }

    if (op == ids.gq_in_list) {
        if (children.size() != 2) {
            throw std::invalid_argument("DML IN predicate requires 2 children");
        }
        const bool negated = get_bool_attr(node, "negated", false);
        const dendron::NodeView vals_list(&mod, children[1]);
        DmlCondition cond;
        cond.property = std::move(prop);
        cond.op = negated ? "not in" : "in";
        cond.negated = negated;
        cond.values.reserve(vals_list.children().size());
        for (const dendron::NodeId vid : vals_list.children()) {
            cond.values.emplace_back(get_str_attr(dendron::NodeView(&mod, vid), "value"));
        }
        if (!cond.values.empty()) {
            cond.value = cond.values.front();
        }
        out.push_back(std::move(cond));
        return;
    }

    if (op == ids.gq_like) {
        const bool negated = get_bool_attr(node, "negated", false);
        DmlCondition cond;
        cond.property = std::move(prop);
        cond.op = negated ? "not like" : "like";
        cond.value = std::string(get_str_attr(node, "pattern"));
        cond.negated = negated;
        out.push_back(std::move(cond));
        return;
    }

    if (op == ids.gq_is_null) {
        const bool negated = get_bool_attr(node, "negated", false);
        DmlCondition cond;
        cond.property = std::move(prop);
        cond.op = negated ? "is_not_null" : "is_null";
        cond.is_null = !negated;
        cond.negated = negated;
        out.push_back(std::move(cond));
        return;
    }

    if (op == ids.gq_between) {
        const bool negated = get_bool_attr(node, "negated", false);
        DmlCondition cond;
        cond.property = std::move(prop);
        cond.op = negated ? "not between" : "between";
        cond.value = std::string(get_str_attr(node, "low"));
        cond.high_value = std::string(get_str_attr(node, "high"));
        cond.negated = negated;
        out.push_back(std::move(cond));
        return;
    }

    throw std::invalid_argument("Unsupported predicate op in DML WHERE clause");
}

CompiledDmlPlan compile_single_dml_node(const dendron::AstModule& mod,
                                        dendron::NodeView stmt,
                                        const IrodsOpIds& ids) {
    CompiledDmlPlan plan;
    const dendron::OpId op = stmt.op();
    if (op == ids.dml_insert) {
        plan.action = DmlAction::Insert;
    } else if (op == ids.dml_update) {
        plan.action = DmlAction::Update;
    } else if (op == ids.dml_remove) {
        plan.action = DmlAction::Remove;
    } else {
        throw std::invalid_argument("Expected irods.dml.{insert,update,remove} node");
    }

    const std::string_view raw_target = get_str_attr(stmt, "target_entity");
    const std::string_view resolved_entity = resolve_dml_entity(raw_target);
    if (resolved_entity.empty()) {
        throw std::invalid_argument("Unknown DML target entity: " + std::string(raw_target));
    }
    plan.entity_type = std::string(resolved_entity);

    const auto children = stmt.children();
    auto parse_assignments = [&](dendron::NodeView assign_list) {
        plan.properties.reserve(assign_list.children().size());
        for (const dendron::NodeId aid : assign_list.children()) {
            const dendron::NodeView a(&mod, aid);
            const std::string_view col = get_str_attr(a, "column");
            const std::string_view val = get_str_attr(a, "value");
            const bool is_null = get_bool_attr(a, "is_null", false);
            std::string mapped = map_dml_column(plan.entity_type, col);
            if (is_null) {
                plan.null_properties.push_back(std::move(mapped));
            } else {
                plan.properties.emplace_back(std::move(mapped), std::string(val));
            }
        }
    };

    if (plan.action == DmlAction::Insert) {
        if (children.empty()) {
            throw std::invalid_argument("irods.dml.insert missing assignments");
        }
        parse_assignments(dendron::NodeView(&mod, children[0]));
    } else if (plan.action == DmlAction::Update) {
        if (children.empty()) {
            throw std::invalid_argument("irods.dml.update missing assignments");
        }
        parse_assignments(dendron::NodeView(&mod, children[0]));
        if (children.size() >= 2) {
            const dendron::NodeView where_nv(&mod, children[1]);
            if (where_nv.op() != ids.lit_null) {
                collect_dml_conditions(mod, where_nv, plan.entity_type, ids, plan.conditions);
            }
        }
    } else {
        if (!children.empty()) {
            const dendron::NodeView where_nv(&mod, children[0]);
            if (where_nv.op() != ids.lit_null) {
                collect_dml_conditions(mod, where_nv, plan.entity_type, ids, plan.conditions);
            }
        }
    }

    return plan;
}

} // namespace

// ============================================================================
// Public CompiledQuery / DendronQueryCompiler Methods
// ============================================================================

void CompiledQuery::build_envelope_for_resolved_nodes(const std::vector<uint64_t>& node_ids,
                                                      morphe::Buffer& out) const {
    serialize_envelope_common(*this, &node_ids, out);
}

CompiledQuery DendronQueryCompiler::compile_select(
    const dendron::AstModule& mod,
    const irods::experimental::genquery2::options* opts,
    const std::vector<uint64_t>& explicit_starts) const {
    // Fail-closed 3-tier + domain validation
    const auto val_res = gq2::validate_irods_ast(mod);
    if (!val_res.ok()) {
        throw std::invalid_argument("Invalid iRODS Dendron AST: " +
                                    format_diag_error(val_res.diagnostics(), "validation failed"));
    }
    if (gq2::classify_dendron_ast(mod) != gq2::dendron_statement_kind::select) {
        throw std::invalid_argument("Expected irods.genquery.select AST module");
    }

    const IrodsOpIds& iids = irods_ops();
    const dendron::NodeView select_node(&mod, mod.roots[0]);
    const auto slots = select_node.children();
    const dendron::NodeView projs_list(&mod, slots[0]);

    const bool has_where =
        (slots.size() >= 2 && dendron::NodeView(&mod, slots[1]).op() != iids.lit_null);
    const bool has_group_by =
        (slots.size() >= 3 && dendron::NodeView(&mod, slots[2]).op() != iids.lit_null);
    const bool has_order_by =
        (slots.size() >= 4 && dendron::NodeView(&mod, slots[3]).op() != iids.lit_null);
    const bool has_range =
        (slots.size() >= 5 && dendron::NodeView(&mod, slots[4]).op() != iids.lit_null);

    // ------------------------------------------------------------------------
    // Pass 1: Collect references, check denormalization elision, extract seed
    // ------------------------------------------------------------------------
    SelectAnalysis analysis;
    const std::string_view raw_from = get_str_attr(select_node, "from_entity");
    if (!raw_from.empty()) {
        const std::string_view mapped_from = resolve_dml_entity(raw_from);
        if (mapped_from.empty()) {
            throw std::invalid_argument("Unknown select from_entity: " + std::string(raw_from));
        }
        analysis.explicit_from_entity = std::string(mapped_from);
        if (analysis.explicit_from_entity == "DataObject") {
            analysis.has_data_object_ref = true;
        } else if (analysis.explicit_from_entity == "Collection") {
            analysis.has_coll_only_ref = true;
        }
    }

    collect_expr_refs(mod, projs_list, iids, false, analysis);
    if (has_where) {
        collect_expr_refs(mod, dendron::NodeView(&mod, slots[1]), iids, true, analysis);
    }
    if (has_group_by) {
        collect_expr_refs(mod, dendron::NodeView(&mod, slots[2]), iids, false, analysis);
    }
    if (has_order_by) {
        collect_expr_refs(mod, dendron::NodeView(&mod, slots[3]), iids, false, analysis);
    }

    analysis.can_elide_collection_hop =
        analysis.has_data_object_ref && !analysis.has_coll_only_ref;

    std::vector<dendron::NodeId> conj_terms;
    if (has_where) {
        flatten_top_level_and(mod, dendron::NodeView(&mod, slots[1]), iids, conj_terms);
    }

    // Check PropertyIndex AVU seeding candidate before deciding whether Metadata hop can be elided
    const AvuSeedCandidate avu_cand = try_extract_avu_seed(mod, conj_terms, iids);

    // Helper: check if `where` has any OTHER Metadata references outside `avu_cand.satisfied_nodes`
    auto has_residual_metadata_in_where = [&](const std::unordered_set<dendron::NodeId>& satisfied) {
        if (!has_where) {
            return false;
        }
        bool found = false;
        auto walk = [&](auto&& self, dendron::NodeView nv) -> void {
            if (found || !nv.valid() || satisfied.count(nv.id()) != 0) {
                return;
            }
            if (nv.op() == iids.gq_col) {
                const GraphMap* gm = resolve_column(get_str_attr(nv, "name"));
                if (gm != nullptr && gm->entity_type == "Metadata") {
                    found = true;
                }
                return;
            }
            for (const dendron::NodeId cid : nv.children()) {
                self(self, dendron::NodeView(&mod, cid));
            }
        };
        walk(walk, dendron::NodeView(&mod, slots[1]));
        return found;
    };

    // Determine seed according to strict priority order
    SeedPlan seed;
    bool seed_chosen = false;
    std::unordered_set<dendron::NodeId> elided_where_nodes;
    bool force_unsat = false;

    auto from_allows = [&](std::string_view candidate_entity) -> bool {
        return analysis.explicit_from_entity.empty() ||
               analysis.explicit_from_entity == candidate_entity;
    };

    // Priority 1: Explicit start nodes
    if (!explicit_starts.empty()) {
        seed.kind = SeedPlan::Kind::ExplicitNodes;
        seed.node_ids = explicit_starts;
        seed_chosen = true;
    }

    // Collect top-level single-column equality predicates for Priority 2 & Priority 5
    struct EqTerm {
        std::string upper_col;
        std::string value;
        dendron::NodeId node_id = dendron::kInvalidNode;
    };
    std::vector<EqTerm> eq_terms;
    for (const dendron::NodeId tid : conj_terms) {
        const dendron::NodeView term = unwrap_group(mod, dendron::NodeView(&mod, tid), iids);
        if (term.op() == iids.cmp_eq && term.children().size() == 2) {
            const dendron::NodeView lhs(&mod, term.children()[0]);
            const dendron::NodeView rhs(&mod, term.children()[1]);
            if (lhs.op() == iids.gq_col && rhs.op() == iids.lit_str) {
                const std::string_view val = get_str_attr(rhs, "value");
                if (!val.empty()) {
                    eq_terms.push_back(EqTerm{
                        ascii_to_upper(get_str_attr(lhs, "name")),
                        std::string(val),
                        tid,
                    });
                }
            }
        }
    }

    auto find_eq = [&](std::string_view upper_col) -> const EqTerm* {
        for (const auto& eq : eq_terms) {
            if (eq.upper_col == upper_col) {
                return &eq;
            }
        }
        return nullptr;
    };

    // Priority 2: Exact composite COLL_NAME = C AND DATA_NAME = N
    if (!seed_chosen && from_allows("DataObject")) {
        const EqTerm* eq_coll = find_eq("COLL_NAME");
        const EqTerm* eq_data = find_eq("DATA_NAME");
        if (eq_coll != nullptr && eq_data != nullptr) {
            seed.kind = SeedPlan::Kind::ExactComposite;
            seed.raw_key = index_key_data_path(eq_coll->value, eq_data->value);
            seed.target_entity = "DataObject";
            seed_chosen = true;
        }
    }

    // Priority 3: PropertyIndex AVU seeding
    if (!seed_chosen && avu_cand.valid && from_allows(avu_cand.target_entity)) {
        seed.kind = SeedPlan::Kind::PropertyIndexScan;
        seed.prop_scope = avu_cand.scope;
        seed.prop_query = avu_cand.query;
        seed.target_entity = avu_cand.target_entity;
        seed_chosen = true;
        if (avu_cand.range_unsat) {
            force_unsat = true;
        }

        std::unordered_set<dendron::NodeId> sat_set(avu_cand.satisfied_nodes.begin(),
                                                    avu_cand.satisfied_nodes.end());
        if (!analysis.has_metadata_in_non_where && !has_residual_metadata_in_where(sat_set)) {
            // PropertyIndex completely satisfies all Metadata predicates and Metadata is not
            // projected/sorted/grouped -> elide HAS_METADATA hop and satisfied WHERE nodes!
            elided_where_nodes = std::move(sat_set);
        }
        // Note: When HAS_METADATA is retained, NEVER drop AVU value predicates; RowPredicateLowerer
        // evaluates numeric comparisons per-AVU row against the `Metadata.vn` numeric mirror.
    }

    // Priority 4: Recursive subtree recognition (`ils -r` fast path)
    if (!seed_chosen) {
        for (const dendron::NodeId tid : conj_terms) {
            const SubtreeMatch sm = try_match_subtree_term(mod, dendron::NodeView(&mod, tid), iids);
            if (!sm.matched) {
                continue;
            }
            const bool use_data_root =
                (analysis.explicit_from_entity == "DataObject") ||
                (analysis.explicit_from_entity.empty() && analysis.has_data_object_ref);
            if (use_data_root && from_allows("DataObject")) {
                seed.kind = SeedPlan::Kind::SubtreePrefix;
                seed.target_entity = "DataObject";
                seed.kv_prefix = make_dir_prefix("idx:DataObject:pn:", sm.normalized_path);
                seed_chosen = true;
                break;
            }
            if (from_allows("Collection")) {
                seed.kind = SeedPlan::Kind::SubtreePrefix;
                seed.target_entity = "Collection";
                if (sm.has_exact_root) {
                    // Single prefix without trailing '/' scans both the exact root collection and
                    // all descendants in one RPC; the un-elided predicate filters out siblings.
                    seed.kv_prefix = index_key_coll_path(sm.normalized_path);
                    seed.exact_root_key = seed.kv_prefix;
                } else {
                    seed.kv_prefix = make_dir_prefix("idx:Collection:path:", sm.normalized_path);
                }
                seed_chosen = true;
                break;
            }
        }
    }

    // Priority 5: Exact single-column index lookup
    if (!seed_chosen) {
        auto try_exact = [&](std::string_view col,
                             std::string_view entity,
                             auto key_fn) -> bool {
            if (!from_allows(entity)) {
                return false;
            }
            if (const EqTerm* eq = find_eq(col)) {
                auto key = key_fn(eq->value);
                if (!key.has_value()) {
                    return false;
                }
                seed.kind = SeedPlan::Kind::ExactKey;
                seed.raw_key = std::move(*key);
                seed.target_entity = std::string(entity);
                seed_chosen = true;
                return true;
            }
            return false;
        };

        auto id_key = [](EntityType et) {
            return [et](const std::string& v) -> std::optional<std::string> {
                const auto id = try_parse_u64(v);
                if (!id.has_value()) {
                    return std::nullopt;
                }
                return index_key_id(et, *id);
            };
        };
        auto name_key = [](EntityType et) {
            return [et](const std::string& v) -> std::optional<std::string> {
                return index_key_name(et, v);
            };
        };

        if (!try_exact("DATA_ID", "DataObject", id_key(EntityType::DataObject)) &&
            !try_exact("DATA_ACCESS_DATA_ID", "DataObject", id_key(EntityType::DataObject)) &&
            !try_exact("RULE_EXEC_ID", "Rule", id_key(EntityType::Rule)) &&
            !try_exact("DELAY_RULE_ID", "Rule", id_key(EntityType::Rule)) &&
            !try_exact("TICKET_ID", "Ticket", id_key(EntityType::Ticket)) &&
            !try_exact("TICKET_STRING", "Ticket",
                       [](const std::string& v) -> std::optional<std::string> {
                           return index_key_ticket_str(v);
                       })) {
            // COLL_NAME exact: for DataObject root, scan `idx:DataObject:pn:<P>/`;
            // for Collection root, single exact key `idx:Collection:path:<P>`.
            if (const EqTerm* eq_coll = find_eq("COLL_NAME")) {
                const std::string norm = normalize_coll_path(eq_coll->value);
                const bool use_data_root =
                    (analysis.explicit_from_entity == "DataObject") ||
                    (analysis.explicit_from_entity.empty() && analysis.has_data_object_ref);
                if (use_data_root && from_allows("DataObject")) {
                    seed.kind = SeedPlan::Kind::KvPrefix;
                    seed.kv_prefix = make_dir_prefix("idx:DataObject:pn:", norm);
                    seed.target_entity = "DataObject";
                    seed_chosen = true;
                } else if (from_allows("Collection")) {
                    seed.kind = SeedPlan::Kind::ExactKey;
                    seed.raw_key = index_key_coll_path(norm);
                    seed.target_entity = "Collection";
                    seed_chosen = true;
                }
            }
        }

        if (!seed_chosen) {
            if (const EqTerm* eq_parent = find_eq("COLL_PARENT_NAME");
                eq_parent != nullptr && from_allows("Collection") && !analysis.has_data_object_ref) {
                seed.kind = SeedPlan::Kind::KvPrefix;
                seed.kv_prefix = make_dir_prefix("idx:Collection:path:",
                                                 normalize_coll_path(eq_parent->value));
                seed.target_entity = "Collection";
                seed_chosen = true;
            }
        }

        if (!seed_chosen) {
            if (!try_exact("COLL_ID", "Collection", id_key(EntityType::Collection)) &&
                !try_exact("DATA_COLL_ID", "Collection", id_key(EntityType::Collection)) &&
                !try_exact("USER_ID", "User", id_key(EntityType::User)) &&
                !try_exact("USER_NAME", "User", name_key(EntityType::User)) &&
                !try_exact("USER_GROUP_ID", "Group", id_key(EntityType::Group)) &&
                !try_exact("USER_GROUP_NAME", "Group", name_key(EntityType::Group)) &&
                !try_exact("RESC_ID", "Resource", id_key(EntityType::Resource)) &&
                !try_exact("RESC_NAME", "Resource", name_key(EntityType::Resource)) &&
                !try_exact("DATA_RESC_NAME", "Resource", name_key(EntityType::Resource)) &&
                !try_exact("D_RESC_NAME", "Resource", name_key(EntityType::Resource)) &&
                !try_exact("ZONE_ID", "Zone", id_key(EntityType::Zone)) &&
                !try_exact("ZONE_NAME", "Zone", name_key(EntityType::Zone)) &&
                !try_exact("TOKEN_ID", "Token", id_key(EntityType::Token)) &&
                !try_exact("TOKEN_NAME", "Token", name_key(EntityType::Token)) &&
                !try_exact("SPECIFIC_QUERY_ALIAS", "SpecificQuery",
                           name_key(EntityType::SpecificQuery))) {
                // Fall through to Priority 6
            }
        }
    }

    // Collect all remaining required target entities (after denormalization & AVU elision)
    collect_resolved_entities(mod, projs_list, iids, elided_where_nodes, analysis);
    if (has_where) {
        collect_resolved_entities(
            mod, dendron::NodeView(&mod, slots[1]), iids, elided_where_nodes, analysis);
    }
    if (has_group_by) {
        collect_resolved_entities(
            mod, dendron::NodeView(&mod, slots[2]), iids, elided_where_nodes, analysis);
    }
    if (has_order_by) {
        collect_resolved_entities(
            mod, dendron::NodeView(&mod, slots[3]), iids, elided_where_nodes, analysis);
    }

    // Determine final root_entity
    std::string root_entity;
    if (!analysis.explicit_from_entity.empty()) {
        root_entity = analysis.explicit_from_entity;
    } else if (seed_chosen && !seed.target_entity.empty()) {
        root_entity = seed.target_entity;
    } else {
        int best_prio = -1;
        for (const std::string& et : analysis.ordered_entities) {
            std::string anchor = et;
            if (anchor == "CollAccess" || anchor == "CollUser") {
                anchor = "Collection";
            } else if (anchor == "Replica") {
                anchor = "DataObject";
            } else if (anchor == "Access") {
                if (!analysis.access_owner_entity.empty()) {
                    anchor = analysis.access_owner_entity;
                } else if (analysis.entity_set.count("Resource") != 0) {
                    anchor = "Resource";
                } else if (analysis.entity_set.count("MSRVC") != 0) {
                    anchor = "MSRVC";
                } else if (analysis.entity_set.count("Collection") != 0 &&
                           analysis.entity_set.count("DataObject") == 0) {
                    anchor = "Collection";
                } else {
                    anchor = "DataObject";
                }
            }
            const int prio = entity_anchor_priority(anchor);
            if (prio > best_prio) {
                best_prio = prio;
                root_entity = std::move(anchor);
            }
        }
        if (root_entity.empty() && !analysis.avu_target_entity.empty()) {
            root_entity = analysis.avu_target_entity;
        }
        if (root_entity.empty()) {
            root_entity = "DataObject";
        }
    }

    // Priority 6: Type prefix fallback
    if (!seed_chosen) {
        seed.kind = SeedPlan::Kind::KvPrefix;
        seed.kv_prefix = "idx:type:" + root_entity + ":";
        seed.target_entity = root_entity;
    } else if (seed.target_entity.empty()) {
        seed.target_entity = root_entity;
    }

    // ------------------------------------------------------------------------
    // Pass 2: Multi-Hop Graph Routing (deduplicated, <= 16 steps)
    // ------------------------------------------------------------------------
    CompiledQuery compiled;
    compiled.root_entity = root_entity;
    compiled.root_alias = root_entity;
    compiled.seed = std::move(seed);
    compiled.is_distinct = get_bool_attr(select_node, "distinct", false);

    std::unordered_set<std::string> visited_aliases;
    visited_aliases.insert(compiled.root_alias);

    for (const std::string& target : analysis.ordered_entities) {
        if (visited_aliases.count(target) != 0) {
            continue;
        }
        const auto route = find_route(compiled.root_entity, target);
        if (route.empty()) {
            throw std::invalid_argument("No graph traversal route from '" + compiled.root_entity +
                                        "' to '" + target + "'");
        }
        std::string current_src = compiled.root_alias;
        for (const PathStep& step : route) {
            const std::string step_target(step.target_type);
            if (visited_aliases.count(step_target) != 0) {
                current_src = step_target;
                continue;
            }
            if (compiled.steps.size() >= kMaxTraversalSteps ||
                visited_aliases.size() >= kMaxInlineAliases) {
                throw std::invalid_argument(
                    "Query exceeds maximum graph traversal alias/step limit (16)");
            }
            compiled.steps.push_back(TraversalStepSpec{
                step.dir,
                std::string(step.edge_label),
                current_src,
                step_target,
            });
            visited_aliases.insert(step_target);
            current_src = step_target;
        }
    }

    // ------------------------------------------------------------------------
    // Projections, Aggregates, GROUP BY, ORDER BY, LIMIT / OFFSET
    // ------------------------------------------------------------------------
    auto is_coll_slash_data_concat = [&](dendron::NodeView fn_node) -> bool {
        if (compiled.root_entity != "DataObject" || fn_node.children().size() != 3) {
            return false;
        }
        const dendron::NodeView a0(&mod, fn_node.children()[0]);
        const dendron::NodeView a1(&mod, fn_node.children()[1]);
        const dendron::NodeView a2(&mod, fn_node.children()[2]);
        return a0.op() == iids.gq_col && ascii_to_upper(get_str_attr(a0, "name")) == "COLL_NAME" &&
               a1.op() == iids.lit_str && get_str_attr(a1, "value") == "/" &&
               a2.op() == iids.gq_col && ascii_to_upper(get_str_attr(a2, "name")) == "DATA_NAME";
    };

    for (const dendron::NodeId pid : projs_list.children()) {
        const dendron::NodeView pnode(&mod, pid);
        if (pnode.op() == iids.gq_col) {
            const std::string_view col_name = get_str_attr(pnode, "name");
            const ResolvedCol rc = analysis.resolve(col_name);
            const size_t raw_idx = compiled.projections.size();
            compiled.projections.push_back(ProjectionSpec{
                rc.alias, rc.field, morphekvg::Query::AggOp::None, false});
            compiled.output_columns.emplace_back(col_name);
            compiled.output_specs.push_back(OutputColumnSpec{
                std::string(col_name), false, raw_idx, {}});
            continue;
        }

        if (pnode.op() == iids.gq_fn) {
            const std::string fn_upper = ascii_to_upper(get_str_attr(pnode, "name"));
            const bool fn_distinct = get_bool_attr(pnode, "distinct", false);

            morphekvg::Query::AggOp agg = morphekvg::Query::AggOp::None;
            if (fn_upper == "COUNT") agg = morphekvg::Query::AggOp::Count;
            else if (fn_upper == "SUM") agg = morphekvg::Query::AggOp::Sum;
            else if (fn_upper == "AVG") agg = morphekvg::Query::AggOp::Avg;
            else if (fn_upper == "MIN") agg = morphekvg::Query::AggOp::Min;
            else if (fn_upper == "MAX") agg = morphekvg::Query::AggOp::Max;

            if (agg != morphekvg::Query::AggOp::None) {
                compiled.has_aggregates = true;
                const std::string_view col_name = extract_col_name_from_expr(mod, pnode, iids);
                std::string alias = compiled.root_alias;
                std::string field = "id";
                std::string label = fn_upper + "(";
                if (!col_name.empty()) {
                    const ResolvedCol rc = analysis.resolve(col_name);
                    alias = rc.alias;
                    field = rc.field;
                    label.append(col_name);
                } else {
                    label.push_back('*');
                }
                label.push_back(')');

                const size_t raw_idx = compiled.projections.size();
                compiled.projections.push_back(ProjectionSpec{
                    std::move(alias), std::move(field), agg, fn_distinct});
                compiled.output_columns.push_back(label);
                compiled.output_specs.push_back(OutputColumnSpec{
                    std::move(label), false, raw_idx, {}});
                continue;
            }

            if (fn_upper == "CONCAT") {
                if (is_coll_slash_data_concat(pnode)) {
                    const size_t raw_idx = compiled.projections.size();
                    compiled.projections.push_back(ProjectionSpec{
                        "DataObject", "fp", morphekvg::Query::AggOp::None, false});
                    const std::string label = "CONCAT(COLL_NAME, '/', DATA_NAME)";
                    compiled.output_columns.push_back(label);
                    compiled.output_specs.push_back(OutputColumnSpec{label, false, raw_idx, {}});
                } else {
                    OutputColumnSpec spec;
                    spec.name = "CONCAT";
                    spec.is_concat = true;
                    for (const dendron::NodeId aid : pnode.children()) {
                        const dendron::NodeView arg(&mod, aid);
                        if (arg.op() == iids.lit_str) {
                            spec.concat_parts.push_back(ConcatPart{
                                true, std::string(get_str_attr(arg, "value")), 0});
                        } else {
                            const std::string_view cname = extract_col_name_from_expr(mod, arg, iids);
                            if (cname.empty()) {
                                continue;
                            }
                            const ResolvedCol rc = analysis.resolve(cname);
                            const size_t raw_idx = compiled.projections.size();
                            compiled.projections.push_back(ProjectionSpec{
                                rc.alias, rc.field, morphekvg::Query::AggOp::None, false});
                            spec.concat_parts.push_back(ConcatPart{false, {}, raw_idx});
                        }
                    }
                    compiled.needs_post_concat = true;
                    compiled.output_columns.push_back(spec.name);
                    compiled.output_specs.push_back(std::move(spec));
                }
                continue;
            }

            // Generic scalar function fallback: project inner column
            const std::string_view col_name = extract_col_name_from_expr(mod, pnode, iids);
            if (col_name.empty()) {
                throw std::invalid_argument("Projection function '" + fn_upper +
                                            "' must reference a column");
            }
            const ResolvedCol rc = analysis.resolve(col_name);
            const size_t raw_idx = compiled.projections.size();
            compiled.projections.push_back(ProjectionSpec{
                rc.alias, rc.field, morphekvg::Query::AggOp::None, false});
            const std::string label = fn_upper + "(" + std::string(col_name) + ")";
            compiled.output_columns.push_back(label);
            compiled.output_specs.push_back(OutputColumnSpec{label, false, raw_idx, {}});
        }
    }

    if (has_group_by) {
        const dendron::NodeView gb_list(&mod, slots[2]);
        for (const dendron::NodeId gid : gb_list.children()) {
            const std::string_view col_name =
                extract_col_name_from_expr(mod, dendron::NodeView(&mod, gid), iids);
            if (col_name.empty()) {
                throw std::invalid_argument("GROUP BY expression must reference a column");
            }
            const ResolvedCol rc = analysis.resolve(col_name);
            compiled.groups.push_back(GroupSpec{rc.alias, rc.field});
        }
    }

    if (has_order_by) {
        const dendron::NodeView ob_list(&mod, slots[3]);
        for (const dendron::NodeId sid : ob_list.children()) {
            const dendron::NodeView se(&mod, sid);
            const bool asc = get_bool_attr(se, "ascending", true);
            const std::string_view col_name =
                extract_col_name_from_expr(mod, dendron::NodeView(&mod, se.children()[0]), iids);
            if (col_name.empty()) {
                throw std::invalid_argument("ORDER BY expression must reference a column");
            }
            const ResolvedCol rc = analysis.resolve(col_name);
            compiled.sorts.push_back(SortSpec{rc.alias, rc.field, asc});
        }
    }

    if (has_range) {
        const dendron::NodeView rg(&mod, slots[4]);
        const std::string_view lim_sv = get_str_attr(rg, "limit");
        const std::string_view ofs_sv = get_str_attr(rg, "offset");
        constexpr size_t kMaxI64AsSize = static_cast<size_t>(std::numeric_limits<int64_t>::max());
        if (!lim_sv.empty()) {
            auto lim = try_parse_size(lim_sv);
            if (!lim.has_value() || *lim > kMaxI64AsSize) {
                throw std::invalid_argument("Invalid LIMIT value: " + std::string(lim_sv));
            }
            compiled.limit = *lim;
        }
        if (!ofs_sv.empty()) {
            auto ofs = try_parse_size(ofs_sv);
            if (!ofs.has_value() || *ofs > kMaxI64AsSize) {
                throw std::invalid_argument("Invalid OFFSET value: " + std::string(ofs_sv));
            }
            compiled.offset = *ofs;
        }
    }

    // ------------------------------------------------------------------------
    // Pass 3: morphekvg.row@1 Predicate + Z3 Short-Circuit + lite3.lens@1 Lens
    // ------------------------------------------------------------------------
    if (force_unsat) {
        compiled.is_unsat = true;
    }

    if (has_where) {
        const dendron::NodeView where_nv(&mod, slots[1]);

#ifdef MORPHEKVG_PLUGIN_ENABLE_Z3
        if (!compiled.is_unsat) {
            static const std::unordered_set<dendron::NodeId> kNoSkip;
            RowPredicateLowerer full_lowerer(mod, analysis, kNoSkip);
            if (auto full_pred = full_lowerer.lower(where_nv)) {
                compiled.is_unsat = check_row_predicate_unsat_z3(*full_pred);
            }
        }
#endif

        RowPredicateLowerer lowerer(mod, analysis, elided_where_nodes);
        if (auto pred_mod = lowerer.lower(where_nv)) {
            const auto row_schema = morphekvg::morphekvg_row_schema();
            auto enc = dendron::encode_lite3(*pred_mod, *row_schema, compiled.predicate_l3);
            if (!enc.ok()) {
                throw std::runtime_error("Failed to encode morphekvg.row@1 predicate: " +
                                         format_diag_error(enc.diagnostics(), "encode failed"));
            }
            compiled.has_predicate = true;
        }
    }

    // ACL filter requirement & request context
    if (opts != nullptr && !opts->admin_mode && !opts->user_name.empty()) {
        if (visited_aliases.count("DataObject") != 0 ||
            visited_aliases.count("Collection") != 0) {
            compiled.requires_acl_filter = true;
            compiled.ctx_l3.init_object();
            compiled.ctx_l3.set_str(0, "_access_user"_hk, opts->user_name);
            if (!opts->user_zone.empty()) {
                compiled.ctx_l3.set_str(0, "_access_zone"_hk, opts->user_zone);
            }
        }
    }

    // Build lite3.lens@1 projection lens for flat non-aggregate queries
    compiled.has_lens = build_projection_lens(compiled, compiled.lens_l3);

    // Assemble complete DendronQueryExecutor envelope
    serialize_envelope_common(compiled, nullptr, compiled.envelope);

    return compiled;
}

CompiledDmlPlan DendronQueryCompiler::compile_dml(const dendron::AstModule& mod) const {
    const auto val_res = gq2::validate_irods_ast(mod);
    if (!val_res.ok()) {
        throw std::invalid_argument("Invalid iRODS DML Dendron AST: " +
                                    format_diag_error(val_res.diagnostics(), "validation failed"));
    }
    const auto kind = gq2::classify_dendron_ast(mod);
    if (kind != gq2::dendron_statement_kind::insert &&
        kind != gq2::dendron_statement_kind::update &&
        kind != gq2::dendron_statement_kind::remove) {
        throw std::invalid_argument("Expected single irods.dml.{insert,update,remove} AST module");
    }

    return compile_single_dml_node(mod, dendron::NodeView(&mod, mod.roots[0]), irods_ops());
}

std::vector<CompiledDmlPlan> DendronQueryCompiler::compile_dml_batch(
    const dendron::AstModule& mod) const {
    const auto val_res = gq2::validate_irods_ast(mod);
    if (!val_res.ok()) {
        throw std::invalid_argument("Invalid iRODS DML batch Dendron AST: " +
                                    format_diag_error(val_res.diagnostics(), "validation failed"));
    }

    const IrodsOpIds& ids = irods_ops();
    const dendron::NodeView root(&mod, mod.roots[0]);
    const auto kind = gq2::classify_dendron_ast(mod);

    if (kind == gq2::dendron_statement_kind::insert ||
        kind == gq2::dendron_statement_kind::update ||
        kind == gq2::dendron_statement_kind::remove) {
        return {compile_single_dml_node(mod, root, ids)};
    }

    if (kind != gq2::dendron_statement_kind::dml_batch) {
        throw std::invalid_argument("Expected irods.dml.batch AST module");
    }

    std::vector<CompiledDmlPlan> plans;
    plans.reserve(root.children().size());
    for (const dendron::NodeId cid : root.children()) {
        plans.push_back(compile_single_dml_node(mod, dendron::NodeView(&mod, cid), ids));
    }
    return plans;
}

} // namespace irods::morphekvg_catalog::compiler
