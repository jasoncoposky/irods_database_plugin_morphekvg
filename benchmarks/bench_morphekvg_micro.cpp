#include "irods/morphekvg/catalog_store.hpp"
#include "morphekvg_test_fixture.hpp"

#include "irods/genquery2_builder.hpp"
#include "irods/genquery2_dendron_dialect.hpp"
#include "irods/irods_database_constants.hpp"
#include "irods/irods_database_plugin.hpp"
#include "irods/objInfo.h"
#include "irods/private/genquery2_driver.hpp"

#include <dendron/ast.hpp>
#include <morphe/morphe.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <iomanip>
#include <iostream>
#include <memory>
#include <numeric>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using namespace irods::morphekvg_catalog;
using namespace irods::morphekvg_test;
using namespace morphe::literals;
namespace gq2 = irods::experimental::genquery2;
namespace b = irods::experimental::genquery2::builder;

struct LatencyStats {
    size_t samples = 0;
    double mean_ms = 0.0;
    double median_ms = 0.0;
    double p95_ms = 0.0;
    double min_ms = 0.0;
    double max_ms = 0.0;
};

LatencyStats compute_stats(std::vector<double> samples_ms) {
    LatencyStats st{};
    st.samples = samples_ms.size();
    if (samples_ms.empty()) {
        return st;
    }
    std::sort(samples_ms.begin(), samples_ms.end());
    const size_t n = samples_ms.size();
    st.min_ms = samples_ms.front();
    st.max_ms = samples_ms.back();
    st.mean_ms =
        std::accumulate(samples_ms.begin(), samples_ms.end(), 0.0) / static_cast<double>(n);
    if (n % 2 == 1) {
        st.median_ms = samples_ms[n / 2];
    } else {
        st.median_ms = 0.5 * (samples_ms[n / 2 - 1] + samples_ms[n / 2]);
    }
    const size_t p95_idx =
        std::min(n - 1, static_cast<size_t>(std::ceil(0.95 * static_cast<double>(n))) - 1);
    st.p95_ms = samples_ms[p95_idx];
    return st;
}

void require_ok(const irods::error& err, const char* context) {
    if (!err.ok()) {
        throw std::runtime_error(std::string(context) + " failed (code=" +
                                 std::to_string(err.code()) + "): " + err.result());
    }
}

void require_cond(bool cond, const std::string& msg) {
    if (!cond) {
        throw std::runtime_error("Invariant failed: " + msg);
    }
}

struct SeedSummary {
    size_t collections = 0;
    size_t objects = 0;
    size_t replicas = 0;
    size_t avus = 0;
};

SeedSummary seed_nested_tree(CatalogStore& store,
                             resc_id_t resc_id,
                             const std::string& root,
                             int dir_count,
                             int leaf_per_dir,
                             int objs_per_leaf) {
    SeedSummary summary{};

    collection root_c;
    root_c.name = root;
    root_c.owner_name = "rods";
    coll_id_t cid = 0;
    require_ok(store.register_collection(root_c, cid), "register root collection");
    ++summary.collections;

    int obj_seq = 0;
    for (int d1 = 0; d1 < dir_count; ++d1) {
        const std::string p1 = root + "/dir_" + std::to_string(d1);
        collection c1;
        c1.name = p1;
        c1.owner_name = "rods";
        require_ok(store.register_collection(c1, cid), "register level-1 collection");
        ++summary.collections;

        for (int d2 = 0; d2 < leaf_per_dir; ++d2) {
            const std::string p2 = p1 + "/leaf_" + std::to_string(d2);
            collection c2;
            c2.name = p2;
            c2.owner_name = "rods";
            require_ok(store.register_collection(c2, cid), "register level-2 collection");
            ++summary.collections;

            for (int f = 0; f < objs_per_leaf; ++f) {
                data_object dobj;
                dobj.name = "f_" + std::to_string(obj_seq) + ".dat";
                dobj.coll_name = p2;
                dobj.owner_name = "rods";
                dobj.size = static_cast<uint64_t>(1024 + obj_seq);

                replica r;
                r.replica_number = 0;
                r.resource_id = resc_id;
                r.physical_path = "/vault" + p2 + "/" + dobj.name;
                r.resc_hier = "demoResc";
                r.size = static_cast<int64_t>(dobj.size);
                r.status = "1";

                data_id_t did = 0;
                require_ok(store.register_data_object(dobj, did, &r, /*skip_existence_check=*/true),
                           "register data object");
                ++summary.objects;
                ++summary.replicas;

                avu a;
                a.attribute = "bench_metric";
                a.value = std::to_string(obj_seq);
                a.units = (obj_seq % 2 == 0) ? "bytes" : "items";
                require_ok(store.add_avu_metadata("-d", p2 + "/" + dobj.name, a),
                           "add AVU metadata");
                ++summary.avus;
                ++obj_seq;
            }
        }
    }
    return summary;
}

