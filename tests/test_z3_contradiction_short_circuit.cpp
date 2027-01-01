#include "irods/morphekvg/dendron_query_compiler.hpp"

#include "irods/genquery2_builder.hpp"

#include <gtest/gtest.h>

namespace {

using namespace irods::morphekvg_catalog::compiler;
namespace b = irods::experimental::genquery2::builder;

#ifdef MORPHEKVG_PLUGIN_ENABLE_Z3

TEST(Z3ContradictionShortCircuit, NumericContradictionsAreUnsat) {
    DendronQueryCompiler compiler;

    // 1. DATA_SIZE > 1000 AND DATA_SIZE < 500 -> UNSAT
    {
        const auto ast = b::select({"DATA_NAME"})
                             .where(b::col("DATA_SIZE") > "1000" && b::col("DATA_SIZE") < "500")
                             .build_dendron();
        const CompiledQuery cq = compiler.compile_select(ast);
        EXPECT_TRUE(cq.is_unsat);
    }

    // 2. DATA_SIZE = 10 AND DATA_SIZE != 10 -> UNSAT
    {
        const auto ast = b::select({"DATA_NAME"})
                             .where(b::col("DATA_SIZE") == "10" && b::col("DATA_SIZE") != "10")
                             .build_dendron();
        const CompiledQuery cq = compiler.compile_select(ast);
        EXPECT_TRUE(cq.is_unsat);
    }

    // 3. DATA_REPL_NUM BETWEEN 5 AND 10 AND DATA_REPL_NUM < 3 -> UNSAT
    {
        const auto ast = b::select({"DATA_NAME"})
                             .where(b::col("DATA_REPL_NUM").between("5", "10") &&
                                    b::col("DATA_REPL_NUM") < "3")
                             .build_dendron();
        const CompiledQuery cq = compiler.compile_select(ast);
        EXPECT_TRUE(cq.is_unsat);
    }

    // 4. Strict boundary contradiction: DATA_SIZE > 10 AND DATA_SIZE <= 10 -> UNSAT
    {
        const auto ast = b::select({"DATA_NAME"})
                             .where(b::col("DATA_SIZE") > "10" && b::col("DATA_SIZE") <= "10")
                             .build_dendron();
        const CompiledQuery cq = compiler.compile_select(ast);
        EXPECT_TRUE(cq.is_unsat);
    }

    // 5. Contradictory AVU numeric range -> UNSAT
    {
        const auto ast = b::select({"DATA_NAME"})
                             .where(b::col("META_DATA_ATTR_NAME") == "temp" &&
                                    b::col("META_DATA_ATTR_VALUE") > "100" &&
                                    b::col("META_DATA_ATTR_VALUE") < "50")
                             .build_dendron();
        const CompiledQuery cq = compiler.compile_select(ast);
        EXPECT_TRUE(cq.is_unsat);
    }
}

TEST(Z3ContradictionShortCircuit, StringAndDisjunctiveContradictionsAreUnsat) {
    DendronQueryCompiler compiler;

    // 1. DATA_NAME = 'a' AND DATA_NAME = 'b' -> UNSAT
    {
        const auto ast = b::select({"DATA_NAME"})
                             .where(b::col("DATA_NAME") == "a" && b::col("DATA_NAME") == "b")
                             .build_dendron();
        const CompiledQuery cq = compiler.compile_select(ast);
        EXPECT_TRUE(cq.is_unsat);
    }

    // 1b. DATA_NAME = 'a' AND DATA_NAME != 'a' -> UNSAT
    {
        const auto ast = b::select({"DATA_NAME"})
                             .where(b::col("DATA_NAME") == "a" && b::col("DATA_NAME") != "a")
                             .build_dendron();
        const CompiledQuery cq = compiler.compile_select(ast);
        EXPECT_TRUE(cq.is_unsat);
    }

    // 2. Contradictory OR where BOTH branches are UNSAT -> UNSAT
    {
        const auto ast = b::select({"DATA_NAME"})
                             .where(b::group(b::col("DATA_SIZE") > "1000" &&
                                             b::col("DATA_SIZE") < "500") ||
                                    b::group(b::col("DATA_NAME") == "a" &&
                                             b::col("DATA_NAME") == "b"))
                             .build_dendron();
        const CompiledQuery cq = compiler.compile_select(ast);
        EXPECT_TRUE(cq.is_unsat);
    }

    // 3. LIKE combined with an independent contradiction -> still provably UNSAT!
    {
        const auto ast = b::select({"DATA_NAME"})
                             .where(b::col("DATA_NAME").like("%foo%") &&
                                    b::col("DATA_SIZE") > "1000" &&
                                    b::col("DATA_SIZE") < "500")
                             .build_dendron();
        const CompiledQuery cq = compiler.compile_select(ast);
        EXPECT_TRUE(cq.is_unsat);
    }
}

TEST(Z3ContradictionShortCircuit, SatisfiableAndLikeQueriesAreNotUnsat) {
    DendronQueryCompiler compiler;

    // 1. DATA_SIZE >= 100 AND DATA_SIZE <= 1000 -> SAT
    {
        const auto ast = b::select({"DATA_NAME"})
                             .where(b::col("DATA_SIZE") >= "100" && b::col("DATA_SIZE") <= "1000")
                             .build_dendron();
        const CompiledQuery cq = compiler.compile_select(ast);
        EXPECT_FALSE(cq.is_unsat);
    }

    // 2. DATA_NAME = 'a' OR DATA_NAME = 'b' -> SAT
    {
        const auto ast = b::select({"DATA_NAME"})
                             .where(b::col("DATA_NAME") == "a" || b::col("DATA_NAME") == "b")
                             .build_dendron();
        const CompiledQuery cq = compiler.compile_select(ast);
        EXPECT_FALSE(cq.is_unsat);
    }

    // 3. DATA_NAME LIKE '%foo%' AND DATA_SIZE > 0 -> SAT (fail-open on LIKE)
    {
        const auto ast = b::select({"DATA_NAME"})
                             .where(b::col("DATA_NAME").like("%foo%") &&
                                    b::col("DATA_SIZE") > "0")
                             .build_dendron();
        const CompiledQuery cq = compiler.compile_select(ast);
        EXPECT_FALSE(cq.is_unsat);
    }

    // 4. OR with one UNSAT branch and one SAT branch -> SAT
    {
        const auto ast = b::select({"DATA_NAME"})
                             .where(b::group(b::col("DATA_SIZE") > "1000" &&
                                             b::col("DATA_SIZE") < "500") ||
                                    b::col("DATA_NAME") == "valid.txt")
                             .build_dendron();
        const CompiledQuery cq = compiler.compile_select(ast);
        EXPECT_FALSE(cq.is_unsat);
    }

    // 5. Query with no WHERE clause -> SAT
    {
        const auto ast = b::select({"DATA_NAME"}).build_dendron();
        const CompiledQuery cq = compiler.compile_select(ast);
        EXPECT_FALSE(cq.is_unsat);
    }

    // 6. Numeric AVU ranges where lexicographic string order disagrees with numeric order
    // ("20" > "100" lexicographically, but 20 < 100 numerically -> MUST be SAT!)
    {
        const auto ast = b::select({"DATA_NAME"})
                             .where(b::col("META_DATA_ATTR_NAME") == "score" &&
                                    b::col("META_DATA_ATTR_VALUE").between("20", "100"))
                             .build_dendron();
        const CompiledQuery cq = compiler.compile_select(ast);
        EXPECT_FALSE(cq.is_unsat);
    }
    {
        const auto ast = b::select({"DATA_NAME"})
                             .where(b::col("META_DATA_ATTR_NAME") == "score" &&
                                    b::col("META_DATA_ATTR_VALUE") > "20" &&
                                    b::col("META_DATA_ATTR_VALUE") < "100")
                             .build_dendron();
        const CompiledQuery cq = compiler.compile_select(ast);
        EXPECT_FALSE(cq.is_unsat);
    }
    {
        const auto ast = b::select({"DATA_NAME"})
                             .where(b::col("META_DATA_ATTR_NAME") == "score" &&
                                    b::col("META_DATA_ATTR_VALUE") == "100" &&
                                    b::col("META_DATA_ATTR_VALUE") > "20")
                             .build_dendron();
        const CompiledQuery cq = compiler.compile_select(ast);
        EXPECT_FALSE(cq.is_unsat);
    }

    // 7. Z3 soundness: float-capable numeric fields use Real sort, never Int
    {
        const auto ast = b::select({"SLD_RESC_NAME"})
                             .where(b::col("SLD_LOAD_FACTOR") > "1" &&
                                    b::col("SLD_LOAD_FACTOR") < "2")
                             .build_dendron();
        const CompiledQuery cq = compiler.compile_select(ast);
        EXPECT_FALSE(cq.is_unsat);
    }

    // 8. Z3 soundness: ordered string comparisons respect BytecodeVM `Null < ""` semantics
    {
        const auto ast = b::select({"DATA_NAME"})
                             .where(b::col("DATA_COMMENTS") < "")
                             .build_dendron();
        const CompiledQuery cq = compiler.compile_select(ast);
        EXPECT_FALSE(cq.is_unsat);
    }
    {
        const auto ast = b::select({"DATA_NAME"})
                             .where(b::col("DATA_COMMENTS") <= "" &&
                                    b::col("DATA_COMMENTS") != "")
                             .build_dendron();
        const CompiledQuery cq = compiler.compile_select(ast);
        EXPECT_FALSE(cq.is_unsat);
    }

    // 9. Z3 soundness: large i64 (|v| >= 2^53) fails open due to IEEE-754 double rounding
    {
        const auto ast = b::select({"DATA_NAME"})
                             .where(b::col("DATA_ID") == "9007199254740993" &&
                                    b::col("DATA_ID") == "9007199254740992.0")
                             .build_dendron();
        const CompiledQuery cq = compiler.compile_select(ast);
        EXPECT_FALSE(cq.is_unsat);
    }
    // Boundary at exact 2^53: 9007199254740993 > 9007199254740992 AND rounds to 9007199254740992.0
    {
        const auto ast = b::select({"DATA_NAME"})
                             .where(b::col("DATA_ID") == "9007199254740992.0" &&
                                    b::col("DATA_ID") > "9007199254740992")
                             .build_dendron();
        const CompiledQuery cq = compiler.compile_select(ast);
        EXPECT_FALSE(cq.is_unsat);
    }
    // Float64-stored field compared against two large i64 literals without an explicit f64 literal
    {
        const auto ast = b::select({"SLD_RESC_NAME"})
                             .where(b::col("SLD_LOAD_FACTOR") == "9007199254740992" &&
                                    b::col("SLD_LOAD_FACTOR") == "9007199254740993")
                             .build_dendron();
        const CompiledQuery cq = compiler.compile_select(ast);
        EXPECT_FALSE(cq.is_unsat);
    }
}

#else

TEST(Z3ContradictionShortCircuit, DisabledDefaultsToSatisfiable) {
    DendronQueryCompiler compiler;
    const auto ast = b::select({"DATA_NAME"})
                         .where(b::col("DATA_SIZE") > "1000" && b::col("DATA_SIZE") < "500")
                         .build_dendron();
    const CompiledQuery cq = compiler.compile_select(ast);
    EXPECT_FALSE(cq.is_unsat);
}

#endif

} // namespace
