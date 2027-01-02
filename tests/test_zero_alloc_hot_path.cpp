#include "irods/morphekvg/catalog_models.hpp"
#include "irods/morphekvg/dendron_query_compiler.hpp"

#include "irods/genquery2_builder.hpp"
#include "irods/genquery2_dendron_dialect.hpp"

#include <dendron/bytecode.hpp>
#include <dendron/codec_lite3.hpp>
#include <dendron/lens_lite3.hpp>
#include <gtest/gtest.h>
#include <morphe/morphe.hpp>
#include <morphekvg/dendron_query.hpp>
#include <morphekvg/engine.hpp>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <string>
#include <string_view>

namespace {

thread_local bool g_counting_active{false};
thread_local size_t g_alloc_count{0};

} // namespace

#if defined(__GNUC__) && !defined(__clang__)
__attribute__((noinline))
#endif
void* operator new(std::size_t sz) {
    if (g_counting_active) {
        ++g_alloc_count;
    }
    if (sz == 0) {
        sz = 1;
    }
    if (void* p = std::malloc(sz)) {
        return p;
    }
    throw std::bad_alloc();
}

void* operator new[](std::size_t sz) {
    return ::operator new(sz);
}

void* operator new(std::size_t sz, const std::nothrow_t&) noexcept {
    if (g_counting_active) {
        ++g_alloc_count;
    }
    if (sz == 0) {
        sz = 1;
    }
    return std::malloc(sz);
}

void* operator new[](std::size_t sz, const std::nothrow_t&) noexcept {
    return ::operator new(sz, std::nothrow);
}

void* operator new(std::size_t sz, std::align_val_t al) {
    if (g_counting_active) {
        ++g_alloc_count;
    }
    if (sz == 0) {
        sz = 1;
    }
    const std::size_t align = std::max(static_cast<std::size_t>(al), sizeof(void*));
    void* p = nullptr;
    if (::posix_memalign(&p, align, sz) == 0 && p != nullptr) {
        return p;
    }
    throw std::bad_alloc();
}

void* operator new[](std::size_t sz, std::align_val_t al) {
    return ::operator new(sz, al);
}

void* operator new(std::size_t sz, std::align_val_t al, const std::nothrow_t&) noexcept {
    if (g_counting_active) {
        ++g_alloc_count;
    }
    if (sz == 0) {
        sz = 1;
    }
    const std::size_t align = std::max(static_cast<std::size_t>(al), sizeof(void*));
    void* p = nullptr;
    if (::posix_memalign(&p, align, sz) == 0) {
        return p;
    }
    return nullptr;
}

void* operator new[](std::size_t sz, std::align_val_t al, const std::nothrow_t&) noexcept {
    return ::operator new(sz, al, std::nothrow);
}

#if defined(__GNUC__) && !defined(__clang__)
__attribute__((noinline))
#endif
void operator delete(void* p) noexcept {
    std::free(p);
}

void operator delete[](void* p) noexcept {
    ::operator delete(p);
}

void operator delete(void* p, std::size_t) noexcept {
    ::operator delete(p);
}

void operator delete[](void* p, std::size_t) noexcept {
    ::operator delete(p);
}

void operator delete(void* p, const std::nothrow_t&) noexcept {
    std::free(p);
}

void operator delete[](void* p, const std::nothrow_t&) noexcept {
    std::free(p);
}

void operator delete(void* p, std::align_val_t) noexcept {
    std::free(p);
}

void operator delete[](void* p, std::align_val_t) noexcept {
    std::free(p);
}

void operator delete(void* p, std::size_t, std::align_val_t) noexcept {
    std::free(p);
}

void operator delete[](void* p, std::size_t, std::align_val_t) noexcept {
    std::free(p);
}

void operator delete(void* p, std::align_val_t, const std::nothrow_t&) noexcept {
    std::free(p);
}

void operator delete[](void* p, std::align_val_t, const std::nothrow_t&) noexcept {
    std::free(p);
}