void bench_subtree_and_batch_delete(int dir_count,
                                    int leaf_per_dir,
                                    int objs_per_leaf,
                                    int walk_iters) {
    MorphekvgServerProcess server;
    server.start(1, 4);

    CatalogConfig cfg;
    cfg.endpoints = {server.endpoint()};
    cfg.local_cluster_id = 1;
    cfg.local_zone_name = "tempZone";

    CatalogStore store(std::move(cfg));
    require_ok(store.connect(), "CatalogStore::connect");
    require_ok(store.initialize_catalog(), "CatalogStore::initialize_catalog");

    snowflake_id_t resc_sid = 0;
    require_ok(store.resolve_resource_name("demoResc", resc_sid), "resolve demoResc");
    auto rb = store.get_client()->get_node_payload(1, resc_sid);
    require_cond(rb.has_value(), "demoResc payload exists");
    const resc_id_t resc_id = static_cast<resc_id_t>(rb->view().try_get_i64(0, "id"_hk).value_or(0));

    const std::string root = "/tempZone/home/rods/tree";
    const auto seed_t0 = std::chrono::steady_clock::now();
    const SeedSummary seeded =
        seed_nested_tree(store, resc_id, root, dir_count, leaf_per_dir, objs_per_leaf);
    const auto seed_t1 = std::chrono::steady_clock::now();
    const double seed_ms = std::chrono::duration<double, std::milli>(seed_t1 - seed_t0).count();

    // 1. Recursive ils -r data-object subtree walk (uncached RPC every iteration)
    const auto data_ast = b::select({"COLL_NAME", "DATA_NAME"})
                              .where(b::col("COLL_NAME") == root ||
                                     b::col("COLL_NAME").like(root + "/%"))
                              .build_dendron();

    // Warmup
    for (int w = 0; w < 3; ++w) {
        CatalogStore::reset_caches();
        ResultSet rs;
        require_ok(store.execute_dendron_query_to_resultset(data_ast, rs), "ils -r warmup");
        require_cond(rs.row_count() == seeded.objects,
                     "ils -r data row count mismatch: " + std::to_string(rs.row_count()));
    }

    std::vector<double> data_walk_ms;
    data_walk_ms.reserve(static_cast<size_t>(walk_iters));
    uint64_t data_rpcs_per_query = 0;
    for (int it = 0; it < walk_iters; ++it) {
        CatalogStore::reset_caches();
        store.reset_rpc_count();
        const auto t0 = std::chrono::steady_clock::now();
        ResultSet rs;
        require_ok(store.execute_dendron_query_to_resultset(data_ast, rs), "ils -r data query");
        const auto t1 = std::chrono::steady_clock::now();
        const uint64_t rpcs = store.rpc_count();
        require_cond(rpcs == 1u, "ils -r data walk must be 1 RPC, got " + std::to_string(rpcs));
        require_cond(rs.row_count() == seeded.objects, "ils -r data row count mismatch");
        data_rpcs_per_query = rpcs;
        data_walk_ms.push_back(std::chrono::duration<double, std::milli>(t1 - t0).count());
    }
    const LatencyStats data_st = compute_stats(data_walk_ms);
    const double data_rows_per_sec =
        static_cast<double>(seeded.objects) / (data_st.mean_ms / 1000.0);

    // 2. Recursive ils -r collection subtree walk (uncached RPC every iteration)
    const auto coll_ast = b::select({"COLL_NAME"})
                              .where(b::col("COLL_NAME") == root ||
                                     b::col("COLL_NAME").like(root + "/%"))
                              .build_dendron();
    std::vector<double> coll_walk_ms;
    coll_walk_ms.reserve(static_cast<size_t>(walk_iters));
    uint64_t coll_rpcs_per_query = 0;
    for (int it = 0; it < walk_iters; ++it) {
        CatalogStore::reset_caches();
        store.reset_rpc_count();
        const auto t0 = std::chrono::steady_clock::now();
        ResultSet rs;
        require_ok(store.execute_dendron_query_to_resultset(coll_ast, rs), "ils -r coll query");
        const auto t1 = std::chrono::steady_clock::now();
        const uint64_t rpcs = store.rpc_count();
        require_cond(rpcs == 1u, "ils -r coll walk must be 1 RPC, got " + std::to_string(rpcs));
        require_cond(rs.row_count() == seeded.collections, "ils -r coll row count mismatch");
        coll_rpcs_per_query = rpcs;
        coll_walk_ms.push_back(std::chrono::duration<double, std::milli>(t1 - t0).count());
    }
    const LatencyStats coll_st = compute_stats(coll_walk_ms);

    // 3. Batched irm -rf subtree delete
    CatalogStore::reset_caches();
    store.reset_rpc_count();
    size_t del_objs = 0;
    size_t del_colls = 0;
    const auto del_t0 = std::chrono::steady_clock::now();
    require_ok(store.delete_collection_subtree_batched(root, &del_objs, &del_colls),
               "delete_collection_subtree_batched");
    const auto del_t1 = std::chrono::steady_clock::now();
    const uint64_t del_rpcs = store.rpc_count();
    const double del_ms = std::chrono::duration<double, std::milli>(del_t1 - del_t0).count();

    require_cond(del_objs == seeded.objects, "deleted objects count mismatch");
    require_cond(del_colls == seeded.collections, "deleted collections count mismatch");
    require_cond(store.get_client()->get_prefix_entries(1, "idx:DataObject:pn:" + root + "/").empty(),
                 "DataObject pn index must be empty after batched delete");
    require_cond(store.get_client()->get_prefix_entries(1, "idx:Collection:path:" + root).empty(),
                 "Collection path index must be empty after batched delete");

    morphekvg::PropertyQuery pq;
    pq.attr = "bench_metric";
    pq.op = morphekvg::PropertyOp::Between;
    pq.num_min = -1.0;
    pq.num_max = 100000.0;
    require_cond(store.get_client()
                     ->scan_property_index(1, avu_property_scope(EntityType::DataObject), pq, 10)
                     .empty(),
                 "PropertyIndex must have zero leaks after batched delete");

    const double del_objs_per_sec = static_cast<double>(del_objs) / (del_ms / 1000.0);
    const size_t naive_object_rpcs = seeded.objects + seeded.collections;
    const double rpc_reduction =
        static_cast<double>(naive_object_rpcs) / static_cast<double>(std::max<uint64_t>(del_rpcs, 1));

    std::cout << std::fixed << std::setprecision(3);
    std::cout << "\n[SUBTREE SCALE: " << seeded.objects << " objects, " << seeded.collections
              << " colls, " << seeded.replicas << " replicas, " << seeded.avus
              << " AVUs] (seed=" << seed_ms << " ms)\n";
    std::cout << "  ils -r (data objects):  median=" << data_st.median_ms
              << " ms | mean=" << data_st.mean_ms << " ms | p95=" << data_st.p95_ms
              << " ms | throughput=" << std::setprecision(1) << data_rows_per_sec
              << " rows/s | RPCs=" << data_rpcs_per_query << "\n";
    std::cout << std::setprecision(3);
    std::cout << "  ils -r (collections):   median=" << coll_st.median_ms
              << " ms | mean=" << coll_st.mean_ms << " ms | p95=" << coll_st.p95_ms
              << " ms | RPCs=" << coll_rpcs_per_query << "\n";
    std::cout << "  irm -rf (batched del):  total=" << del_ms << " ms | throughput="
              << std::setprecision(1) << del_objs_per_sec << " objs/s | RPCs=" << del_rpcs
              << " (vs " << naive_object_rpcs << " naive 1-RPC/item = " << std::setprecision(1)
              << rpc_reduction << "x fewer RPCs)\n";
}

