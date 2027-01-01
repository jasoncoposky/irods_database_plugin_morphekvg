#include "irods/morphekvg/catalog_models.hpp"
#include "irods/morphekvg/dendron_query_compiler.hpp"
#include "irods/morphekvg/schema_tables.hpp"

#include "irods/atomic_apply_database_operations.hpp"
#include "irods/genquery2_builder.hpp"
#include "irods/genquery2_dendron_dialect.hpp"
#include "irods/rodsGenQuery.h"

#include "dendron/codec_lite3.hpp"
#include "dendron/lens_lite3.hpp"
#include "morphekvg/dendron_query.hpp"
#include "morphekvg/engine.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <string>
#include <unistd.h>
#include <vector>

namespace {

using namespace irods::morphekvg_catalog;
using namespace irods::morphekvg_catalog::compiler;
using namespace morphe::literals;
namespace gq2 = irods::experimental::genquery2;
namespace b = irods::experimental::genquery2::builder;
namespace dml = irods::experimental::dml;

struct TempEngineDir {
    std::string path;

    explicit TempEngineDir(std::string_view tag) {
        static std::atomic<uint64_t> seq{0};
        path = "/tmp/morphekvg_compiler_test_" + std::string(tag) + "_" +
               std::to_string(static_cast<long long>(::getpid())) + "_" +
               std::to_string(seq.fetch_add(1, std::memory_order_relaxed));
        std::filesystem::remove_all(path);
    }

