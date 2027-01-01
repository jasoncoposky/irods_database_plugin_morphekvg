#pragma once

#include "irods/morphekvg/binary_key.hpp"
#include "irods/morphekvg/schema_tables.hpp"

#include "irods/genquery2_dendron_dialect.hpp"
#include "irods/private/genquery2_sql.hpp"

#include "dendron/ast.hpp"
#include "morphekvg/property_index.hpp"
#include "morphekvg/query.hpp"

#include <morphe/morphe.hpp>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace irods::morphekvg_catalog::compiler {

/// Seed frontier strategy selected by Pass 1 of `DendronQueryCompiler`.
struct SeedPlan {
    enum class Kind : uint8_t {
        ExplicitNodes = 0,
        ExactKey,
        ExactComposite,
        SubtreePrefix,
        PropertyIndexScan,
        KvPrefix,
    };

    Kind kind = Kind::KvPrefix;
    std::vector<uint64_t> node_ids;      // Kind::ExplicitNodes
    std::string raw_key;                 // Kind::ExactKey, Kind::ExactComposite
    std::string kv_prefix;               // Kind::KvPrefix, Kind::SubtreePrefix
    std::string exact_root_key;          // Optional for Kind::SubtreePrefix (`COLL_NAME = P OR LIKE 'P/%'`)
    std::string prop_scope;              // Kind::PropertyIndexScan (e.g., "avu:DataObject")
    morphekvg::PropertyQuery prop_query; // Kind::PropertyIndexScan
    std::string target_entity;           // Entity type seeded by this plan
    size_t scan_limit = 100000;
};

struct TraversalStepSpec {
    PathStep::Direction dir = PathStep::Direction::Out;
    std::string label;
    std::string from_alias;
    std::string as_alias;
};

struct ProjectionSpec {
    std::string alias;
    std::string prop;
    morphekvg::Query::AggOp agg = morphekvg::Query::AggOp::None;
    bool distinct = false;
};

struct SortSpec {
    std::string alias;
    std::string prop;
    bool asc = true;
};

struct GroupSpec {
    std::string alias;
    std::string prop;
};

struct ConcatPart {
    bool is_literal = false;
    std::string literal;
    size_t raw_col_idx = 0;
};

struct OutputColumnSpec {
    std::string name;
    bool is_concat = false;
    size_t raw_col_idx = 0;
    std::vector<ConcatPart> concat_parts;
};

/// Complete compiled SELECT plan emitted by the 3-pass Dendron query compiler.
struct CompiledQuery {
    std::string root_entity;
    std::string root_alias;
    SeedPlan seed;

    bool is_unsat = false;
    bool requires_acl_filter = false;
    bool has_aggregates = false;
    bool is_distinct = false;
    bool has_predicate = false;
    bool has_lens = false;
    bool needs_post_concat = false;

    std::optional<size_t> limit;
    std::optional<size_t> offset;

    std::vector<std::string> output_columns;
    std::vector<OutputColumnSpec> output_specs;
    std::vector<TraversalStepSpec> steps;
    std::vector<ProjectionSpec> projections;
    std::vector<SortSpec> sorts;
    std::vector<GroupSpec> groups;

    morphe::Buffer predicate_l3;
    morphe::Buffer lens_l3;
    morphe::Buffer ctx_l3;
    morphe::Buffer envelope;

    /// Rebuild a complete `DendronQueryExecutor` envelope using an explicit resolved `nodes` seed
    /// (used by `CatalogStore` after resolving `ExactKey` or `ExactComposite` via a 1-key KV lookup).
    void build_envelope_for_resolved_nodes(const std::vector<uint64_t>& node_ids,
                                           morphe::Buffer& out) const;
};

enum class DmlAction : uint8_t {
    Insert = 0,
    Update,
    Remove,
};

struct DmlCondition {
    std::string property;
    std::string op;                  // "=", "!=", "<", "<=", ">", ">=", "in", "not in", "like", "not like", "is_null", "is_not_null", "between", "not between"
    std::string value;               // primary value (or `low` for "between" / "not between")
    std::string high_value;          // `high` for "between" / "not between"
    std::vector<std::string> values; // populated for "in" / "not in"
    bool is_null = false;
    bool negated = false;
};

struct CompiledDmlPlan {
    DmlAction action = DmlAction::Insert;
    std::string entity_type;
    std::vector<std::pair<std::string, std::string>> properties;
    std::vector<std::string> null_properties;
    std::vector<DmlCondition> conditions;
};

/// 3-pass compiler walking `irods.genquery@1` and `irods.dml@1` `dendron::AstModule`
/// directly via `dendron::NodeView` (zero `std::variant` AST visitors).
class DendronQueryCompiler {
public:
    /// Compile an `irods.genquery.select` `dendron::AstModule` through all 3 passes:
    ///   Pass 1: Index & `PropertyIndex` Seeding + `DataObject` denormalized `COLL_NAME` elision
    ///   Pass 2: Multi-Hop Graph Routing via `ROUTING_TABLE` (<= 16 steps)
    ///   Pass 3: `morphekvg.row@1` predicate + `lite3.lens@1` `CompiledLens` + optional Z3 UNSAT check
    [[nodiscard]] CompiledQuery compile_select(
        const dendron::AstModule& mod,
        const irods::experimental::genquery2::options* opts = nullptr,
        const std::vector<uint64_t>& explicit_starts = {}) const;

    /// Compile a single `irods.dml.{insert,update,remove}` `dendron::AstModule`.
    [[nodiscard]] CompiledDmlPlan compile_dml(const dendron::AstModule& mod) const;

    /// Compile an `irods.dml.batch` (or single DML statement) `dendron::AstModule`.
    [[nodiscard]] std::vector<CompiledDmlPlan> compile_dml_batch(
        const dendron::AstModule& mod) const;
};

} // namespace irods::morphekvg_catalog::compiler
