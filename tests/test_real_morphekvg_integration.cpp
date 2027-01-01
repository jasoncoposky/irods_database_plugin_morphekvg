#include "plugin_test_helpers.hpp"

#include <gtest/gtest.h>

#include <cerrno>
#include <cstring>
#include <sys/wait.h>
#include <unistd.h>

#include <string>

namespace {

using namespace irods::morphekvg_catalog;
using namespace irods::morphekvg_test;
namespace gq2 = irods::experimental::genquery2;
namespace b = irods::experimental::genquery2::builder;

class RealMorphekvgIntegrationTest : public MorphekvgPluginTestBase {};

TEST_F(RealMorphekvgIntegrationTest, EndToEndWorkflowAndPosixForkSafety) {
    // 1. Seed parent catalog state before fork()
    ASSERT_TRUE(register_collection("/tempZone/home/rods/fork_test").ok());
    ASSERT_TRUE(register_data_object("/tempZone/home/rods/fork_test/parent_pre.dat", 1024).ok());

    const KeyValPair* no_cond = nullptr;
    ASSERT_TRUE(call_op(irods::DATABASE_OP_ADD_AVU_METADATA,
                        "-d",
                        "/tempZone/home/rods/fork_test/parent_pre.dat",
                        "phase",
                        "1",
                        "num",
                        no_cond)
                    .ok());

    // 2. Real POSIX fork() exercising pthread_atfork -> reset_after_fork()
    const pid_t child = ::fork();
    ASSERT_GE(child, 0) << "fork() failed: " << std::strerror(errno);

    if (child == 0) {
        // Child process MUST be able to query pre-fork state and write new catalog records
        // without ZMQ socket corruption or mutex deadlock!
        gq2::options opts{};
        opts.admin_mode = true;
        opts.user_name = "rods";
        opts.user_zone = "tempZone";

        ResultSet rs;
        const auto sel = b::select({"DATA_NAME", "DATA_SIZE"})
                             .where(b::col("COLL_NAME") == "/tempZone/home/rods/fork_test")
                             .build();
        if (!exec_dendron_select(sel, opts, rs).ok() || rs.row_count() != 1u ||
            rs.get_field(0, 0) != "parent_pre.dat") {
            ::_exit(10);
        }

        // Child registers a new data object visible to parent after child exits
        if (!register_data_object("/tempZone/home/rods/fork_test/child_post.dat", 2048).ok()) {
            ::_exit(11);
        }

        // Child re-queries and sees both objects
        ResultSet rs2;
        if (!exec_dendron_select(sel, opts, rs2).ok() || rs2.row_count() != 2u) {
            ::_exit(12);
        }
        ::_exit(0);
    }

    // Parent waits for child and concurrently verifies parent ZMQ connection remains healthy
    int status = 0;
    pid_t waited = -1;
    do {
        waited = ::waitpid(child, &status, 0);
    } while (waited < 0 && errno == EINTR);
    ASSERT_EQ(waited, child);
    ASSERT_TRUE(WIFEXITED(status)) << "Child terminated abnormally (signal " << WTERMSIG(status) << ")";
    ASSERT_EQ(WEXITSTATUS(status), 0) << "Child post-fork test failed with exit code " << WEXITSTATUS(status);

    // Parent writes another object post-fork and sees all 3 objects (parent_pre, child_post, parent_post)
    ASSERT_TRUE(register_data_object("/tempZone/home/rods/fork_test/parent_post.dat", 4096).ok());

    gq2::options opts{};
    opts.admin_mode = true;
    opts.user_name = "rods";
    opts.user_zone = "tempZone";

    nlohmann::json rows;
    ASSERT_TRUE(exec_gq2_json(
                    "SELECT DATA_NAME, DATA_SIZE WHERE COLL_NAME = '/tempZone/home/rods/fork_test' "
                    "ORDER BY DATA_NAME ASC",
                    opts,
                    rows)
                    .ok());
    ASSERT_EQ(rows.size(), 3u);
    EXPECT_EQ(rows[0][0], "child_post.dat");
    EXPECT_EQ(rows[0][1], "2048");
    EXPECT_EQ(rows[1][0], "parent_post.dat");
    EXPECT_EQ(rows[1][1], "4096");
    EXPECT_EQ(rows[2][0], "parent_pre.dat");
    EXPECT_EQ(rows[2][1], "1024");
}

class CompatSymlinkPluginTest : public MorphekvgPluginTestBase {
protected:
    std::string plugin_so_path() const override {
        return MORPHEKVG_COMPAT_PLUGIN_SO;
    }
};

TEST_F(CompatSymlinkPluginTest, LoadsCompatSymlinkAndExecutesFullCatalogWorkflow) {
    // Verify plugin loaded through MORPHEKVG_COMPAT_PLUGIN_SO (`libl3kvg.so` -> `libmorphekvg.so`)
    ASSERT_TRUE(plugin_->has_operation(irods::DATABASE_OP_EXECUTE_DENDRON_AST));
    ASSERT_TRUE(plugin_->has_operation(irods::DATABASE_OP_EXECUTE_GENQUERY2));
    ASSERT_TRUE(plugin_->has_operation(irods::DATABASE_OP_EXECUTE_GENQUERY2_BUFFER));
    ASSERT_TRUE(plugin_->has_operation(irods::DATABASE_OP_ATOMIC_APPLY));

    ASSERT_TRUE(register_collection("/tempZone/home/rods/compat_dir").ok());
    ASSERT_TRUE(register_data_object("/tempZone/home/rods/compat_dir/hello.txt", 777).ok());

    gq2::options opts{};
    opts.admin_mode = true;
    opts.user_name = "rods";
    opts.user_zone = "tempZone";

    ResultSet rs;
    const auto sel = b::select({"DATA_NAME", "DATA_SIZE"})
                         .where(b::col("COLL_NAME") == "/tempZone/home/rods/compat_dir")
                         .build();
    ASSERT_TRUE(exec_dendron_select(sel, opts, rs).ok());
    ASSERT_EQ(rs.row_count(), 1u);
    EXPECT_EQ(rs.get_field(0, 0), "hello.txt");
    EXPECT_EQ(rs.get_field(0, 1), "777");
}

} // namespace