void bench_property_index_avu_scans(int num_avus, int query_iters) {
    MorphekvgServerProcess server;
    server.start(1, 4);

    CatalogConfig cfg;
    cfg.endpoints = {server.endpoint()};
    cfg.local_cluster_id = 1;
    cfg.local_zone_name = "tempZone";

    CatalogStore store(std::move(cfg));
    require_ok(store.connect(), "CatalogStore::connect");
    require_ok(store.initialize_catalog(), "CatalogStore::initialize_catalog");

    const std::string coll_path = "/tempZone/home/rods/avu_bench";
    collection col;
    col.name = coll_path;
    col.owner_name = "rods";
    coll_id_t cid = 0;
    require_ok(store.register_collection(col, cid), "register avu_bench collection");

    // Seed `num_avus` objects each with numeric temperature (-200.5 .. +798.5) and unit ("C" / "K")
    for (int i = 0; i < num_avus; ++i) {
        data_object d;
        d.name = "sample_" + std::to_string(i) + ".dat";
        d.coll_name = coll_path;
        d.owner_name = "rods";
        d.size = static_cast<uint64_t>(512 + i);
        data_id_t did = 0;
        require_ok(store.register_data_object(d, did, nullptr, /*skip_existence_check=*/true),
                   "register AVU sample object");

        avu a;
        a.attribute = "temperature";
        const double temp = static_cast<double>(i - 200) + 0.5;
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%.1f", temp);
        a.value = buf;
        a.units = (i % 10 == 0) ? "C" : "K";
        require_ok(store.add_avu_metadata("-d", coll_path + "/" + d.name, a),
                   "add numeric AVU");
    }

    auto run_avu_query = [&](const char* label,
                             const dendron::AstModule& ast,
                             size_t expected_rows) {
        // Warmup
        for (int w = 0; w < 3; ++w) {
            CatalogStore::reset_caches();
            ResultSet rs;
            require_ok(store.execute_dendron_query_to_resultset(ast, rs), label);
            require_cond(rs.row_count() == expected_rows,
                         std::string(label) + " warmup expected " + std::to_string(expected_rows) +
                             ", got " + std::to_string(rs.row_count()));
        }

        std::vector<double> samples_ms;
        samples_ms.reserve(static_cast<size_t>(query_iters));
        uint64_t rpcs_seen = 0;
        for (int it = 0; it < query_iters; ++it) {
            CatalogStore::reset_caches();
            store.reset_rpc_count();
            const auto t0 = std::chrono::steady_clock::now();
            ResultSet rs;
            require_ok(store.execute_dendron_query_to_resultset(ast, rs), label);
            const auto t1 = std::chrono::steady_clock::now();
            rpcs_seen = store.rpc_count();
            require_cond(rpcs_seen == 1u,
                         std::string(label) + " must be 1 RPC, got " + std::to_string(rpcs_seen));
            require_cond(rs.row_count() == expected_rows, std::string(label) + " row count mismatch");
            samples_ms.push_back(std::chrono::duration<double, std::milli>(t1 - t0).count());
        }
        const LatencyStats st = compute_stats(samples_ms);
        const double qps = 1000.0 / std::max(st.mean_ms, 1e-6);
        std::cout << std::fixed << std::setprecision(3);
        std::cout << "  " << std::left << std::setw(28) << label << std::right
                  << " rows=" << std::setw(4) << expected_rows
                  << " | median=" << st.median_ms << " ms | mean=" << st.mean_ms
                  << " ms | p95=" << st.p95_ms << " ms | " << std::setprecision(1) << qps
                  << " q/s | RPCs=" << rpcs_seen << "\n";
    };

    std::cout << "\n[PROPERTY INDEX AVU SCANS: " << num_avus << " AVUs (" << query_iters
              << " uncached iters each)]\n";

    // temperature BETWEEN 100.0 AND 199.9 -> i - 200 + 0.5 in [100.0, 199.9] -> i in [300..399] = 100 rows
    const auto between_ast =
        b::select({"DATA_NAME"})
            .where(b::col("META_DATA_ATTR_NAME") == "temperature" &&
                   b::col("META_DATA_ATTR_VALUE").between("100.0", "199.9"))
            .build_dendron();
    run_avu_query("Numeric BETWEEN [100,199.9]", between_ast, 100u);

    // temperature > 750.0 -> i - 200 + 0.5 > 750.0 -> i in [950..999] = 50 rows
    const auto gt_ast = b::select({"DATA_NAME"})
                            .where(b::col("META_DATA_ATTR_NAME") == "temperature" &&
                                   b::col("META_DATA_ATTR_VALUE") > "750.0")
                            .build_dendron();
    run_avu_query("Numeric GT (> 750.0)", gt_ast, 50u);

    // units = 'C' -> i % 10 == 0 -> 100 rows
    const auto unit_ast = b::select({"DATA_NAME"})
                              .where(b::col("META_DATA_ATTR_NAME") == "temperature" &&
                                     b::col("META_DATA_ATTR_UNITS") == "C")
                              .build_dendron();
    run_avu_query("Unit EQ (units = 'C')", unit_ast, static_cast<size_t>(num_avus / 10));
}