    ~TempEngineDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

std::vector<std::vector<std::string>> read_flat_rows(morphe::BufferView bv) {
    std::vector<std::vector<std::string>> out;
    auto rows_ofs = bv.try_get_arr(0, "rows"_hk);
    EXPECT_TRUE(rows_ofs.has_value());
    if (!rows_ofs) return out;
    const uint32_t nrows = bv.arr_size(*rows_ofs);
    out.reserve(nrows);
    for (uint32_t i = 0; i < nrows; ++i) {
        auto row_ofs = bv.arr_try_get_arr(*rows_ofs, i);
        EXPECT_TRUE(row_ofs.has_value());
        if (!row_ofs) continue;
        const uint32_t ncols = bv.arr_size(*row_ofs);
        std::vector<std::string> row;
        row.reserve(ncols);
        for (uint32_t c = 0; c < ncols; ++c) {
            auto s = bv.arr_try_get_str(*row_ofs, c);
            EXPECT_TRUE(s.has_value());
            row.emplace_back(s ? std::string(*s) : std::string{});
        }
        out.push_back(std::move(row));
    }
    return out;
}

void verify_predicate_and_lens_decode(const CompiledQuery& cq) {
    if (cq.has_predicate) {
        ASSERT_GT(cq.predicate_l3.size(), 0u);
        const auto row_schema = morphekvg::morphekvg_row_schema();
        dendron::DecodeOptions opts{};
        opts.verify_fingerprint = true;
        opts.validate_on_decode = true;
        auto dec = dendron::decode_lite3(cq.predicate_l3, *row_schema, opts);
        ASSERT_TRUE(dec.ok()) << (dec.diagnostics().empty() ? "decode failed"
                                                            : dec.diagnostics().front().message);
    }
    if (cq.has_lens) {
        ASSERT_GT(cq.lens_l3.size(), 0u);
        const auto lens_schema = dendron::default_lens_schema();
        dendron::DecodeOptions opts{};
        opts.verify_fingerprint = true;
        opts.validate_on_decode = true;
        auto dec = dendron::decode_lite3(cq.lens_l3, *lens_schema, opts);
        ASSERT_TRUE(dec.ok()) << (dec.diagnostics().empty() ? "lens decode failed"
                                                            : dec.diagnostics().front().message);
        auto compiled = dendron::CompiledLens::compile(dec.value(), lens_schema);
        ASSERT_TRUE(compiled.ok()) << (compiled.diagnostics().empty()
                                           ? "lens compile failed"
                                           : compiled.diagnostics().front().message);
    }
}

TEST(SchemaTables, CompletenessAndLookups) {
    EXPECT_GE(column_name_map().size(), 250u);
    EXPECT_GE(column_id_map().size(), 100u);

    // Case-insensitive ASCII column resolution
    const GraphMap* sz_upper = resolve_column("DATA_SIZE");
    const GraphMap* sz_lower = resolve_column("data_size");
    const GraphMap* sz_mixed = resolve_column("Data_Size");
    ASSERT_NE(sz_upper, nullptr);
    ASSERT_NE(sz_lower, nullptr);
    ASSERT_NE(sz_mixed, nullptr);
    EXPECT_EQ(sz_upper->entity_type, "Replica");
    EXPECT_EQ(sz_upper->field_key, "sz");
    EXPECT_TRUE(sz_upper->is_numeric);
    EXPECT_EQ(sz_upper, sz_lower);
    EXPECT_EQ(sz_upper, sz_mixed);

    // GenQuery1 integer ID resolution
    const GraphMap* col_id_sz = resolve_column_id(COL_DATA_SIZE);
    ASSERT_NE(col_id_sz, nullptr);
    EXPECT_EQ(col_id_sz->entity_type, "Replica");
    EXPECT_EQ(col_id_sz->field_key, "sz");
    EXPECT_TRUE(col_id_sz->is_numeric);

    // DML entity resolution
    EXPECT_EQ(resolve_dml_entity("R_DATA_MAIN"), "DataObject");
    EXPECT_EQ(resolve_dml_entity("r_coll_main"), "Collection");
    EXPECT_EQ(resolve_dml_entity("R_USER_MAIN"), "User");
    EXPECT_EQ(resolve_dml_entity("R_RESC_MAIN"), "Resource");
    EXPECT_EQ(resolve_dml_entity("R_META_MAIN"), "Metadata");
    EXPECT_EQ(resolve_dml_entity("R_OBJT_METAMAP"), "Metadata");
    EXPECT_EQ(resolve_dml_entity("R_OBJT_ACCESS"), "Access");
    EXPECT_EQ(resolve_dml_entity("R_ZONE_MAIN"), "Zone");
    EXPECT_EQ(resolve_dml_entity("R_RULE_EXEC"), "Rule");
    EXPECT_EQ(resolve_dml_entity("R_TICKET_MAIN"), "Ticket");
    EXPECT_EQ(resolve_dml_entity("R_TOKN_MAIN"), "Token");
    EXPECT_EQ(resolve_dml_entity("R_QUOTA_MAIN"), "Quota");
    EXPECT_EQ(resolve_dml_entity("R_GRID_CONFIGURATION"), "GridConfig");
    EXPECT_EQ(resolve_dml_entity("R_SPECIFIC_QUERY"), "SpecificQuery");
    EXPECT_EQ(resolve_dml_entity("R_USER_GROUP"), "Group");
    EXPECT_EQ(resolve_dml_entity("R_DATA_REPLICA"), "Replica");
    EXPECT_TRUE(resolve_dml_entity("NON_EXISTENT_TABLE").empty());

    // AVU target entity mapping
    EXPECT_EQ(avu_target_entity_for_column("META_DATA_ATTR_NAME"), "DataObject");
    EXPECT_EQ(avu_target_entity_for_column("meta_coll_attr_value"), "Collection");
    EXPECT_EQ(avu_target_entity_for_column("META_USER_ATTR_UNITS"), "User");
    EXPECT_EQ(avu_target_entity_for_column("META_RESC_ATTR_ID"), "Resource");
    EXPECT_TRUE(avu_target_entity_for_column("DATA_NAME").empty());

    // Multi-hop routes
    const auto data_to_resc = find_route("DataObject", "Resource");
    ASSERT_EQ(data_to_resc.size(), 2u);
    EXPECT_EQ(data_to_resc[0].edge_label, "HAS_REPLICA");
    EXPECT_EQ(data_to_resc[0].target_type, "Replica");
    EXPECT_EQ(data_to_resc[1].edge_label, "STORED_ON");
    EXPECT_EQ(data_to_resc[1].target_type, "Resource");

    const auto coll_to_user = find_route("Collection", "CollUser");
    ASSERT_EQ(coll_to_user.size(), 2u);
    EXPECT_EQ(coll_to_user[0].edge_label, "HAS_ACCESS");
    EXPECT_EQ(coll_to_user[1].edge_label, "GRANTED_TO");

    // DML column mapping
    EXPECT_EQ(map_dml_column("DataObject", "COLL_NAME"), "pn");
    EXPECT_EQ(map_dml_column("DataObject", "DATA_COLL_ID"), "cid");
    EXPECT_EQ(map_dml_column("DataObject", "DATA_NAME"), "n");
    EXPECT_EQ(map_dml_column("Collection", "COLL_NAME"), "n");
}

TEST(DendronQueryCompiler, ExactCompositeSeedAndExplicitStarts) {
    DendronQueryCompiler compiler;

    const auto ast = b::select({"DATA_ID", "DATA_NAME"})
                         .where(b::col("COLL_NAME") == "/tempZone/home/rods" &&
                                b::col("DATA_NAME") == "a.txt")
                         .build_dendron();

    const CompiledQuery cq = compiler.compile_select(ast);
    EXPECT_FALSE(cq.is_unsat);
    EXPECT_EQ(cq.root_entity, "DataObject");
    EXPECT_EQ(cq.seed.kind, SeedPlan::Kind::ExactComposite);
    EXPECT_EQ(cq.seed.raw_key, "idx:DataObject:path:/tempZone/home/rods/a.txt");
    EXPECT_TRUE(cq.steps.empty()); // COLL_NAME denormalized -> 0 hops
    EXPECT_TRUE(cq.has_predicate);
    EXPECT_TRUE(cq.has_lens);
    verify_predicate_and_lens_decode(cq);

    // Explicit starts take priority over ExactComposite
    const CompiledQuery cq_explicit = compiler.compile_select(ast, nullptr, {1001ULL, 1002ULL});
    EXPECT_EQ(cq_explicit.seed.kind, SeedPlan::Kind::ExplicitNodes);
    ASSERT_EQ(cq_explicit.seed.node_ids.size(), 2u);
    EXPECT_EQ(cq_explicit.seed.node_ids[0], 1001ULL);
    verify_predicate_and_lens_decode(cq_explicit);
}

TEST(DendronQueryCompiler, PropertyIndexAvuSeedingAllOpsAndTargets) {
    DendronQueryCompiler compiler;

    // 1. DataObject StrEq + hop elision (Metadata not projected)
    {
        const auto ast = b::select({"DATA_NAME"})
                             .where(b::col("META_DATA_ATTR_NAME") == "author" &&
                                    b::col("META_DATA_ATTR_VALUE") == "alice")
                             .build_dendron();
        const CompiledQuery cq = compiler.compile_select(ast);
        EXPECT_EQ(cq.root_entity, "DataObject");
        EXPECT_EQ(cq.seed.kind, SeedPlan::Kind::PropertyIndexScan);
        EXPECT_EQ(cq.seed.prop_scope, "avu:DataObject");
        EXPECT_EQ(cq.seed.prop_query.attr, "author");
        EXPECT_EQ(cq.seed.prop_query.op, morphekvg::PropertyOp::Eq);
        EXPECT_EQ(cq.seed.prop_query.val, "alice");
        EXPECT_TRUE(cq.steps.empty()); // Fully satisfied by PropertyIndex -> 0 hops!
        verify_predicate_and_lens_decode(cq);
    }

    // 2. Collection StrPrefix (LIKE 'bio%') + Metadata projected -> HAS_METADATA hop kept
    {
        const auto ast = b::select({"COLL_NAME", "META_COLL_ATTR_VALUE"})
                             .where(b::col("META_COLL_ATTR_NAME") == "tag" &&
                                    b::col("META_COLL_ATTR_VALUE").like("bio%"))
                             .build_dendron();
        const CompiledQuery cq = compiler.compile_select(ast);
        EXPECT_EQ(cq.root_entity, "Collection");
        EXPECT_EQ(cq.seed.kind, SeedPlan::Kind::PropertyIndexScan);
        EXPECT_EQ(cq.seed.prop_scope, "avu:Collection");
        EXPECT_EQ(cq.seed.prop_query.attr, "tag");
        EXPECT_EQ(cq.seed.prop_query.op, morphekvg::PropertyOp::Prefix);
        EXPECT_EQ(cq.seed.prop_query.val, "bio");
        ASSERT_EQ(cq.steps.size(), 1u);
        EXPECT_EQ(cq.steps[0].label, "HAS_METADATA");
        EXPECT_EQ(cq.steps[0].as_alias, "Metadata");
        verify_predicate_and_lens_decode(cq);
    }

    // 3. Numeric single-sided Gt (`>`) on DataObject
    {
        const auto ast = b::select({"DATA_NAME"})
                             .where(b::col("META_DATA_ATTR_NAME") == "temp" &&
                                    b::col("META_DATA_ATTR_VALUE") > "36.5")
                             .build_dendron();
        const CompiledQuery cq = compiler.compile_select(ast);
        EXPECT_EQ(cq.seed.kind, SeedPlan::Kind::PropertyIndexScan);
        EXPECT_EQ(cq.seed.prop_query.op, morphekvg::PropertyOp::Gt);
        EXPECT_DOUBLE_EQ(cq.seed.prop_query.num_min, 36.5);
        EXPECT_FALSE(cq.seed.prop_query.min_inclusive);
        verify_predicate_and_lens_decode(cq);
    }

    // 4. Numeric single-sided Lte (`<=`) on User
    {
        const auto ast = b::select({"USER_NAME"})
                             .where(b::col("META_USER_ATTR_NAME") == "quota_tier" &&
                                    b::col("META_USER_ATTR_VALUE") <= "10")
                             .build_dendron();
        const CompiledQuery cq = compiler.compile_select(ast);
        EXPECT_EQ(cq.root_entity, "User");
        EXPECT_EQ(cq.seed.kind, SeedPlan::Kind::PropertyIndexScan);
        EXPECT_EQ(cq.seed.prop_scope, "avu:User");
        EXPECT_EQ(cq.seed.prop_query.op, morphekvg::PropertyOp::Lte);
        EXPECT_DOUBLE_EQ(cq.seed.prop_query.num_max, 10.0);
        EXPECT_TRUE(cq.seed.prop_query.max_inclusive);
        verify_predicate_and_lens_decode(cq);
    }

    // 5. Combined `>= AND <` -> Between with exact inclusivity flags
    {
        const auto ast = b::select({"RESC_NAME"})
                             .where(b::col("META_RESC_ATTR_NAME") == "latency_ms" &&
                                    b::col("META_RESC_ATTR_VALUE") >= "5.0" &&
                                    b::col("META_RESC_ATTR_VALUE") < "25.5")
                             .build_dendron();
        const CompiledQuery cq = compiler.compile_select(ast);
        EXPECT_EQ(cq.root_entity, "Resource");
        EXPECT_EQ(cq.seed.kind, SeedPlan::Kind::PropertyIndexScan);
        EXPECT_EQ(cq.seed.prop_scope, "avu:Resource");
        EXPECT_EQ(cq.seed.prop_query.op, morphekvg::PropertyOp::Between);
        EXPECT_DOUBLE_EQ(cq.seed.prop_query.num_min, 5.0);
        EXPECT_DOUBLE_EQ(cq.seed.prop_query.num_max, 25.5);
        EXPECT_TRUE(cq.seed.prop_query.min_inclusive);
        EXPECT_FALSE(cq.seed.prop_query.max_inclusive);
        verify_predicate_and_lens_decode(cq);
    }

    // 6. BETWEEN on AVU value
    {
        const auto ast = b::select({"DATA_NAME"})
                             .where(b::col("META_DATA_ATTR_NAME") == "score" &&
                                    b::col("META_DATA_ATTR_VALUE").between("10", "100"))
                             .build_dendron();
        const CompiledQuery cq = compiler.compile_select(ast);
        EXPECT_EQ(cq.seed.kind, SeedPlan::Kind::PropertyIndexScan);
        EXPECT_EQ(cq.seed.prop_query.op, morphekvg::PropertyOp::Between);
        EXPECT_DOUBLE_EQ(cq.seed.prop_query.num_min, 10.0);
        EXPECT_DOUBLE_EQ(cq.seed.prop_query.num_max, 100.0);
        EXPECT_TRUE(cq.seed.prop_query.min_inclusive);
        EXPECT_TRUE(cq.seed.prop_query.max_inclusive);
        verify_predicate_and_lens_decode(cq);
    }

    // 7. UnitEq on AVU units
    {
        const auto ast = b::select({"DATA_NAME"})
                             .where(b::col("META_DATA_ATTR_NAME") == "weight" &&
                                    b::col("META_DATA_ATTR_UNITS") == "kg")
                             .build_dendron();
        const CompiledQuery cq = compiler.compile_select(ast);
        EXPECT_EQ(cq.seed.kind, SeedPlan::Kind::PropertyIndexScan);
        EXPECT_EQ(cq.seed.prop_query.op, morphekvg::PropertyOp::UnitEq);
        EXPECT_EQ(cq.seed.prop_query.val, "kg");
        verify_predicate_and_lens_decode(cq);
    }
}

TEST(DendronQueryCompiler, RecursiveSubtreeSeedingIlsR) {
    DendronQueryCompiler compiler;

    // DataObject root: COLL_NAME = '/z/home' OR COLL_NAME LIKE '/z/home/%'
    {
        const auto ast = b::select({"COLL_NAME", "DATA_NAME"})
                             .where(b::group(b::col("COLL_NAME") == "/z/home" ||
                                             b::col("COLL_NAME").like("/z/home/%")))
                             .build_dendron();
        const CompiledQuery cq = compiler.compile_select(ast);
        EXPECT_EQ(cq.root_entity, "DataObject");
        EXPECT_EQ(cq.seed.kind, SeedPlan::Kind::SubtreePrefix);
        EXPECT_EQ(cq.seed.kv_prefix, "idx:DataObject:pn:/z/home/");
        EXPECT_TRUE(cq.seed.exact_root_key.empty());
        EXPECT_TRUE(cq.steps.empty()); // Denormalized COLL_NAME -> 0 hops
        verify_predicate_and_lens_decode(cq);
    }

    // Collection root: COLL_NAME = '/z/home' OR COLL_NAME LIKE '/z/home/%'
    {
        const auto ast = b::select({"COLL_ID", "COLL_NAME"})
                             .where(b::col("COLL_NAME") == "/z/home" ||
                                    b::col("COLL_NAME").like("/z/home/%"))
                             .build_dendron();
        const CompiledQuery cq = compiler.compile_select(ast);
        EXPECT_EQ(cq.root_entity, "Collection");
        EXPECT_EQ(cq.seed.kind, SeedPlan::Kind::SubtreePrefix);
        EXPECT_EQ(cq.seed.kv_prefix, "idx:Collection:path:/z/home");
        EXPECT_EQ(cq.seed.exact_root_key, "idx:Collection:path:/z/home");
        verify_predicate_and_lens_decode(cq);
    }

    // Collection root: strict descendants only (COLL_NAME LIKE '/z/home/%') -> no exact_root_key
    {
        const auto ast = b::select({"COLL_NAME"})
                             .where(b::col("COLL_NAME").like("/z/home/%"))
                             .build_dendron();
        const CompiledQuery cq = compiler.compile_select(ast);
        EXPECT_EQ(cq.root_entity, "Collection");
        EXPECT_EQ(cq.seed.kind, SeedPlan::Kind::SubtreePrefix);
        EXPECT_EQ(cq.seed.kv_prefix, "idx:Collection:path:/z/home/");
        EXPECT_TRUE(cq.seed.exact_root_key.empty());
        verify_predicate_and_lens_decode(cq);
    }
}

TEST(DendronQueryCompiler, DenormalizationElisionVsFullCollectionHop) {
    DendronQueryCompiler compiler;

    // Only COLL_NAME & COLL_ID referenced alongside DataObject -> 0 hops
    {
        const auto ast = b::select({"DATA_NAME", "COLL_NAME", "COLL_ID"})
                             .where(b::col("COLL_NAME") == "/tempZone/home")
                             .build_dendron();
        const CompiledQuery cq = compiler.compile_select(ast);
        EXPECT_EQ(cq.root_entity, "DataObject");
        EXPECT_TRUE(cq.steps.empty());
        ASSERT_EQ(cq.projections.size(), 3u);
        EXPECT_EQ(cq.projections[1].alias, "DataObject");
        EXPECT_EQ(cq.projections[1].prop, "pn");
        EXPECT_EQ(cq.projections[2].alias, "DataObject");
        EXPECT_EQ(cq.projections[2].prop, "cid");
    }

    // COLL_OWNER_NAME requires Collection node -> IN_COLLECTION hop emitted
    {
        const auto ast = b::select({"DATA_NAME", "COLL_NAME", "COLL_OWNER_NAME"})
                             .where(b::col("DATA_ID") == "42")
                             .build_dendron();
        const CompiledQuery cq = compiler.compile_select(ast);
        EXPECT_EQ(cq.root_entity, "DataObject");
        ASSERT_EQ(cq.steps.size(), 1u);
        EXPECT_EQ(cq.steps[0].dir, PathStep::Direction::Out);
        EXPECT_EQ(cq.steps[0].label, "IN_COLLECTION");
        EXPECT_EQ(cq.steps[0].from_alias, "DataObject");
        EXPECT_EQ(cq.steps[0].as_alias, "Collection");
        EXPECT_EQ(cq.projections[2].alias, "Collection");
        EXPECT_EQ(cq.projections[2].prop, "own");
        verify_predicate_and_lens_decode(cq);
    }
}

TEST(DendronQueryCompiler, MultiHopRouting) {
    DendronQueryCompiler compiler;

    // DataObject -> Replica -> Resource + DataObject -> Metadata
    {
        const auto ast = b::select({"DATA_NAME", "DATA_SIZE", "RESC_NAME", "META_DATA_ATTR_NAME"})
                             .where(b::col("DATA_ID") == "100")
                             .build_dendron();
        const CompiledQuery cq = compiler.compile_select(ast);
        EXPECT_EQ(cq.root_entity, "DataObject");
        ASSERT_EQ(cq.steps.size(), 3u);
        EXPECT_EQ(cq.steps[0].label, "HAS_REPLICA");
        EXPECT_EQ(cq.steps[0].as_alias, "Replica");
        EXPECT_EQ(cq.steps[1].label, "STORED_ON");
        EXPECT_EQ(cq.steps[1].from_alias, "Replica");
        EXPECT_EQ(cq.steps[1].as_alias, "Resource");
        EXPECT_EQ(cq.steps[2].label, "HAS_METADATA");
        EXPECT_EQ(cq.steps[2].from_alias, "DataObject");
        EXPECT_EQ(cq.steps[2].as_alias, "Metadata");
        verify_predicate_and_lens_decode(cq);
    }

    // Collection -> CollAccess -> CollUser
    {
        const auto ast = b::select({"COLL_NAME", "COLL_ACCESS_NAME", "COLL_ACCESS_USER_NAME"})
                             .where(b::col("COLL_NAME") == "/tempZone/home")
                             .build_dendron();
        const CompiledQuery cq = compiler.compile_select(ast);
        EXPECT_EQ(cq.root_entity, "Collection");
        ASSERT_EQ(cq.steps.size(), 2u);
        EXPECT_EQ(cq.steps[0].label, "HAS_ACCESS");
        EXPECT_EQ(cq.steps[0].as_alias, "CollAccess");
        EXPECT_EQ(cq.steps[1].label, "GRANTED_TO");
        EXPECT_EQ(cq.steps[1].as_alias, "CollUser");
        verify_predicate_and_lens_decode(cq);
    }

    // User -> Group
    {
        const auto ast = b::select({"USER_NAME", "USER_GROUP_NAME"})
                             .where(b::col("USER_NAME") == "alice")
                             .build_dendron();
        const CompiledQuery cq = compiler.compile_select(ast);
        EXPECT_EQ(cq.root_entity, "User");
        EXPECT_EQ(cq.seed.kind, SeedPlan::Kind::ExactKey);
        EXPECT_EQ(cq.seed.raw_key, "idx:User:n:alice");
        ASSERT_EQ(cq.steps.size(), 1u);
        EXPECT_EQ(cq.steps[0].label, "MEMBER_OF");
        EXPECT_EQ(cq.steps[0].as_alias, "Group");
        verify_predicate_and_lens_decode(cq);
    }
}

TEST(DendronQueryCompiler, EndToEndExecutionInRealDendronQueryExecutor) {
    TempEngineDir dir("e2e_exec");
    morphekvg::Engine eng(dir.path, 1);
    morphekvg::DendronQueryExecutor exec;
    DendronQueryCompiler compiler;

    auto buf_to_str = [](const morphe::Buffer& buf) {
        return std::string(reinterpret_cast<const char*>(buf.data()), buf.size());
    };

    // Seed graph: Resource(300) <-STORED_ON- Replica(201,202,203) <-HAS_REPLICA- DataObject(101,102,103)
    const uint64_t r_id = 300;
    {
        resource r{};
        r.id = 300;
        r.name = "demoResc";
        r.type = "unixfilesystem";
        const auto buf = serialize_resource(r);
        eng.put_node(r_id, buf_to_str(buf));
    }

    auto put_obj = [&](uint64_t did, uint64_t rid, const char* coll, const char* name, int64_t sz,
                       double score) {
        data_object obj{};
        obj.id = did;
        obj.coll_id = 10;
        obj.name = name;
        obj.coll_name = coll;
        obj.full_path = std::string(coll) + "/" + name;
        obj.owner_name = "rods";
        obj.size = static_cast<uint64_t>(sz);
        const auto dbuf = serialize_data_object(obj);
        eng.put_node(did, buf_to_str(dbuf));
        eng.get_store()->put(index_key_type_entry(EntityType::DataObject, did),
                             std::to_string(did), morphekvg::INTERNAL_UID);
        eng.get_store()->put(index_key_data_parent_name(coll, name),
                             std::to_string(did), morphekvg::INTERNAL_UID);

        replica rep{};
        rep.data_id = did;
        rep.replica_number = 0;
        rep.resource_id = 300;
        rep.size = sz;
        rep.status = "1";
        const auto rbuf = serialize_replica(rep);
        eng.put_node(rid, buf_to_str(rbuf));
        eng.add_edge(did, "HAS_REPLICA", 1.0, rid);
        eng.add_edge(rid, "STORED_ON", 1.0, r_id);

        eng.property_index().put(avu_property_scope(EntityType::DataObject), "score",
                                 std::to_string(score), std::to_string(did));
    };

    put_obj(101, 201, "/tempZone/home/rods", "small.txt", 50, 10.0);
    put_obj(102, 202, "/tempZone/home/rods", "medium.txt", 250, 35.0);
    put_obj(103, 203, "/tempZone/home/rods/sub", "large.txt", 1000, 45.0);
    put_obj(104, 204, "/tempZone/other", "other.txt", 500, 80.0);

    // 1. Multi-hop DataObject -> Replica -> Resource with numeric predicate + CompiledLens + ORDER BY
    {
        const auto ast = b::select({"DATA_NAME", "DATA_SIZE", "RESC_NAME"})
                             .where(b::col("DATA_SIZE") >= "100" &&
                                    b::group(b::col("COLL_NAME") == "/tempZone/home/rods" ||
                                             b::col("COLL_NAME").like("/tempZone/home/rods/%")))
                             .order_by("DATA_SIZE", true)
                             .build_dendron();
        const CompiledQuery cq = compiler.compile_select(ast);
        EXPECT_EQ(cq.seed.kind, SeedPlan::Kind::SubtreePrefix);
        EXPECT_TRUE(cq.has_predicate);
        EXPECT_TRUE(cq.has_lens);

        morphe::Buffer out;
        std::string err;
        ASSERT_EQ(exec.execute(eng, cq.envelope.view(), out, morphekvg::INTERNAL_UID, &err),
                  morphekvg::RpcStatus::Ok)
            << err;
        const auto rows = read_flat_rows(out.view());
        const std::vector<std::vector<std::string>> expected = {
            {"medium.txt", "250", "demoResc"},
            {"large.txt", "1000", "demoResc"},
        };
        EXPECT_EQ(rows, expected);
    }

    // 2. PropertyIndex numeric BETWEEN query executed directly via compiled envelope
    {
        const auto ast = b::select({"DATA_NAME"})
                             .where(b::col("META_DATA_ATTR_NAME") == "score" &&
                                    b::col("META_DATA_ATTR_VALUE").between("20", "50"))
                             .order_by("DATA_NAME", true)
                             .build_dendron();
        const CompiledQuery cq = compiler.compile_select(ast);
        EXPECT_EQ(cq.seed.kind, SeedPlan::Kind::PropertyIndexScan);

        morphe::Buffer out;
        std::string err;
        ASSERT_EQ(exec.execute(eng, cq.envelope.view(), out, morphekvg::INTERNAL_UID, &err),
                  morphekvg::RpcStatus::Ok)
            << err;
        const auto rows = read_flat_rows(out.view());
        const std::vector<std::vector<std::string>> expected = {
            {"large.txt"},
            {"medium.txt"},
        };
        EXPECT_EQ(rows, expected);
    }

    // 3. Aggregates (COUNT, SUM, MIN, MAX) + GROUP BY + ORDER BY + LIMIT/OFFSET
    {
        const auto ast = b::select({"COLL_NAME"})
                             .project(b::count("DATA_ID"))
                             .project(b::sum("DATA_SIZE"))
                             .project(b::min("DATA_SIZE"))
                             .project(b::max("DATA_SIZE"))
                             .group_by({"COLL_NAME"})
                             .order_by("COLL_NAME", true)
                             .limit(2, 0)
                             .build_dendron();
        const CompiledQuery cq = compiler.compile_select(ast);
        EXPECT_TRUE(cq.has_aggregates);
        EXPECT_FALSE(cq.has_lens);
        ASSERT_EQ(cq.groups.size(), 1u);
        ASSERT_EQ(cq.limit, 2u);
        ASSERT_EQ(cq.offset, 0u);

        morphe::Buffer out;
        std::string err;
        ASSERT_EQ(exec.execute(eng, cq.envelope.view(), out, morphekvg::INTERNAL_UID, &err),
                  morphekvg::RpcStatus::Ok)
            << err;
        const auto rows = read_flat_rows(out.view());
        ASSERT_EQ(rows.size(), 2u);
        EXPECT_EQ(rows[0][0], "/tempZone/home/rods");
        EXPECT_EQ(rows[0][1], "2");   // count
        EXPECT_EQ(rows[0][2], "300"); // sum (50 + 250)
        EXPECT_EQ(rows[0][3], "50");  // min
        EXPECT_EQ(rows[0][4], "250"); // max
        EXPECT_EQ(rows[1][0], "/tempZone/home/rods/sub");
        EXPECT_EQ(rows[1][1], "1");
        EXPECT_EQ(rows[1][2], "1000");
    }

    // 4. build_envelope_for_resolved_nodes + CONCAT(COLL_NAME, '/', DATA_NAME) fast path
    {
        gq2::select sel;
        sel.projections.push_back(gq2::function{
            "concat",
            {gq2::column{"COLL_NAME"}, std::string{"/"}, gq2::column{"DATA_NAME"}},
        });
        sel.conditions = (b::col("COLL_NAME") == "/tempZone/home/rods" &&
                          b::col("DATA_NAME") == "medium.txt")
                             .to_conditions();
        auto ast_res = gq2::to_dendron_ast(sel);
        ASSERT_TRUE(ast_res.ok());

        const CompiledQuery cq = compiler.compile_select(ast_res.value());
        EXPECT_EQ(cq.seed.kind, SeedPlan::Kind::ExactComposite);
        EXPECT_FALSE(cq.needs_post_concat);
        ASSERT_EQ(cq.projections.size(), 1u);
        EXPECT_EQ(cq.projections[0].prop, "fp");

        morphe::Buffer resolved_env;
        cq.build_envelope_for_resolved_nodes({102ULL}, resolved_env);

        morphe::Buffer out;
        std::string err;
        ASSERT_EQ(exec.execute(eng, resolved_env.view(), out, morphekvg::INTERNAL_UID, &err),
                  morphekvg::RpcStatus::Ok)
            << err;
        const auto rows = read_flat_rows(out.view());
        ASSERT_EQ(rows.size(), 1u);
        ASSERT_EQ(rows[0].size(), 1u);
        EXPECT_EQ(rows[0][0], "/tempZone/home/rods/medium.txt");
    }

    // 5. DISTINCT + general CONCAT metadata
    {
        gq2::select sel;
        sel.distinct = true;
        sel.projections.push_back(gq2::function{
            "concat",
            {gq2::column{"USER_NAME"}, std::string{"#"}, gq2::column{"USER_ZONE"}},
        });
        auto ast_res = gq2::to_dendron_ast(sel);
        ASSERT_TRUE(ast_res.ok());

        const CompiledQuery cq = compiler.compile_select(ast_res.value());
        EXPECT_TRUE(cq.is_distinct);
        EXPECT_TRUE(cq.needs_post_concat);
        ASSERT_EQ(cq.output_specs.size(), 1u);
        EXPECT_TRUE(cq.output_specs[0].is_concat);
        ASSERT_EQ(cq.output_specs[0].concat_parts.size(), 3u);
        EXPECT_FALSE(cq.output_specs[0].concat_parts[0].is_literal);
        EXPECT_TRUE(cq.output_specs[0].concat_parts[1].is_literal);
        EXPECT_EQ(cq.output_specs[0].concat_parts[1].literal, "#");
        EXPECT_FALSE(cq.output_specs[0].concat_parts[2].is_literal);
    }

    // 6. IN, NOT, IS NOT NULL, and NOT LIKE executed end-to-end
    {
        const auto ast = b::select({"DATA_NAME"})
                             .where(b::col("DATA_NAME").in({"small.txt", "medium.txt", "large.txt"}) &&
                                    !b::col("DATA_NAME").like("small%") &&
                                    b::col("DATA_NAME").is_not_null())
                             .order_by("DATA_NAME", true)
                             .build_dendron();
        const CompiledQuery cq = compiler.compile_select(ast);
        EXPECT_FALSE(cq.is_unsat);
        verify_predicate_and_lens_decode(cq);

        morphe::Buffer out;
        std::string err;
        ASSERT_EQ(exec.execute(eng, cq.envelope.view(), out, morphekvg::INTERNAL_UID, &err),
                  morphekvg::RpcStatus::Ok)
            << err;
        const auto rows = read_flat_rows(out.view());
        const std::vector<std::vector<std::string>> expected = {
            {"large.txt"},
            {"medium.txt"},
        };
        EXPECT_EQ(rows, expected);
    }
}

TEST(DendronQueryCompiler, AclContextFlagForNonAdmin) {
    DendronQueryCompiler compiler;
    const auto ast = b::select({"DATA_NAME"}).build_dendron();

    gq2::options non_admin{};
    non_admin.user_name = "alice";
    non_admin.user_zone = "tempZone";
    non_admin.admin_mode = false;

    const CompiledQuery cq_user = compiler.compile_select(ast, &non_admin);
    EXPECT_TRUE(cq_user.requires_acl_filter);
    EXPECT_GT(cq_user.ctx_l3.size(), 0u);
    EXPECT_EQ(cq_user.ctx_l3.view().try_get_str(0, "_access_user"_hk), "alice");

    gq2::options admin{};
    admin.user_name = "rods";
    admin.admin_mode = true;
    const CompiledQuery cq_admin = compiler.compile_select(ast, &admin);
    EXPECT_FALSE(cq_admin.requires_acl_filter);
    EXPECT_EQ(cq_admin.ctx_l3.size(), 0u);
}

TEST(DendronQueryCompiler, DmlSingleAndBatchCompilation) {
    DendronQueryCompiler compiler;

    // INSERT
    {
        const auto ast = b::insert_into("R_DATA_MAIN")
                             .set("DATA_NAME", "hello.txt")
                             .set("COLL_NAME", "/tempZone/home/rods")
                             .set("DATA_SIZE", "128")
                             .build_dendron();
        const CompiledDmlPlan plan = compiler.compile_dml(ast);
        EXPECT_EQ(plan.action, DmlAction::Insert);
        EXPECT_EQ(plan.entity_type, "DataObject");
        ASSERT_EQ(plan.properties.size(), 3u);
        EXPECT_EQ(plan.properties[0], (std::pair<std::string, std::string>{"n", "hello.txt"}));
        EXPECT_EQ(plan.properties[1], (std::pair<std::string, std::string>{"pn", "/tempZone/home/rods"}));
        EXPECT_EQ(plan.properties[2], (std::pair<std::string, std::string>{"sz", "128"}));
    }

    // UPDATE
    {
        const auto ast = b::update("COLLECTION")
                             .set("COLL_COMMENTS", "updated")
                             .where(b::col("COLL_ID") == "42" && b::col("COLL_NAME") == "/z/a")
                             .build_dendron();
        const CompiledDmlPlan plan = compiler.compile_dml(ast);
        EXPECT_EQ(plan.action, DmlAction::Update);
        EXPECT_EQ(plan.entity_type, "Collection");
        ASSERT_EQ(plan.properties.size(), 1u);
        EXPECT_EQ(plan.properties[0], (std::pair<std::string, std::string>{"c", "updated"}));
        ASSERT_EQ(plan.conditions.size(), 2u);
        EXPECT_EQ(plan.conditions[0].property, "id");
        EXPECT_EQ(plan.conditions[0].op, "=");
        EXPECT_EQ(plan.conditions[0].value, "42");
        EXPECT_EQ(plan.conditions[1].property, "n");
        EXPECT_EQ(plan.conditions[1].value, "/z/a");
    }

    // REMOVE
    {
        const auto ast = b::remove_from("R_META_MAIN")
                             .where(b::col("META_DATA_ATTR_ID") == "99")
                             .build_dendron();
        const CompiledDmlPlan plan = compiler.compile_dml(ast);
        EXPECT_EQ(plan.action, DmlAction::Remove);
        EXPECT_EQ(plan.entity_type, "Metadata");
        ASSERT_EQ(plan.conditions.size(), 1u);
        EXPECT_EQ(plan.conditions[0].property, "id");
        EXPECT_EQ(plan.conditions[0].value, "99");
    }

    // DML BATCH via dml_batch_to_dendron_ast (including IN condition)
    {
        std::vector<dml::operation_type> ops;
        ops.emplace_back(dml::insert_op{
            "R_USER_MAIN",
            {dml::column{"USER_NAME", "bob"}, dml::column{"USER_TYPE", "rodsuser"}},
        });
        ops.emplace_back(dml::update_op{
            "R_USER_MAIN",
            {dml::column{"USER_COMMENT", "active"}},
            {dml::condition{"USER_NAME", "in", {"bob", "alice"}}},
        });
        ops.emplace_back(dml::delete_op{
            "R_TOKN_MAIN",
            {dml::condition{"TOKEN_ID", "=", {"77"}}},
        });

        auto batch_res = gq2::dml_batch_to_dendron_ast(ops);
        ASSERT_TRUE(batch_res.ok());

        const auto plans = compiler.compile_dml_batch(batch_res.value());
        ASSERT_EQ(plans.size(), 3u);
        EXPECT_EQ(plans[0].action, DmlAction::Insert);
        EXPECT_EQ(plans[0].entity_type, "User");
        EXPECT_EQ(plans[1].action, DmlAction::Update);
        ASSERT_EQ(plans[1].conditions.size(), 1u);
        EXPECT_EQ(plans[1].conditions[0].op, "in");
        ASSERT_EQ(plans[1].conditions[0].values.size(), 2u);
        EXPECT_EQ(plans[1].conditions[0].values[0], "bob");
        EXPECT_EQ(plans[1].conditions[0].values[1], "alice");
        EXPECT_EQ(plans[2].action, DmlAction::Remove);
        EXPECT_EQ(plans[2].entity_type, "Token");
    }
}

TEST(DendronQueryCompiler, FailClosedOnMalformedAndInvalidInputs) {
    DendronQueryCompiler compiler;

    // 1. Empty / unvalidated AstModule
    dendron::AstModule empty_mod;
    EXPECT_THROW((void)compiler.compile_select(empty_mod), std::invalid_argument);
    EXPECT_THROW((void)compiler.compile_dml(empty_mod), std::invalid_argument);
    EXPECT_THROW((void)compiler.compile_dml_batch(empty_mod), std::invalid_argument);

    // 2. Wrong statement kind (DML passed to compile_select, SELECT passed to compile_dml)
    const auto sel_ast = b::select({"DATA_NAME"}).build_dendron();
    const auto ins_ast = b::insert_into("R_USER_MAIN").set("USER_NAME", "x").build_dendron();
    EXPECT_THROW((void)compiler.compile_select(ins_ast), std::invalid_argument);
    EXPECT_THROW((void)compiler.compile_dml(sel_ast), std::invalid_argument);

    // 3. Unknown column fails closed
    const auto bad_col_ast = b::select({"TOTALLY_BOGUS_COLUMN"}).build_dendron();
    EXPECT_THROW((void)compiler.compile_select(bad_col_ast), std::invalid_argument);

    // 4. Unknown DML target entity fails closed
    const auto bad_ent_ast = b::insert_into("R_NO_SUCH_TABLE").set("USER_NAME", "x").build_dendron();
    EXPECT_THROW((void)compiler.compile_dml(bad_ent_ast), std::invalid_argument);

    // 5. Logical OR in DML WHERE fails closed
    const auto or_dml_ast = b::remove_from("R_DATA_MAIN")
                                .where(b::col("DATA_ID") == "1" || b::col("DATA_ID") == "2")
                                .build_dendron();
    EXPECT_THROW((void)compiler.compile_dml(or_dml_ast), std::invalid_argument);
}

TEST(DendronQueryCompiler, EndToEndCollectionSubtreePrefixExactRootAndExclusion) {
    TempEngineDir dir("e2e_coll_subtree");
    morphekvg::Engine eng(dir.path, 1);
    morphekvg::DendronQueryExecutor exec;
    DendronQueryCompiler compiler;

    auto buf_to_str = [](const morphe::Buffer& buf) {
        return std::string(reinterpret_cast<const char*>(buf.data()), buf.size());
    };

    auto put_coll = [&](uint64_t cid, const char* name, const char* parent) {
        collection c{};
        c.id = cid;
        c.name = name;
        c.parent_name = parent;
        c.owner_name = "rods";
        const auto cbuf = serialize_collection(c);
        eng.put_node(cid, buf_to_str(cbuf));
        eng.get_store()->put(index_key_coll_path(name), std::to_string(cid),
                             morphekvg::INTERNAL_UID);
    };

    put_coll(501, "/z/home", "/z");
    put_coll(502, "/z/home/sub", "/z/home");
    put_coll(503, "/z/home2", "/z");
    put_coll(504, "/z/home2/nested", "/z/home2");

    const auto ast = b::select({"COLL_NAME"})
                         .where(b::col("COLL_NAME") == "/z/home" ||
                                b::col("COLL_NAME").like("/z/home/%"))
                         .order_by("COLL_NAME", true)
                         .build_dendron();
    const CompiledQuery cq = compiler.compile_select(ast);
    EXPECT_EQ(cq.root_entity, "Collection");
    EXPECT_EQ(cq.seed.kind, SeedPlan::Kind::SubtreePrefix);
    EXPECT_EQ(cq.seed.kv_prefix, "idx:Collection:path:/z/home");
    verify_predicate_and_lens_decode(cq);

    morphe::Buffer out;
    std::string err;
    ASSERT_EQ(exec.execute(eng, cq.envelope.view(), out, morphekvg::INTERNAL_UID, &err),
              morphekvg::RpcStatus::Ok)
        << err;
    const auto rows = read_flat_rows(out.view());
    const std::vector<std::vector<std::string>> expected = {
        {"/z/home"},
        {"/z/home/sub"},
    };
    EXPECT_EQ(rows, expected);
}

TEST(DendronQueryCompiler, EndToEndMultiAvuNumericMirrorAndColonLikeFallback) {
    TempEngineDir dir("e2e_multi_avu");
    morphekvg::Engine eng(dir.path, 1);
    morphekvg::DendronQueryExecutor exec;
    DendronQueryCompiler compiler;

    auto buf_to_str = [](const morphe::Buffer& buf) {
        return std::string(reinterpret_cast<const char*>(buf.data()), buf.size());
    };

    auto put_data = [&](uint64_t did, const char* coll, const char* name) {
        data_object obj{};
        obj.id = did;
        obj.coll_id = 10;
        obj.name = name;
        obj.coll_name = coll;
        obj.full_path = std::string(coll) + "/" + name;
        obj.owner_name = "rods";
        const auto dbuf = serialize_data_object(obj);
        eng.put_node(did, buf_to_str(dbuf));
        eng.get_store()->put(index_key_type_entry(EntityType::DataObject, did),
                             std::to_string(did), morphekvg::INTERNAL_UID);
        eng.get_store()->put(index_key_data_path(coll, name),
                             std::to_string(did), morphekvg::INTERNAL_UID);
    };

    auto attach_avu = [&](uint64_t did, uint64_t mid, const char* attr, const char* val,
                          const char* units) {
        avu m{};
        m.id = mid;
        m.attribute = attr;
        m.value = val;
        m.units = units;
        const auto mbuf = serialize_avu(m);
        eng.put_node(mid, buf_to_str(mbuf));
        eng.add_edge(did, "HAS_METADATA", 1.0, mid);
        eng.property_index().put(avu_property_scope(EntityType::DataObject), attr, val,
                                 std::to_string(did), units);
    };

    // Object 1001: multi-AVU temp: 50, 5, 'not_a_num'
    put_data(1001, "/z/home", "sensor.dat");
    attach_avu(1001, 2001, "temp", "50", "");
    attach_avu(1001, 2002, "temp", "5", "");
    attach_avu(1001, 2003, "temp", "not_a_num", "");

    // Object 1002: multi-AVU with mismatched units: (temp, 50, F) and (temp, 5, C)
    put_data(1002, "/z/home", "mismatch.dat");
    attach_avu(1002, 2004, "temp", "50", "F");
    attach_avu(1002, 2005, "temp", "5", "C");

    // Object 1003: ExactComposite + numeric AVU (score, 35)
    put_data(1003, "/z/home", "scored.dat");
    attach_avu(1003, 2006, "score", "35", "");

    // Object 1004: AVU value containing ':' for LIKE 'http:%'
    put_data(1004, "/z/home", "link.dat");
    attach_avu(1004, 2007, "url", "http://example.com", "");
    attach_avu(1004, 2008, "url", "ftp://example.org", "");

    // 1. Multi-AVU `> 10` returns ONLY 50 (not 5, not 'not_a_num')
    {
        const auto ast = b::select({"DATA_NAME", "META_DATA_ATTR_VALUE"})
                             .where(b::col("DATA_NAME") == "sensor.dat" &&
                                    b::col("META_DATA_ATTR_NAME") == "temp" &&
                                    b::col("META_DATA_ATTR_VALUE") > "10")
                             .build_dendron();
        const CompiledQuery cq = compiler.compile_select(ast);
        EXPECT_EQ(cq.seed.kind, SeedPlan::Kind::PropertyIndexScan);
        verify_predicate_and_lens_decode(cq);

        morphe::Buffer out;
        std::string err;
        ASSERT_EQ(exec.execute(eng, cq.envelope.view(), out, morphekvg::INTERNAL_UID, &err),
                  morphekvg::RpcStatus::Ok)
            << err;
        const auto rows = read_flat_rows(out.view());
        const std::vector<std::vector<std::string>> expected = {
            {"sensor.dat", "50"},
        };
        EXPECT_EQ(rows, expected);
    }

    // 2. Multi-AVU `< 10` returns ONLY 5 (proving 'not_a_num' with missing `vn` never matches Null < 10)
    {
        const auto ast = b::select({"DATA_NAME", "META_DATA_ATTR_VALUE"})
                             .where(b::col("DATA_NAME") == "sensor.dat" &&
                                    b::col("META_DATA_ATTR_NAME") == "temp" &&
                                    b::col("META_DATA_ATTR_VALUE") < "10")
                             .build_dendron();
        const CompiledQuery cq = compiler.compile_select(ast);
        verify_predicate_and_lens_decode(cq);

        morphe::Buffer out;
        std::string err;
        ASSERT_EQ(exec.execute(eng, cq.envelope.view(), out, morphekvg::INTERNAL_UID, &err),
                  morphekvg::RpcStatus::Ok)
            << err;
        const auto rows = read_flat_rows(out.view());
        const std::vector<std::vector<std::string>> expected = {
            {"sensor.dat", "5"},
        };
        EXPECT_EQ(rows, expected);
    }

    // 3. Multi-AVU cross-attribute/unit rejection: (temp, 50, F) + (temp, 5, C) -> 0 rows
    {
        const auto ast = b::select({"DATA_NAME"})
                             .where(b::col("META_DATA_ATTR_NAME") == "temp" &&
                                    b::col("META_DATA_ATTR_VALUE") > "10" &&
                                    b::col("META_DATA_ATTR_UNITS") == "C")
                             .build_dendron();
        const CompiledQuery cq = compiler.compile_select(ast);
        EXPECT_EQ(cq.seed.kind, SeedPlan::Kind::PropertyIndexScan);
        ASSERT_EQ(cq.steps.size(), 1u);
        EXPECT_EQ(cq.steps[0].label, "HAS_METADATA");
        verify_predicate_and_lens_decode(cq);

        morphe::Buffer out;
        std::string err;
        ASSERT_EQ(exec.execute(eng, cq.envelope.view(), out, morphekvg::INTERNAL_UID, &err),
                  morphekvg::RpcStatus::Ok)
            << err;
        const auto rows = read_flat_rows(out.view());
        EXPECT_TRUE(rows.empty());
    }

    // 4. ExactComposite + numeric AVU comparison (`> 20 AND < 100` on `35`) -> matches consistently
    {
        const auto ast = b::select({"DATA_NAME"})
                             .where(b::col("COLL_NAME") == "/z/home" &&
                                    b::col("DATA_NAME") == "scored.dat" &&
                                    b::col("META_DATA_ATTR_NAME") == "score" &&
                                    b::col("META_DATA_ATTR_VALUE") > "20" &&
                                    b::col("META_DATA_ATTR_VALUE") < "100")
                             .build_dendron();
        const CompiledQuery cq = compiler.compile_select(ast);
        EXPECT_FALSE(cq.is_unsat);
        EXPECT_EQ(cq.seed.kind, SeedPlan::Kind::ExactComposite);
        verify_predicate_and_lens_decode(cq);

        morphe::Buffer resolved_env;
        cq.build_envelope_for_resolved_nodes({1003ULL}, resolved_env);

        morphe::Buffer out;
        std::string err;
        ASSERT_EQ(exec.execute(eng, resolved_env.view(), out, morphekvg::INTERNAL_UID, &err),
                  morphekvg::RpcStatus::Ok)
            << err;
        const auto rows = read_flat_rows(out.view());
        const std::vector<std::vector<std::string>> expected = {
            {"scored.dat"},
        };
        EXPECT_EQ(rows, expected);
    }

    // 5. Colon in LIKE prefix (`META_DATA_ATTR_VALUE LIKE 'http:%'`) falls back cleanly
    //    (does NOT use PropertyIndexScan) and returns 'http://example.com' end-to-end.
    {
        const auto ast = b::select({"DATA_NAME", "META_DATA_ATTR_VALUE"})
                             .where(b::col("META_DATA_ATTR_NAME") == "url" &&
                                    b::col("META_DATA_ATTR_VALUE").like("http:%"))
                             .build_dendron();
        const CompiledQuery cq = compiler.compile_select(ast);
        EXPECT_NE(cq.seed.kind, SeedPlan::Kind::PropertyIndexScan);
        EXPECT_EQ(cq.root_entity, "DataObject");
        ASSERT_EQ(cq.steps.size(), 1u);
        EXPECT_EQ(cq.steps[0].label, "HAS_METADATA");
        verify_predicate_and_lens_decode(cq);

        morphe::Buffer out;
        std::string err;
        ASSERT_EQ(exec.execute(eng, cq.envelope.view(), out, morphekvg::INTERNAL_UID, &err),
                  morphekvg::RpcStatus::Ok)
            << err;
        const auto rows = read_flat_rows(out.view());
        const std::vector<std::vector<std::string>> expected = {
            {"link.dat", "http://example.com"},
        };
        EXPECT_EQ(rows, expected);
    }
}

TEST(DendronQueryCompiler, CodeReviewHardeningEdgeCases) {
    DendronQueryCompiler compiler;

    // 1. Strict double parser & serialize_avu `vn` numeric mirror
    {
        EXPECT_TRUE(try_parse_strict_double("42").has_value());
        EXPECT_DOUBLE_EQ(*try_parse_strict_double("-3.5e2"), -350.0);
        EXPECT_FALSE(try_parse_strict_double("").has_value());
        EXPECT_FALSE(try_parse_strict_double("+5.0").has_value());
        EXPECT_FALSE(try_parse_strict_double(" 5.0").has_value());
        EXPECT_FALSE(try_parse_strict_double("5.0 ").has_value());
        EXPECT_FALSE(try_parse_strict_double("0x1.0p0").has_value());
        EXPECT_FALSE(try_parse_strict_double("-0X1p0").has_value());
        EXPECT_FALSE(try_parse_strict_double("NaN").has_value());
        EXPECT_FALSE(try_parse_strict_double("Inf").has_value());
        EXPECT_FALSE(try_parse_strict_double("1e999").has_value());

        avu num_avu{1, "score", "35.5", "pts", "", ""};
        const auto num_buf = serialize_avu(num_avu);
        EXPECT_EQ(num_buf.view().try_get_str(0, "v"_hk), "35.5");
        ASSERT_TRUE(num_buf.view().try_get_f64(0, "vn"_hk).has_value());
        EXPECT_DOUBLE_EQ(*num_buf.view().try_get_f64(0, "vn"_hk), 35.5);

        avu str_avu{2, "score", "0x1p0", "", "", ""};
        const auto str_buf = serialize_avu(str_avu);
        EXPECT_EQ(str_buf.view().try_get_str(0, "v"_hk), "0x1p0");
        EXPECT_FALSE(str_buf.view().try_get_f64(0, "vn"_hk).has_value());
    }

    // 2. LIMIT / OFFSET > INT64_MAX throws std::invalid_argument
    {
        gq2::select sel;
        sel.projections.push_back(gq2::column{"DATA_NAME"});
        sel.range.number_of_rows = "9223372036854775808"; // INT64_MAX + 1
        auto ast_res = gq2::to_dendron_ast(sel);
        ASSERT_TRUE(ast_res.ok());
        EXPECT_THROW((void)compiler.compile_select(ast_res.value()), std::invalid_argument);
    }
    {
        gq2::select sel;
        sel.projections.push_back(gq2::column{"DATA_NAME"});
        sel.range.offset = "18446744073709551615"; // UINT64_MAX
        auto ast_res = gq2::to_dendron_ast(sel);
        ASSERT_TRUE(ast_res.ok());
        EXPECT_THROW((void)compiler.compile_select(ast_res.value()), std::invalid_argument);
    }

    // 3. DATA_ID = '00042' canonicalizes to "idx:DataObject:id:42"; non-integer falls through
    {
        const auto ast = b::select({"DATA_NAME"}).where(b::col("DATA_ID") == "00042").build_dendron();
        const CompiledQuery cq = compiler.compile_select(ast);
        EXPECT_EQ(cq.seed.kind, SeedPlan::Kind::ExactKey);
        EXPECT_EQ(cq.seed.raw_key, "idx:DataObject:id:42");
    }
    {
        const auto ast = b::select({"DATA_NAME"}).where(b::col("DATA_ID") == "abc").build_dendron();
        const CompiledQuery cq = compiler.compile_select(ast);
        EXPECT_EQ(cq.seed.kind, SeedPlan::Kind::KvPrefix);
        EXPECT_EQ(cq.seed.kv_prefix, "idx:type:DataObject:");
    }

    // 4. Root anchor heuristic for Access-owning entities (Resource & MSRVC)
    {
        const auto ast = b::select({"RESC_NAME", "RESC_ACCESS_NAME"}).build_dendron();
        const CompiledQuery cq = compiler.compile_select(ast);
        EXPECT_EQ(cq.root_entity, "Resource");
        ASSERT_EQ(cq.steps.size(), 1u);
        EXPECT_EQ(cq.steps[0].label, "HAS_ACCESS");
        EXPECT_EQ(cq.steps[0].as_alias, "Access");
    }
    {
        const auto ast = b::select({"MSRVC_NAME", "MSRVC_ACCESS_TYPE"}).build_dendron();
        const CompiledQuery cq = compiler.compile_select(ast);
        EXPECT_EQ(cq.root_entity, "MSRVC");
        ASSERT_EQ(cq.steps.size(), 1u);
        EXPECT_EQ(cq.steps[0].label, "HAS_ACCESS");
        EXPECT_EQ(cq.steps[0].as_alias, "Access");
    }
    {
        const GraphMap* gm = resolve_column("MSRVC_ACCESS_NAME");
        ASSERT_NE(gm, nullptr);
        EXPECT_EQ(gm->entity_type, "Access");
        EXPECT_EQ(gm->field_key, "l");
    }

    // 5. AVU target entity inclusion in ordered_entities & multi-target AVU guard
    {
        const auto ast = b::select({"META_DATA_ATTR_NAME", "META_DATA_ATTR_VALUE"})
                             .where(b::col("META_DATA_ATTR_NAME") == "foo")
                             .build_dendron();
        const CompiledQuery cq = compiler.compile_select(ast);
        EXPECT_EQ(cq.root_entity, "DataObject");
        ASSERT_EQ(cq.steps.size(), 1u);
        EXPECT_EQ(cq.steps[0].label, "HAS_METADATA");
    }
    {
        const auto ast = b::select({"META_DATA_ATTR_NAME", "COLL_OWNER_NAME"}).build_dendron();
        const CompiledQuery cq = compiler.compile_select(ast);
        EXPECT_EQ(cq.root_entity, "DataObject");
        ASSERT_EQ(cq.steps.size(), 2u);
        EXPECT_EQ(cq.steps[0].label, "HAS_METADATA");
        EXPECT_EQ(cq.steps[0].from_alias, "DataObject");
        EXPECT_EQ(cq.steps[0].as_alias, "Metadata");
        EXPECT_EQ(cq.steps[1].label, "IN_COLLECTION");
        EXPECT_EQ(cq.steps[1].from_alias, "DataObject");
        EXPECT_EQ(cq.steps[1].as_alias, "Collection");
    }
    {
        const auto ast = b::select({"META_ZONE_ATTR_NAME", "META_ZONE_ATTR_VALUE"}).build_dendron();
        const CompiledQuery cq = compiler.compile_select(ast);
        EXPECT_EQ(cq.root_entity, "Zone");
        ASSERT_EQ(cq.steps.size(), 1u);
        EXPECT_EQ(cq.steps[0].label, "HAS_METADATA");
    }
    {
        const auto ast =
            b::select({"META_DATA_ATTR_NAME", "META_COLL_ATTR_NAME"}).build_dendron();
        EXPECT_THROW((void)compiler.compile_select(ast), std::invalid_argument);
    }

    // 6. Reject unsupported functions on WHERE predicate LHS (`WHERE LOWER(DATA_NAME) = 'a'`)
    {
        const auto schema = gq2::dendron_schema();
        dendron::AstBuilder ab;
        ab.set_schema_fingerprint(schema->fingerprint());
        const auto op_select = *schema->find_op("irods.genquery.select");
        const auto op_list = *schema->find_op("irods.genquery.list");
        const auto op_col = *schema->find_op("irods.genquery.col");
        const auto op_fn = *schema->find_op("irods.genquery.fn");
        const auto op_eq = *schema->find_op("core.cmp.eq");
        const auto op_str = *schema->find_op("core.literal.str");
        const auto op_null = *schema->find_op("core.literal.null");

        const auto proj_col = ab.node(op_col, dendron::NodeCategory::Expr)
                                  .attr("name", dendron::Value::from_string_view("DATA_NAME"))
                                  .build();
        const auto projs = ab.node(op_list, dendron::NodeCategory::Expr).child(proj_col).build();

        const auto fn_arg = ab.node(op_col, dendron::NodeCategory::Expr)
                                .attr("name", dendron::Value::from_string_view("DATA_NAME"))
                                .build();
        const auto fn_lhs = ab.node(op_fn, dendron::NodeCategory::Expr)
                                .attr("name", dendron::Value::from_string_view("LOWER"))
                                .child(fn_arg)
                                .build();
        const auto rhs_lit = ab.node(op_str, dendron::NodeCategory::Expr)
                                 .attr("value", dendron::Value::from_string_view("a"))
                                 .build();
        const auto where_eq =
            ab.node(op_eq, dendron::NodeCategory::Expr).child(fn_lhs).child(rhs_lit).build();

        const auto n_gb = ab.node(op_null, dendron::NodeCategory::Expr).build();
        const auto n_ob = ab.node(op_null, dendron::NodeCategory::Expr).build();
        const auto n_rg = ab.node(op_null, dendron::NodeCategory::Expr).build();
        const auto root = ab.node(op_select, dendron::NodeCategory::Stmt)
                              .attr("distinct", dendron::Value::from_bool(false))
                              .child(projs)
                              .child(where_eq)
                              .child(n_gb)
                              .child(n_ob)
                              .child(n_rg)
                              .build();
        ab.add_root(root);
        const dendron::AstModule fn_where_mod = ab.build_mutable();
        EXPECT_THROW((void)compiler.compile_select(fn_where_mod), std::invalid_argument);
    }

    // 7. Oversized (> 128 bytes) column/entity names return nullptr/{} without allocating
    {
        const std::string huge(200, 'A');
        EXPECT_EQ(resolve_column(huge), nullptr);
        EXPECT_TRUE(resolve_dml_entity(huge).empty());
    }
}

} // namespace
