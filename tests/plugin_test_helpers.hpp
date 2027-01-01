#pragma once

#include "morphekvg_test_fixture.hpp"

#include "irods/atomic_apply_database_operations.hpp"
#include "irods/authenticate.h"
#include "irods/genquery2_builder.hpp"
#include "irods/genquery2_dendron_dialect.hpp"
#include "irods/irods_database_constants.hpp"
#include "irods/irods_database_plugin.hpp"
#include "irods/logical_quota_utilities.hpp"
#include "irods/morphekvg/catalog_models.hpp"
#include "irods/objInfo.h"
#include "irods/private/genquery2_driver.hpp"
#include "irods/private/genquery2_sql.hpp"
#include "irods/rcMisc.h"
#include "irods/rodsErrorTable.h"
#include "irods/rodsUser.h"
#include "irods/ruleExecSubmit.h"
#include "irods/specificQuery.h"

#include <dendron/ast.hpp>
#include <morphe/morphe.hpp>
#include <nlohmann/json.hpp>

#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

namespace irods::morphekvg_test {

/// Extended plugin fixture providing typed helpers over real dlopen'd `libmorphekvg.so`
/// and a real ephemeral `morphekvg_server`.
class MorphekvgPluginTestBase : public MorphekvgPluginFixture {
protected:
    void SetUp() override {
        MorphekvgPluginFixture::SetUp();
        ASSERT_TRUE(plugin_->start_operation().ok());
        ASSERT_TRUE(call_op(irods::DATABASE_OP_INITIALIZE_CATALOG).ok());
    }

    static rsComm_t make_comm(const std::string& user,
                              const std::string& zone,
                              int auth_flag) {
        rsComm_t comm{};
        std::strncpy(comm.clientUser.userName, user.c_str(), NAME_LEN - 1);
        std::strncpy(comm.clientUser.rodsZone, zone.c_str(), NAME_LEN - 1);
        comm.clientUser.authInfo.authFlag = auth_flag;
        std::strncpy(comm.proxyUser.userName, user.c_str(), NAME_LEN - 1);
        std::strncpy(comm.proxyUser.rodsZone, zone.c_str(), NAME_LEN - 1);
        comm.proxyUser.authInfo.authFlag = auth_flag;
        std::strncpy(comm.clientAddr, "127.0.0.1", NAME_LEN - 1);
        return comm;
    }

    static rsComm_t make_admin_comm(const std::string& user = "rods",
                                    const std::string& zone = "tempZone") {
        return make_comm(user, zone, LOCAL_PRIV_USER_AUTH);
    }

    static rsComm_t make_user_comm(const std::string& user,
                                   const std::string& zone = "tempZone") {
        return make_comm(user, zone, LOCAL_USER_AUTH);
    }

    static rsComm_t make_remote_admin_comm(const std::string& user,
                                           const std::string& zone) {
        return make_comm(user, zone, REMOTE_PRIV_USER_AUTH);
    }

    template <typename... Args>
    irods::error call_op_comm(rsComm_t* comm, const std::string& op_name, Args... args) {
        irods::first_class_object_ptr fco;
        return plugin_->call(comm, op_name, fco, args...);
    }

    template <typename... Args>
    irods::error call_op(const std::string& op_name, Args... args) {
        return call_op_comm(nullptr, op_name, args...);
    }

    irods::error register_collection(const std::string& path,
                                     const std::string& owner = "rods",
                                     irods::morphekvg_catalog::coll_id_t* out_id = nullptr,
                                     rsComm_t* comm = nullptr) {
        collInfo_t ci{};
        std::strncpy(ci.collName, path.c_str(), MAX_NAME_LEN - 1);
        std::strncpy(ci.collOwnerName, owner.c_str(), NAME_LEN - 1);
        std::strncpy(ci.collOwnerZone, "tempZone", NAME_LEN - 1);
        auto err = call_op_comm(comm, irods::DATABASE_OP_REG_COLL, &ci);
        if (err.ok() && out_id != nullptr) {
            *out_id = static_cast<irods::morphekvg_catalog::coll_id_t>(ci.collId);
        }
        return err;
    }

    irods::error register_data_object(const std::string& full_path,
                                      rodsLong_t size = 1024,
                                      const std::string& resc_name = "demoResc",
                                      const std::string& owner = "rods",
                                      dataObjInfo_t* out_info = nullptr,
                                      rsComm_t* comm = nullptr) {
        dataObjInfo_t info{};
        std::strncpy(info.objPath, full_path.c_str(), MAX_NAME_LEN - 1);
        std::strncpy(info.dataType, "generic", NAME_LEN - 1);
        std::strncpy(info.rescName, resc_name.c_str(), NAME_LEN - 1);
        std::strncpy(info.rescHier, resc_name.c_str(), MAX_NAME_LEN - 1);
        std::strncpy(info.filePath, ("/vault" + full_path).c_str(), MAX_NAME_LEN - 1);
        std::strncpy(info.dataOwnerName, owner.c_str(), NAME_LEN - 1);
        std::strncpy(info.dataOwnerZone, "tempZone", NAME_LEN - 1);
        info.dataSize = size;
        info.replNum = 0;
        info.replStatus = 1;
        auto err = call_op_comm(comm, irods::DATABASE_OP_REG_DATA_OBJ, &info);
        if (out_info != nullptr) {
            *out_info = info;
        }
        return err;
    }