void bench_z3_unsat_short_circuit(int iterations) {
    MorphekvgServerProcess server;
    server.start(1, 4);

    CatalogConfig cfg;
    cfg.endpoints = {server.endpoint()};
    cfg.local_cluster_id = 1;
    cfg.local_zone_name = "tempZone";

    CatalogStore store(std::move(cfg));
    require_ok(store.connect(), "CatalogStore::connect");
    require_ok(store.initialize_catalog(), "CatalogStore::initialize_catalog");

    const auto unsat_ast =
        b::select({"DATA_NAME"})
            .where(b::col("DATA_SIZE") > "1000" && b::col("DATA_SIZE") < "500")
            .build_dendron();

    gq2::options opts{};
    opts.admin_mode = true;
    opts.user_name = "rods";
    opts.user_zone = "tempZone";

    // Warmup
    for (int w = 0; w < 5; ++w) {
        CatalogStore::reset_caches();
        morphe::Buffer out_buf;
        require_ok(store.execute_dendron_query(unsat_ast, &opts, out_buf), "Z3 warmup");
    }

    std::vector<double> samples_ms;
    samples_ms.reserve(static_cast<size_t>(iterations));
    store.reset_rpc_count();

    for (int it = 0; it < iterations; ++it) {
        CatalogStore::reset_caches();
        morphe::Buffer out_buf;
        const auto t0 = std::chrono::steady_clock::now();
        require_ok(store.execute_dendron_query(unsat_ast, &opts, out_buf), "Z3 UNSAT query");
        const auto t1 = std::chrono::steady_clock::now();
        ResultSet rs;
        rs.bind_buffer(std::move(out_buf));
        require_cond(rs.row_count() == 0u, "Z3 UNSAT query must return 0 rows");
        samples_ms.push_back(std::chrono::duration<double, std::milli>(t1 - t0).count());
    }

    const uint64_t total_rpcs = store.rpc_count();
    require_cond(total_rpcs == 0u,
                 "Z3 UNSAT short-circuit must emit 0 RPCs, got " + std::to_string(total_rpcs));

    const LatencyStats st = compute_stats(samples_ms);
    const double mean_us = st.mean_ms * 1000.0;
    const double median_us = st.median_ms * 1000.0;
    const double p95_us = st.p95_ms * 1000.0;
    const double qps = 1e6 / std::max(mean_us, 1e-6);

    std::cout << "\n[Z3 UNSAT SHORT-CIRCUIT: DATA_SIZE > 1000 AND DATA_SIZE < 500 ("
              << iterations << " uncached iters)]\n";
    std::cout << std::fixed << std::setprecision(2);
    std::cout << "  Z3 UNSAT proof:         median=" << median_us << " us | mean=" << mean_us
              << " us | p95=" << p95_us << " us | " << std::setprecision(1) << qps
              << " q/s | total RPCs=" << total_rpcs << "\n";
}

