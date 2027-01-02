#include "irods/morphekvg/telos_kernels.hpp"

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <limits>
#include <vector>

namespace {

using namespace irods::morphekvg_catalog::kernels;

constexpr int64_t kI64Min = std::numeric_limits<int64_t>::min();
constexpr int64_t kI64Max = std::numeric_limits<int64_t>::max();

const std::vector<int64_t>& boundary_values() {
    static const std::vector<int64_t> kVals = {
        kI64Min,
        kI64Min + 1,
        -1000000,
        -1201,
        -1,
        0,
        1,
        2,
        5,
        10,
        100,
        1000,
        1010,
        1050,
        1080,
        1120,
        1199,
        1200,
        1201,
        5000,
        static_cast<int64_t>(std::numeric_limits<int32_t>::max()),
        static_cast<int64_t>(std::numeric_limits<int32_t>::max()) + 1,
        kI64Max - 10,
        kI64Max - 1,
        kI64Max,
    };
    return kVals;
}

TEST(DbTelosDifferential, TicketCheckUsesParityAndBoundaries) {
    for (int64_t uc : boundary_values()) {
        for (int64_t ul : boundary_values()) {
            EXPECT_EQ(ticket_check_uses(uc, ul), cpp_reference::ticket_check_uses(uc, ul))
                << "uc=" << uc << " ul=" << ul;
        }
    }
    EXPECT_EQ(ticket_check_uses(0, 2), 1);
    EXPECT_EQ(ticket_check_uses(1, 2), 2);
    EXPECT_EQ(ticket_check_uses(2, 2), -1);
    EXPECT_EQ(ticket_check_uses(100, 0), 101);
    EXPECT_EQ(ticket_check_uses(-1, 0), -1);
    EXPECT_EQ(ticket_check_uses(0, -1), -1);
    EXPECT_EQ(ticket_check_uses(kI64Max, 0), -1);
    EXPECT_EQ(ticket_check_uses(kI64Max - 1, 0), kI64Max);
}

TEST(DbTelosDifferential, TicketCheckWriteFilesParityAndBoundaries) {
    for (int64_t wfc : boundary_values()) {
        for (int64_t wfl : boundary_values()) {
            EXPECT_EQ(ticket_check_write_files(wfc, wfl),
                      cpp_reference::ticket_check_write_files(wfc, wfl))
                << "wfc=" << wfc << " wfl=" << wfl;
        }
    }
    EXPECT_EQ(ticket_check_write_files(0, 10), 1);
    EXPECT_EQ(ticket_check_write_files(10, 10), -1);
    EXPECT_EQ(ticket_check_write_files(50, 0), 51);
    EXPECT_EQ(ticket_check_write_files(-1, 10), -1);
    EXPECT_EQ(ticket_check_write_files(0, -1), -1);
    EXPECT_EQ(ticket_check_write_files(kI64Max, 0), -1);
}

TEST(DbTelosDifferential, TicketCheckWriteBytesParityAndBoundaries) {
    const std::array<int64_t, 12> vals = {
        kI64Min, -1, 0, 1, 200, 800, 1000, 1001, kI64Max / 2, kI64Max - 1, kI64Max, 500,
    };
    for (int64_t wbc : vals) {
        for (int64_t bytes : vals) {
            for (int64_t wbl : vals) {
                EXPECT_EQ(ticket_check_write_bytes(wbc, bytes, wbl),
                          cpp_reference::ticket_check_write_bytes(wbc, bytes, wbl))
                    << "wbc=" << wbc << " bytes=" << bytes << " wbl=" << wbl;
            }
        }
    }
    EXPECT_EQ(ticket_check_write_bytes(0, 200, 1000), 200);
    EXPECT_EQ(ticket_check_write_bytes(800, 200, 1000), 1000);
    EXPECT_EQ(ticket_check_write_bytes(800, 201, 1000), -1);
    EXPECT_EQ(ticket_check_write_bytes(kI64Max, 1, 0), -1);
    EXPECT_EQ(ticket_check_write_bytes(kI64Max, 0, 0), kI64Max);
    EXPECT_EQ(ticket_check_write_bytes(-1, 10, 100), -1);
    EXPECT_EQ(ticket_check_write_bytes(10, -1, 100), -1);
    EXPECT_EQ(ticket_check_write_bytes(10, 10, -1), -1);
}

TEST(DbTelosDifferential, ValidateLimitOffsetParityAndBoundaries) {
    for (int64_t v : boundary_values()) {
        EXPECT_EQ(validate_limit_offset(v), cpp_reference::validate_limit_offset(v))
            << "val=" << v;
    }
    EXPECT_EQ(validate_limit_offset(kI64Min), 0);
    EXPECT_EQ(validate_limit_offset(-1), 0);
    EXPECT_EQ(validate_limit_offset(0), 1);
    EXPECT_EQ(validate_limit_offset(1), 1);
    EXPECT_EQ(validate_limit_offset(kI64Max), 1);
}

TEST(DbTelosDifferential, NormalizeAccessRankParityAndBoundaries) {
    for (int64_t r : boundary_values()) {
        EXPECT_EQ(normalize_access_rank(r), cpp_reference::normalize_access_rank(r))
            << "raw_rank=" << r;
    }
    EXPECT_EQ(normalize_access_rank(kI64Min), 0);
    EXPECT_EQ(normalize_access_rank(-1), 0);
    EXPECT_EQ(normalize_access_rank(0), 0);
    EXPECT_EQ(normalize_access_rank(1), 1);
    EXPECT_EQ(normalize_access_rank(1010), 1010);
    EXPECT_EQ(normalize_access_rank(1050), 1050);
    EXPECT_EQ(normalize_access_rank(1080), 1080);
    EXPECT_EQ(normalize_access_rank(1120), 1120);
    EXPECT_EQ(normalize_access_rank(1200), 1200);
    EXPECT_EQ(normalize_access_rank(1201), 0);
    EXPECT_EQ(normalize_access_rank(kI64Max), 0);
}

#ifdef IRODS_DB_USE_TELOS
TEST(DbTelosDifferential, CompiledTelosRuntimeIsActive) {
    EXPECT_TRUE(kUsingCompiledTelos);
}
#endif

} // namespace