    irods::error register_user(const std::string& name,
                               const std::string& type = "rodsuser",
                               const std::string& zone = "tempZone",
                               int* out_uid = nullptr,
                               rsComm_t* comm = nullptr) {
        userInfo_t ui{};
        std::strncpy(ui.userName, name.c_str(), NAME_LEN - 1);
        std::strncpy(ui.userType, type.c_str(), NAME_LEN - 1);
        std::strncpy(ui.rodsZone, zone.c_str(), NAME_LEN - 1);
        auto err = call_op_comm(comm, irods::DATABASE_OP_REG_USER_RE, &ui);
        if (err.ok() && out_uid != nullptr) {
            *out_uid = ui.sysUid;
        }
        return err;
    }

    irods::error exec_dendron_select(const irods::experimental::genquery2::select& sel,
                                     const irods::experimental::genquery2::options& opts,
                                     irods::morphekvg_catalog::ResultSet& out_rs,
                                     rsComm_t* comm = nullptr) {
        const irods::experimental::genquery2::statement stmt{sel};
        const auto ast_res = irods::experimental::genquery2::to_dendron_ast(stmt);
        if (!ast_res.ok()) {
            return ERROR(SYS_INVALID_INPUT_PARAM, "Failed to lower select to Dendron AST");
        }
        morphe::Buffer buf;
        const dendron::AstModule* ast_ptr = &ast_res.value();
        const irods::experimental::genquery2::options* opts_ptr = &opts;
        morphe::Buffer* buf_ptr = &buf;
        auto err = call_op_comm(comm,
                                irods::DATABASE_OP_EXECUTE_DENDRON_AST,
                                ast_ptr,
                                opts_ptr,
                                buf_ptr);
        if (!err.ok()) {
            return err;
        }
        out_rs.bind_buffer(std::move(buf));
        return SUCCESS();
    }

    irods::error exec_gq2_json(const std::string& gq2_query,
                               const irods::experimental::genquery2::options& opts,
                               nlohmann::json& out_json,
                               rsComm_t* comm = nullptr) {
        irods::experimental::genquery2::driver drv;
        if (drv.parse(gq2_query) != 0) {
            return ERROR(SYS_INVALID_INPUT_PARAM, "Failed to parse GenQuery2: " + gq2_query);
        }
        const irods::experimental::genquery2::statement stmt{drv.select};
        char* raw = nullptr;
        const irods::experimental::genquery2::statement* stmt_ptr = &stmt;
        const irods::experimental::genquery2::options* opts_ptr = &opts;
        auto err = call_op_comm(comm,
                                irods::DATABASE_OP_EXECUTE_GENQUERY2,
                                stmt_ptr,
                                opts_ptr,
                                &raw);
        if (!err.ok()) {
            if (raw != nullptr) std::free(raw);
            return err;
        }
        std::unique_ptr<char, void (*)(void*)> guard(raw, std::free);
        out_json = nlohmann::json::parse(raw != nullptr ? raw : "[]");
        return SUCCESS();
    }

    irods::error exec_gq2_buffer(const std::string& gq2_query,
                                 const irods::experimental::genquery2::options& opts,
                                 irods::morphekvg_catalog::ResultSet& out_rs,
                                 rsComm_t* comm = nullptr) {
        irods::experimental::genquery2::driver drv;
        if (drv.parse(gq2_query) != 0) {
            return ERROR(SYS_INVALID_INPUT_PARAM, "Failed to parse GenQuery2: " + gq2_query);
        }
        const irods::experimental::genquery2::statement stmt{drv.select};
        morphe::Buffer buf;
        const irods::experimental::genquery2::statement* stmt_ptr = &stmt;
        const irods::experimental::genquery2::options* opts_ptr = &opts;
        morphe::Buffer* buf_ptr = &buf;
        auto err = call_op_comm(comm,
                                irods::DATABASE_OP_EXECUTE_GENQUERY2_BUFFER,
                                stmt_ptr,
                                opts_ptr,
                                buf_ptr);
        if (!err.ok()) {
            return err;
        }
        out_rs.bind_buffer(std::move(buf));
        return SUCCESS();
    }
};

} // namespace irods::morphekvg_test