namespace {

using namespace irods::morphekvg_catalog;
using namespace morphe::literals;
namespace b = irods::experimental::genquery2::builder;

TEST(ZeroAllocHotPathTest, SteadyStateBytecodePredicateAndCompiledLensZeroHeapAllocations) {
    // 1. Compile a realistic irods.genquery@1 query into morphekvg.row@1 predicate + lite3.lens@1 lens
    auto genquery_ast =
        b::select({"DATA_NAME", "COLL_NAME", "DATA_SIZE", "DATA_OWNER_NAME"})
            .where(b::col("COLL_NAME") == "/tempZone/home/rods/grpA" &&
                   b::col("DATA_SIZE") >= "200" &&
                   b::col("DATA_NAME").like("%.txt"))
            .build_dendron();

    compiler::DendronQueryCompiler qc;
    const compiler::CompiledQuery compiled = qc.compile_select(genquery_ast);
    ASSERT_FALSE(compiled.is_unsat);
    ASSERT_TRUE(compiled.has_predicate);
    ASSERT_TRUE(compiled.has_lens);
    ASSERT_GT(compiled.predicate_l3.size(), 0u);
    ASSERT_GT(compiled.lens_l3.size(), 0u);

    // 2. Decode & compile morphekvg.row@1 predicate into a BytecodeProgram
    const auto row_schema = morphekvg::morphekvg_row_schema();
    const auto row_engine = morphekvg::morphekvg_row_engine();
    dendron::DecodeOptions dec_opts{};
    dec_opts.verify_fingerprint = true;
    dec_opts.validate_on_decode = true;
    dec_opts.record_spans = false;

    auto dec_pred = dendron::decode_lite3(compiled.predicate_l3, *row_schema, dec_opts);
    ASSERT_TRUE(dec_pred.ok());

    dendron::PassManager pm;
    pm.add_transform(&dendron::constant_fold);
    pm.add_transform(&dendron::normalize_in_sets);
    pm.enable_bind_locals(true);
    auto sealed_pred = pm.run(dec_pred.value(), *row_schema);
    ASSERT_TRUE(sealed_pred.ok());
    ASSERT_EQ(sealed_pred.value()->roots.size(), 1u);

    auto prog_res = dendron::compile_bytecode(
        sealed_pred.value(), sealed_pred.value()->roots[0], *row_schema, *row_engine);
    ASSERT_TRUE(prog_res.ok());
    const auto pred_prog = std::move(prog_res.value());
    ASSERT_NE(pred_prog, nullptr);

    // 3. Decode & compile lite3.lens@1 projection into a CompiledLens
    const auto lens_schema = dendron::default_lens_schema();
    auto dec_lens = dendron::decode_lite3(compiled.lens_l3, *lens_schema, dec_opts);
    ASSERT_TRUE(dec_lens.ok());

    dendron::ExecLimits limits{};
    auto lens_res = dendron::CompiledLens::compile(dec_lens.value(), lens_schema, limits);
    ASSERT_TRUE(lens_res.ok());
    const auto compiled_lens = std::move(lens_res.value());
    ASSERT_NE(compiled_lens, nullptr);

    // 4. Construct realistic matching DataObject + Replica node payloads
    data_object dobj;
    dobj.id = 4242;
    dobj.coll_id = 101;
    dobj.coll_name = "/tempZone/home/rods/grpA";
    dobj.name = "beta.txt";
    dobj.full_path = "/tempZone/home/rods/grpA/beta.txt";
    dobj.owner_name = "rods";
    dobj.owner_zone = "tempZone";
    dobj.size = 300;
    const morphe::Buffer row_buf = serialize_data_object(dobj);

    replica repl;
    repl.data_id = 4242;
    repl.replica_number = 0;
    repl.resource_id = 200;
    repl.size = 300;
    repl.status = "1";
    repl.physical_path = "/vault/beta.txt";
    repl.resc_hier = "fastResc";
    const morphe::Buffer repl_buf = serialize_replica(repl);

    morphekvg::Node row_node(nullptr, 4242);
    row_node.hydrate(std::string_view(
        reinterpret_cast<const char*>(row_buf.data()), row_buf.size()));

    morphekvg::Node repl_node(nullptr, 4243);
    repl_node.hydrate(std::string_view(
        reinterpret_cast<const char*>(repl_buf.data()), repl_buf.size()));

    std::vector<std::string> alias_names;
    std::vector<morphekvg::Node*> alias_nodes;
    alias_names.push_back(compiled.root_alias);
    alias_nodes.push_back(&row_node);
    for (const auto& step : compiled.steps) {
        alias_names.push_back(step.as_alias);
        alias_nodes.push_back(&repl_node);
    }

    morphekvg::DendronRowContext row_ctx{};
    row_ctx.engine = nullptr;
    row_ctx.alias_names = alias_names.data();
    row_ctx.alias_nodes = alias_nodes.data();
    row_ctx.alias_count = alias_names.size();
    row_ctx.root_slot = 0;
    row_ctx.ctx = compiled.ctx_l3.view();
    row_ctx.principal_id = morphekvg::INTERNAL_UID;

    dendron::HostContext host_ctx;
    host_ctx.set(morphekvg::kDendronRowContextHostSlot, &row_ctx);

    // Reusable stack-allocated EvalFrames and reusable morphe::Buffer output
    dendron::EvalFrame pred_frame;
    dendron::EvalFrame lens_frame;
    morphe::Buffer lens_out;
    const morphe::BufferView in_view = row_node.payload_view();
    ASSERT_FALSE(in_view.empty());

    // 5. Warm up once to establish steady-state buffer capacities
    {
        pred_frame.reset();
        const dendron::ExecResult pres =
            dendron::BytecodeVM::run(*pred_prog, pred_frame, host_ctx, limits);
        ASSERT_TRUE(pres.ok());
        ASSERT_TRUE(pres.value.as_bool());

        lens_frame.reset();
        const dendron::ExecResult lres =
            compiled_lens->apply(in_view, lens_out, lens_frame, compiled.ctx_l3.view());
        ASSERT_TRUE(lres.ok());
        EXPECT_EQ(lens_out.view().try_get_str(0, "n"_hk).value_or(""), "beta.txt");
        EXPECT_EQ(lens_out.view().try_get_str(0, "pn"_hk).value_or(""), "/tempZone/home/rods/grpA");
        EXPECT_EQ(lens_out.view().try_get_str(0, "own"_hk).value_or(""), "rods");
    }

    // 6. Measure 1,000 steady-state BytecodeVM + CompiledLens evaluations with heap counting active
    constexpr size_t kIterations = 1000;
    size_t matched_count = 0;
    size_t projected_count = 0;
    size_t observed_allocs = 0;
    {
        struct CountingScope {
            CountingScope() noexcept {
                g_alloc_count = 0;
                g_counting_active = true;
            }
            ~CountingScope() noexcept {
                g_counting_active = false;
            }
        } scope;

        for (size_t i = 0; i < kIterations; ++i) {
            pred_frame.reset();
            const dendron::ExecResult pres =
                dendron::BytecodeVM::run(*pred_prog, pred_frame, host_ctx, limits);
            if (pres.ok() && pres.value.as_bool()) {
                ++matched_count;
            }

            lens_frame.reset();
            const dendron::ExecResult lres =
                compiled_lens->apply(in_view, lens_out, lens_frame, compiled.ctx_l3.view());
            if (lres.ok() && lens_out.size() > 0) {
                ++projected_count;
            }
        }
        observed_allocs = g_alloc_count;
    }

    EXPECT_EQ(matched_count, kIterations);
    EXPECT_EQ(projected_count, kIterations);
    EXPECT_EQ(observed_allocs, 0u);
    std::printf("[morphekvg-zero-alloc] %zu steady-state BytecodeVM + CompiledLens evaluations: %zu heap allocations\n",
                kIterations, observed_allocs);
}

} // namespace