void bench_zero_copy_plugin_vs_json(int num_objects, int rounds, int batch_iters) {
    MorphekvgServerProcess server;
    server.start(1, 4);

    const char* prev_env = std::getenv("IRODS_MORPHEKVG_ENDPOINTS");
    const bool had_prev = (prev_env != nullptr);
    const std::string prev_val = had_prev ? prev_env : "";
    require_cond(::setenv("IRODS_MORPHEKVG_ENDPOINTS", server.endpoint().c_str(), 1) == 0,
                 "setenv IRODS_MORPHEKVG_ENDPOINTS");

    auto restore_env = [&]() {
        if (had_prev) {
            (void)::setenv("IRODS_MORPHEKVG_ENDPOINTS", prev_val.c_str(), 1);
        } else {
            (void)::unsetenv("IRODS_MORPHEKVG_ENDPOINTS");
        }
    };

    void* handle = ::dlopen(MORPHEKVG_PLUGIN_SO, RTLD_NOW | RTLD_GLOBAL);
    if (handle == nullptr) {
        const char* err = ::dlerror();
        restore_env();
        throw std::runtime_error(std::string("dlopen failed: ") + (err ? err : "unknown"));
    }

    using factory_t = irods::database* (*)(const std::string&, const std::string&);
    auto* factory = reinterpret_cast<factory_t>(::dlsym(handle, "plugin_factory"));
    if (factory == nullptr) {
        ::dlclose(handle);
        restore_env();
        throw std::runtime_error("dlsym(plugin_factory) failed");
    }

    irods::database* plugin = factory("morphekvg_bench_inst", "morphekvg_bench_ctx");
    auto cleanup_plugin = [&]() {
        if (plugin != nullptr) {
            (void)plugin->stop_operation();
            delete plugin;
            plugin = nullptr;
        }
        ::dlclose(handle);
        restore_env();
    };

    try {
        require_ok(plugin->start_operation(), "plugin start_operation");
        irods::first_class_object_ptr fco;
        require_ok(plugin->call(nullptr, irods::DATABASE_OP_INITIALIZE_CATALOG, fco),
                   "INITIALIZE_CATALOG");

        collInfo_t ci{};
        std::strncpy(ci.collName, "/tempZone/home/rods/zc_bench", MAX_NAME_LEN - 1);
        std::strncpy(ci.collOwnerName, "rods", NAME_LEN - 1);
        std::strncpy(ci.collOwnerZone, "tempZone", NAME_LEN - 1);
        require_ok(plugin->call(nullptr, irods::DATABASE_OP_REG_COLL, fco, &ci), "REG_COLL");

        for (int i = 0; i < num_objects; ++i) {
            dataObjInfo_t di{};
            const std::string path =
                "/tempZone/home/rods/zc_bench/file_" + std::to_string(1000 + i) + ".dat";
            std::strncpy(di.objPath, path.c_str(), MAX_NAME_LEN - 1);
            std::strncpy(di.dataType, "generic", NAME_LEN - 1);
            std::strncpy(di.rescName, "demoResc", NAME_LEN - 1);
            std::strncpy(di.rescHier, "demoResc", NAME_LEN - 1);
            std::strncpy(di.filePath, ("/vault" + path).c_str(), MAX_NAME_LEN - 1);
            std::strncpy(di.dataOwnerName, "rods", NAME_LEN - 1);
            std::strncpy(di.dataOwnerZone, "tempZone", NAME_LEN - 1);
            di.dataSize = static_cast<rodsLong_t>(1024 * (i + 1));
            di.replNum = 0;
            di.replStatus = 1;
            require_ok(plugin->call(nullptr, irods::DATABASE_OP_REG_DATA_OBJ, fco, &di),
                       "REG_DATA_OBJ");
        }

        const std::string q = "SELECT DATA_NAME, DATA_SIZE, COLL_NAME ORDER BY DATA_NAME ASC";
        gq2::driver drv;
        require_cond(drv.parse(q) == 0, "parse GenQuery2");
        const gq2::statement stmt{drv.select};
        const auto ast_res = gq2::to_dendron_ast(stmt);
        require_cond(ast_res.ok(), "lower to Dendron AST");

        gq2::options opts{};
        opts.admin_mode = true;
        opts.user_name = "rods";
        opts.user_zone = "tempZone";

        const dendron::AstModule* ast_ptr = &ast_res.value();
        const gq2::statement* stmt_ptr = &stmt;
        const gq2::options* opts_ptr = &opts;

        // Exact cell-by-cell parity check
        {
            morphe::Buffer buf;
            require_ok(plugin->call(nullptr,
                                    irods::DATABASE_OP_EXECUTE_DENDRON_AST,
                                    fco,
                                    ast_ptr,
                                    opts_ptr,
                                    &buf),
                       "parity EXECUTE_DENDRON_AST");
            ResultSet rs;
            rs.bind_buffer(std::move(buf));
            require_cond(rs.row_count() == static_cast<size_t>(num_objects),
                         "AST parity row count");

            char* raw = nullptr;
            require_ok(plugin->call(nullptr,
                                    irods::DATABASE_OP_EXECUTE_GENQUERY2,
                                    fco,
                                    stmt_ptr,
                                    opts_ptr,
                                    &raw),
                       "parity EXECUTE_GENQUERY2");
            require_cond(raw != nullptr, "JSON raw non-null");
            const auto parsed = nlohmann::json::parse(raw);
            std::free(raw);
            require_cond(parsed.size() == static_cast<size_t>(num_objects),
                         "JSON parity row count");

            for (int i = 0; i < num_objects; ++i) {
                for (size_t c = 0; c < 3; ++c) {
                    require_cond(rs.get_field(static_cast<size_t>(i), c) ==
                                     parsed[static_cast<size_t>(i)][c].get<std::string>(),
                                 "cell parity mismatch at row " + std::to_string(i));
                }
            }
        }

        // Interleaved rounds
        std::vector<double> ast_per_q_ms;
        std::vector<double> json_per_q_ms;
        ast_per_q_ms.reserve(static_cast<size_t>(rounds * batch_iters));
        json_per_q_ms.reserve(static_cast<size_t>(rounds * batch_iters));

        double ast_total_ms = 0.0;
        double json_total_ms = 0.0;
        size_t ast_cells = 0;
        size_t json_cells = 0;

        for (int r = 0; r < rounds; ++r) {
            for (int it = 0; it < batch_iters; ++it) {
                const auto t0 = std::chrono::steady_clock::now();
                morphe::Buffer out_buf;
                require_ok(plugin->call(nullptr,
                                        irods::DATABASE_OP_EXECUTE_DENDRON_AST,
                                        fco,
                                        ast_ptr,
                                        opts_ptr,
                                        &out_buf),
                           "bench EXECUTE_DENDRON_AST");
                ResultSet rs;
                rs.bind_buffer(std::move(out_buf));
                for (size_t row = 0; row < rs.row_count(); ++row) {
                    ast_cells += (rs.get_field(row, 0).size() > 0 ? 1u : 0u);
                    ast_cells += (rs.get_field(row, 1).size() > 0 ? 1u : 0u);
                    ast_cells += (rs.get_field(row, 2).size() > 0 ? 1u : 0u);
                }
                const auto t1 = std::chrono::steady_clock::now();
                const double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
                ast_total_ms += ms;
                ast_per_q_ms.push_back(ms);
            }

            for (int it = 0; it < batch_iters; ++it) {
                const auto t0 = std::chrono::steady_clock::now();
                char* raw = nullptr;
                require_ok(plugin->call(nullptr,
                                        irods::DATABASE_OP_EXECUTE_GENQUERY2,
                                        fco,
                                        stmt_ptr,
                                        opts_ptr,
                                        &raw),
                           "bench EXECUTE_GENQUERY2");
                const auto parsed = nlohmann::json::parse(raw);
                std::free(raw);
                for (const auto& row : parsed) {
                    json_cells += (row[0].get_ref<const std::string&>().size() > 0 ? 1u : 0u);
                    json_cells += (row[1].get_ref<const std::string&>().size() > 0 ? 1u : 0u);
                    json_cells += (row[2].get_ref<const std::string&>().size() > 0 ? 1u : 0u);
                }
                const auto t1 = std::chrono::steady_clock::now();
                const double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
                json_total_ms += ms;
                json_per_q_ms.push_back(ms);
            }
        }

        const size_t expected_cells = static_cast<size_t>(rounds) *
                                      static_cast<size_t>(batch_iters) *
                                      static_cast<size_t>(num_objects) * 3u;
        require_cond(ast_cells == expected_cells && json_cells == expected_cells,
                     "cell scan checksum mismatch");

        const LatencyStats ast_st = compute_stats(ast_per_q_ms);
        const LatencyStats json_st = compute_stats(json_per_q_ms);
        const double speedup = json_total_ms / std::max(ast_total_ms, 1e-6);
        const double ast_rows_per_sec =
            static_cast<double>(rounds * batch_iters * num_objects) / (ast_total_ms / 1000.0);
        const double json_rows_per_sec =
            static_cast<double>(rounds * batch_iters * num_objects) / (json_total_ms / 1000.0);

        std::cout << "\n[ZERO-COPY PLUGIN DISPATCH: " << (rounds * batch_iters) << "x "
                  << num_objects << "-row queries (exact cell parity VERIFIED)]\n";
        std::cout << std::fixed << std::setprecision(3);
        std::cout << "  DATABASE_OP_EXECUTE_DENDRON_AST (morphe::Buffer): total=" << ast_total_ms
                  << " ms | median=" << ast_st.median_ms << " ms | mean=" << ast_st.mean_ms
                  << " ms | " << std::setprecision(0) << ast_rows_per_sec << " rows/s\n";
        std::cout << std::setprecision(3);
        std::cout << "  DATABASE_OP_EXECUTE_GENQUERY2   (JSON str+parse): total=" << json_total_ms
                  << " ms | median=" << json_st.median_ms << " ms | mean=" << json_st.mean_ms
                  << " ms | " << std::setprecision(0) << json_rows_per_sec << " rows/s\n";
        std::cout << std::setprecision(2);
        std::cout << "  Zero-copy speedup ratio: " << speedup << "x\n";
    } catch (...) {
        cleanup_plugin();
        throw;
    }

    cleanup_plugin();
}

} // namespace

