#pragma once

#include "platform.h"
#include <common/odbc_common.h>
#include <vector>
#include <set>
#include <memory>
#include <functional>  // For std::function
#include <utils/Logger.h>
#include <odbc/iodbc_api.h>
#include <odbc/odbc_error.h>
#include <odbc/odbc_string_utils.h>

namespace mssql {
using namespace std;

// Forward declarations
class ConnectionHandles;

// Interface for all ODBC handles
class IOdbcHandle {
 public:
  virtual ~IOdbcHandle() = default;

  // Core handle operations - note the default implementation parameter value
  virtual bool alloc(SQLHANDLE parent = SQL_NULL_HANDLE) = 0;
  virtual void free() = 0;
  virtual void read_errors(shared_ptr<IOdbcApi> odbcApiPtr,
                           shared_ptr<vector<shared_ptr<OdbcError>>>& errors) const = 0;

  // Get underlying handle
  virtual SQLHANDLE get_handle() const = 0;
};

// Specialized handle interfaces - these must not add any new pure virtual methods
class IOdbcEnvironmentHandle : public IOdbcHandle {};
class IOdbcConnectionHandle : public IOdbcHandle {};
class IOdbcStatementHandle : public IOdbcHandle {};
class IOdbcDescriptorHandle : public IOdbcHandle {};

// Concrete implementation of ODBC handles. Allocated and freed through the IOdbcApi it is
// given, so a fake driver hands out (and sees the release of) every handle.
template <SQLSMALLINT HandleType, typename InterfaceType>
class OdbcHandleImpl : public InterfaceType {
 public:
  explicit OdbcHandleImpl(shared_ptr<IOdbcApi> odbcApi)
      : handle_(SQL_NULL_HANDLE), odbcApi_(std::move(odbcApi)) {}

  ~OdbcHandleImpl() override {
    free();
  }

  // Make sure the parameter name here exactly matches the interface
  bool alloc(SQLHANDLE parent = SQL_NULL_HANDLE) override {
    free();
    SQLRETURN ret = odbcApi_->SQLAllocHandle(HandleType, parent, &handle_);
    return SQL_SUCCEEDED(ret);
  }

  void free() override {
    if (handle_ != SQL_NULL_HANDLE) {
      odbcApi_->SQLFreeHandle(HandleType, handle_);
      handle_ = SQL_NULL_HANDLE;
    }
  }

