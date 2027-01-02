#pragma once

#include <cstdint>
#include <limits>

#ifdef IRODS_DB_USE_TELOS
#include "irods_db_telos.h"
#endif

namespace irods::morphekvg_catalog::kernels {

#ifdef IRODS_DB_USE_TELOS
inline constexpr bool kUsingCompiledTelos = true;
#else
inline constexpr bool kUsingCompiledTelos = false;
#endif

namespace cpp_reference {

[[nodiscard]] inline int64_t ticket_check_uses(int64_t uses_count, int64_t uses_limit) noexcept {
    if (uses_count < 0 || uses_limit < 0) {
        return -1;
    }
    if (uses_limit > 0 && uses_count >= uses_limit) {
        return -1;
    }
    if (uses_count >= std::numeric_limits<int64_t>::max()) {
        return -1;
    }
    return uses_count + 1;
}

[[nodiscard]] inline int64_t ticket_check_write_files(int64_t wfc, int64_t wfl) noexcept {
    if (wfc < 0 || wfl < 0) {
        return -1;
    }
    if (wfl > 0 && wfc >= wfl) {
        return -1;
    }
    if (wfc >= std::numeric_limits<int64_t>::max()) {
        return -1;
    }
    return wfc + 1;
}

[[nodiscard]] inline int64_t ticket_check_write_bytes(int64_t wbc,
                                                      int64_t bytes,
                                                      int64_t wbl) noexcept {
    if (wbc < 0 || bytes < 0 || wbl < 0) {
        return -1;
    }
    if (bytes > std::numeric_limits<int64_t>::max() - wbc) {
        return -1;
    }
    const int64_t next_wbc = wbc + bytes;
    if (wbl > 0 && next_wbc > wbl) {
        return -1;
    }
    return next_wbc;
}

[[nodiscard]] inline int32_t validate_limit_offset(int64_t val) noexcept {
    return val >= 0 ? 1 : 0;
}

[[nodiscard]] inline int32_t normalize_access_rank(int64_t raw_rank) noexcept {
    if (raw_rank <= 0 || raw_rank > 1200) {
        return 0;
    }
    return static_cast<int32_t>(raw_rank);
}

} // namespace cpp_reference

[[nodiscard]] inline int64_t ticket_check_uses(int64_t uses_count, int64_t uses_limit) noexcept {
#ifdef IRODS_DB_USE_TELOS
    return ::irods_db_ticket_check_uses(uses_count, uses_limit);
#else
    return cpp_reference::ticket_check_uses(uses_count, uses_limit);
#endif
}

[[nodiscard]] inline int64_t ticket_check_write_files(int64_t wfc, int64_t wfl) noexcept {
#ifdef IRODS_DB_USE_TELOS
    return ::irods_db_ticket_check_write_files(wfc, wfl);
#else
    return cpp_reference::ticket_check_write_files(wfc, wfl);
#endif
}

[[nodiscard]] inline int64_t ticket_check_write_bytes(int64_t wbc,
                                                      int64_t bytes,
                                                      int64_t wbl) noexcept {
#ifdef IRODS_DB_USE_TELOS
    return ::irods_db_ticket_check_write_bytes(wbc, bytes, wbl);
#else
    return cpp_reference::ticket_check_write_bytes(wbc, bytes, wbl);
#endif
}

[[nodiscard]] inline int32_t validate_limit_offset(int64_t val) noexcept {
#ifdef IRODS_DB_USE_TELOS
    return ::irods_db_validate_limit_offset(val);
#else
    return cpp_reference::validate_limit_offset(val);
#endif
}

[[nodiscard]] inline int32_t normalize_access_rank(int64_t raw_rank) noexcept {
#ifdef IRODS_DB_USE_TELOS
    return ::irods_db_normalize_access_rank(raw_rank);
#else
    return cpp_reference::normalize_access_rank(raw_rank);
#endif
}

} // namespace irods::morphekvg_catalog::kernels