int main() {
    try {
        std::cout << "========================================================================\n";
        std::cout << "MorpheKVG + Dendron Real-Server Microbenchmark Suite\n";
        std::cout << "Server Binary: " << MORPHEKVG_SERVER_BIN << "\n";
        std::cout << "Plugin Library: " << MORPHEKVG_PLUGIN_SO << "\n";
        std::cout << "========================================================================\n";

        // 1 & 2: ils -r & irm -rf at 200 objects (4 dirs x 5 leaves x 10 objs = 200 objs, 25 colls)
        bench_subtree_and_batch_delete(/*dir_count=*/4, /*leaf_per_dir=*/5, /*objs_per_leaf=*/10,
                                       /*walk_iters=*/20);

        // 1 & 2: ils -r & irm -rf at 1,000 objects (10 dirs x 5 leaves x 20 objs = 1,000 objs, 61 colls)
        bench_subtree_and_batch_delete(/*dir_count=*/10, /*leaf_per_dir=*/5, /*objs_per_leaf=*/20,
                                       /*walk_iters=*/20);

        // 3: PropertyIndex AVU numeric range (BETWEEN / >) & unit (=) scans over 1,000 AVUs
        bench_property_index_avu_scans(/*num_avus=*/1000, /*query_iters=*/25);

        // 4: Z3 UNSAT short-circuit over 500 iterations (0 RPCs)
        bench_z3_unsat_short_circuit(/*iterations=*/500);

        // 5: Zero-copy DATABASE_OP_EXECUTE_DENDRON_AST vs DATABASE_OP_EXECUTE_GENQUERY2 (JSON)
        bench_zero_copy_plugin_vs_json(/*num_objects=*/300, /*rounds=*/20, /*batch_iters=*/10);

        std::cout << "\nAll MorpheKVG real-server microbenchmarks PASSED with 100% invariant parity.\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "[FATAL] Benchmark failed: " << e.what() << "\n";
        return 1;
    }
}