  void read_errors(shared_ptr<IOdbcApi> odbcApiPtr,
                   shared_ptr<vector<shared_ptr<OdbcError>>>& errors) const override {
    SQL_LOG_TRACE_STREAM("read_errors called - Handle: " << handle_
                                                         << " HandleType: " << HandleType);
    SQLSMALLINT msg_len = 0;
    SQLRETURN rc2;
    SQLINTEGER native_error = 0;
    std::vector<SQLWCHAR> msg;
    msg.reserve(10 * 1024);
    msg.resize(10 * 1024);
    vector<SQLWCHAR> sql_state;
    sql_state.reserve(6);
    sql_state.resize(6);
    set<string> received;
    int severity = 0;
    SQLSMALLINT serverName_len = 0;
    vector<SQLWCHAR> serverName;
    serverName.reserve(SQL_MAX_SQLSERVERNAME);
    serverName.resize(SQL_MAX_SQLSERVERNAME);
    SQLSMALLINT procName_len = 0;
    std::vector<SQLWCHAR> procName;
    procName.reserve(128);
    procName.resize(128);
    unsigned int lineNumber = 0;
    // Get the status records.
    SQLSMALLINT i = 1;
    errors->clear();
    SQL_LOG_TRACE("Starting to read diagnostic records");
    while ((rc2 = odbcApiPtr->SQLGetDiagRecW(HandleType,
                                             handle_,
                                             i,
                                             sql_state.data(),
                                             &native_error,
                                             msg.data(),
                                             static_cast<SQLSMALLINT>(msg.size()),
                                             &msg_len)) != SQL_NO_DATA) {
      SQL_LOG_TRACE_STREAM("SQLGetDiagRecW returned: " << rc2 << " for record: " << i);
      if (rc2 < 0) {
        SQL_LOG_ERROR_STREAM("SQLGetDiagRecW failed with return code: " << rc2);
        break;
      }
      // `SQLGetDiagRecW` reports the number of characters **available**, not the number
      // written, so a message longer than the buffer has already been cut. Ask again for
      // the same record with a buffer that fits: a PRINT of a generated statement runs
      // past 10240 routinely -- `print cast(substring(@sql, 1, 16000) as ntext)` is the
      // documented way around PRINT's own 4000/8000 limit -- and a statement 5761
      // characters shorter than it should be still looks like a statement.
      //
      // `msg_len` is a SQLSMALLINT, so the ODBC API caps one record at 32767 characters
      // whatever we do here; the buffer is grown no further than that.
      if (msg_len > 0 && static_cast<size_t>(msg_len) >= msg.size()) {
        constexpr size_t max_diag_chars = 32767;
        msg.assign(min(static_cast<size_t>(msg_len) + 1, max_diag_chars), 0);
        rc2 = odbcApiPtr->SQLGetDiagRecW(HandleType,
                                         handle_,
                                         i,
                                         sql_state.data(),
                                         &native_error,
                                         msg.data(),
                                         static_cast<SQLSMALLINT>(msg.size()),
                                         &msg_len);
        if (rc2 < 0) {
          SQL_LOG_ERROR_STREAM("SQLGetDiagRecW failed on retry with return code: " << rc2);
          break;
        }
      }
      auto c_msg = odbcstr::trim(msg, msg_len);
      auto c_state = odbcstr::swcvec2str(sql_state, sql_state.size());
      const auto m = string(c_msg);
      SQL_LOG_TRACE_STREAM("Diagnostic record " << i << " - State: " << c_state << " Native Error: "
                                                << native_error << " Message: " << c_msg);

      // Get severity
      SQLRETURN rc_severity = odbcApiPtr->SQLGetDiagField(
          HandleType, handle_, i, SQL_DIAG_SS_SEVERITY, &severity, SQL_IS_INTEGER, nullptr);
      SQL_LOG_TRACE_STREAM("SQLGetDiagField(SQL_DIAG_SS_SEVERITY) returned: "
                           << rc_severity << " Severity: " << severity);

      // Get server name
      SQLRETURN rc_server = odbcApiPtr->SQLGetDiagField(
          HandleType,
          handle_,
          i,
          SQL_DIAG_SS_SRVNAME,
          serverName.data(),
          static_cast<SQLSMALLINT>(
              std::min(serverName.capacity(), static_cast<size_t>(SQL_MAX_SQLSERVERNAME))),
          &serverName_len);
      const string c_serverName = odbcstr::trim(serverName, serverName_len);
      SQL_LOG_TRACE_STREAM("SQLGetDiagField(SQL_DIAG_SS_SRVNAME) returned: "
                           << rc_server << " Server: " << c_serverName);

      // Get procedure name
      SQLRETURN rc_proc = odbcApiPtr->SQLGetDiagField(HandleType,
                                                      handle_,
                                                      i,
                                                      SQL_DIAG_SS_PROCNAME,
                                                      procName.data(),
                                                      procName.capacity(),
                                                      &procName_len);
      const string c_procName = odbcstr::trim(procName, procName_len);
      SQL_LOG_TRACE_STREAM("SQLGetDiagField(SQL_DIAG_SS_PROCNAME) returned: "
                           << rc_proc << " Procedure: " << c_procName);

      // Get line number
      SQLRETURN rc_line = odbcApiPtr->SQLGetDiagField(
          HandleType, handle_, i, SQL_DIAG_SS_LINE, &lineNumber, SQL_IS_UINTEGER, nullptr);
      SQL_LOG_TRACE_STREAM(
          "SQLGetDiagField(SQL_DIAG_SS_LINE) returned: " << rc_line << " Line: " << lineNumber);
      if (received.find(m) == received.end()) {
        const auto last = make_shared<OdbcError>(c_state.c_str(),
                                                 c_msg.c_str(),
                                                 native_error,
                                                 severity,
                                                 c_serverName.c_str(),
                                                 c_procName.c_str(),
                                                 lineNumber);
        last->log();
        errors->push_back(last);
        received.insert(m);
        SQL_LOG_TRACE_STREAM("Added error to collection - Total errors: " << errors->size());
      } else {
        SQL_LOG_TRACE_STREAM("Skipping duplicate error message: " << m);
      }
      i++;
    }
    SQL_LOG_TRACE_STREAM("Finished reading errors - Total unique errors found: " << errors->size());
  }

  SQLHANDLE get_handle() const override {
    return handle_;
  }

 protected:
  SQLHANDLE handle_;
  shared_ptr<IOdbcApi> odbcApi_;

 private:
  // Prevent copying
  OdbcHandleImpl(const OdbcHandleImpl&) = delete;
  OdbcHandleImpl& operator=(const OdbcHandleImpl&) = delete;
};

// Type definitions for concrete implementations
using OdbcEnvironmentHandleImpl = OdbcHandleImpl<SQL_HANDLE_ENV, IOdbcEnvironmentHandle>;
using OdbcConnectionHandleImpl = OdbcHandleImpl<SQL_HANDLE_DBC, IOdbcConnectionHandle>;
using OdbcStatementHandleImpl = OdbcHandleImpl<SQL_HANDLE_STMT, IOdbcStatementHandle>;
using OdbcDescriptorHandleImpl = OdbcHandleImpl<SQL_HANDLE_DESC, IOdbcDescriptorHandle>;

// Define factory function types using std::function; each is given the api the handle
// will be allocated and freed through
using EnvironmentHandleFactory =
    std::function<shared_ptr<IOdbcEnvironmentHandle>(shared_ptr<IOdbcApi>)>;
using ConnectionHandleFactory =
    std::function<shared_ptr<IOdbcConnectionHandle>(shared_ptr<IOdbcApi>)>;
using StatementHandleFactory =
    std::function<shared_ptr<IOdbcStatementHandle>(shared_ptr<IOdbcApi>)>;
using DescriptorHandleFactory =
    std::function<shared_ptr<IOdbcDescriptorHandle>(shared_ptr<IOdbcApi>)>;

// Declare factory functions as extern variables
extern EnvironmentHandleFactory create_environment_handle;
extern ConnectionHandleFactory create_connection_handle;
extern StatementHandleFactory create_statement_handle;
extern DescriptorHandleFactory create_descriptor_handle;

// Updated ConnectionHandles class

}  // namespace mssql