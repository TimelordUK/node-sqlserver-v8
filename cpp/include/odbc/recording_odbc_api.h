#pragma once

// RecordingOdbcApi: an IOdbcApi that passes every call to another IOdbcApi and writes one JSON
// line per call - arguments, output values, return code, timing and thread - to a trace file.
//
// Turned on by the environment variable MSNODESQLV8_ODBC_TRACE=<directory> (see
// CreateOdbcApi). Each recorder writes its own file, odbc-<pid>-<n>.jsonl: one for the shared
// environment, then one per connection. MSNODESQLV8_ODBC_TRACE_BYTES caps how many bytes of
// any data value are written (default 256).
//
// Handles are written as stable names (env#1, dbc#2, stmt#3, desc#4) rather than pointers, so
// traces from two runs can be compared. Passwords in connection strings are masked; SQL text
// and data values are not. See docs/odbc-trace.md.

#include <odbc/iodbc_api.h>

#include <chrono>
#include <cstdint>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <string>

namespace mssql {

class RecordingOdbcApi : public IOdbcApi {
 public:
  // Writes to the file at path; max_bytes caps each recorded data value.
  RecordingOdbcApi(std::shared_ptr<IOdbcApi> inner, const std::string& path, size_t max_bytes);
  ~RecordingOdbcApi() override;

  // A recorder for a new file in directory (created if needed), or nullptr when the file
  // cannot be opened.
  static std::shared_ptr<IOdbcApi> Create(std::shared_ptr<IOdbcApi> inner,
                                          const std::string& directory,
                                          size_t max_bytes);

  // Masks the values of PWD= and Password= in an ODBC connection string.
  static std::string RedactConnectionString(const std::string& connection_string);

  bool is_open() const;
  const std::string& path() const {
    return path_;
  }

  SQLRETURN SQLAllocHandle(SQLSMALLINT HandleType,
                           SQLHANDLE InputHandle,
                           SQLHANDLE* OutputHandle) override;
  SQLRETURN SQLFreeHandle(SQLSMALLINT HandleType, SQLHANDLE Handle) override;
  SQLRETURN SQLSetEnvAttr(SQLHENV EnvironmentHandle,
                          SQLINTEGER Attribute,
                          SQLPOINTER Value,
                          SQLINTEGER StringLength) override;
  SQLRETURN SQLDisconnect(SQLHDBC ConnectionHandle) override;
  SQLRETURN SQLSetConnectAttr(SQLHDBC ConnectionHandle,
                              SQLINTEGER Attribute,
                              SQLPOINTER Value,
                              SQLINTEGER StringLength) override;
  SQLRETURN SQLDriverConnect(SQLHDBC ConnectionHandle,
                             SQLHWND WindowHandle,
                             SQLWCHAR* InConnectionString,
                             SQLSMALLINT StringLength1,
                             SQLWCHAR* OutConnectionString,
                             SQLSMALLINT BufferLength,
                             SQLSMALLINT* StringLength2Ptr,
                             SQLUSMALLINT DriverCompletion) override;
  SQLRETURN SQLEndTran(SQLSMALLINT HandleType,
                       SQLHANDLE Handle,
                       SQLSMALLINT CompletionType) override;
  SQLRETURN SQLExecDirectW(SQLHSTMT hstmt, SQLWCHAR* szSqlStr, SQLINTEGER TextLength) override;
  SQLRETURN SQLExecute(SQLHSTMT StatementHandle) override;
  SQLRETURN SQLNumResultCols(SQLHSTMT StatementHandle, SQLSMALLINT* ColumnCount) override;
  SQLRETURN SQLPrepareW(SQLHSTMT StatementHandle,
                        SQLWCHAR* StatementText,
                        SQLINTEGER TextLength) override;
  SQLRETURN SQLDescribeColW(SQLHSTMT StatementHandle,
                            SQLUSMALLINT ColumnNumber,
                            SQLWCHAR* ColumnName,
                            SQLSMALLINT BufferLength,
                            SQLSMALLINT* NameLength,
                            SQLSMALLINT* DataType,
                            SQLULEN* ColumnSize,
                            SQLSMALLINT* DecimalDigits,
                            SQLSMALLINT* Nullable) override;
  SQLRETURN SQLFetch(SQLHSTMT StatementHandle) override;
  SQLRETURN SQLGetData(SQLHSTMT StatementHandle,
                       SQLUSMALLINT ColumnNumber,
                       SQLSMALLINT TargetType,
                       SQLPOINTER TargetValue,
                       SQLLEN BufferLength,
                       SQLLEN* StrLen_or_Ind) override;
  SQLRETURN SQLBindParameter(SQLHSTMT hstmt,
                             SQLUSMALLINT ipar,
                             SQLSMALLINT fParamType,
                             SQLSMALLINT fCType,
                             SQLSMALLINT fSqlType,
                             SQLULEN cbColDef,
                             SQLSMALLINT ibScale,
                             SQLPOINTER rgbValue,
                             SQLLEN cbValueMax,
                             SQLLEN* pcbValue) override;
  SQLRETURN SQLFetchScroll(SQLHSTMT StatementHandle,
                           SQLSMALLINT FetchOrientation,
                           SQLLEN FetchOffset) override;
  SQLRETURN SQLSetStmtAttrW(SQLHSTMT StatementHandle,
                            SQLINTEGER Attribute,
                            SQLPOINTER Value,
                            SQLINTEGER StringLength) override;
  SQLRETURN SQLMoreResults(SQLHSTMT StatementHandle) override;
  SQLRETURN SQLGetDiagRecW(SQLSMALLINT HandleType,
                           SQLHANDLE Handle,
                           SQLSMALLINT RecNumber,
                           SQLWCHAR* SQLState,
                           SQLINTEGER* NativeErrorPtr,
                           SQLWCHAR* MessageText,
                           SQLSMALLINT BufferLength,
                           SQLSMALLINT* TextLengthPtr) override;
  SQLRETURN SQLColAttributeW(SQLHSTMT StatementHandle,
                             SQLUSMALLINT ColumnNumber,
                             SQLUSMALLINT FieldIdentifier,
                             SQLPOINTER CharacterAttributePtr,
                             SQLSMALLINT BufferLength,
                             SQLSMALLINT* StringLengthPtr,
                             SQLLEN* NumericAttributePtr) override;
  SQLRETURN SQLGetStmtAttr(SQLHSTMT StatementHandle,
                           SQLINTEGER Attribute,
                           SQLPOINTER Value,
                           SQLINTEGER BufferLength,
                           SQLINTEGER* StringLength) override;
  SQLRETURN SQLSetDescField(SQLHDESC DescriptorHandle,
                            SQLSMALLINT RecNumber,
                            SQLSMALLINT FieldIdentifier,
                            SQLPOINTER Value,
                            SQLINTEGER BufferLength) override;
  SQLRETURN SQLRowCount(SQLHSTMT StatementHandle, SQLLEN* RowCount) override;
  SQLRETURN SQLBindCol(SQLHSTMT StatementHandle,
                       SQLUSMALLINT ColumnNumber,
                       SQLSMALLINT TargetType,
                       SQLPOINTER TargetValue,
                       SQLLEN BufferLength,
                       SQLLEN* StrLen_or_Ind) override;
  SQLRETURN SQLCancelHandle(SQLSMALLINT HandleType, SQLHANDLE Handle) override;
  SQLRETURN SQLCancel(SQLHSTMT StatementHandle) override;
  SQLRETURN SQLFreeStmt(SQLHSTMT StatementHandle, SQLUSMALLINT Option) override;
  SQLRETURN SQLGetDiagField(SQLSMALLINT HandleType,
                            SQLHANDLE Handle,
                            SQLSMALLINT RecNumber,
                            SQLSMALLINT DiagIdentifier,
                            SQLPOINTER DiagInfo,
                            SQLSMALLINT BufferLength,
                            SQLSMALLINT* StringLength) override;
  SQLRETURN SQLCloseCursor(SQLHSTMT StatementHandle) override;
  SQLRETURN SQLGetDescField(SQLHDESC DescriptorHandle,
                            SQLSMALLINT RecNumber,
                            SQLSMALLINT FieldIdentifier,
                            SQLPOINTER Value,
                            SQLINTEGER BufferLength,
                            SQLINTEGER* StringLength) override;

  std::vector<DiagnosticInfo> GetDiagnostics() const override;
  void ClearDiagnostics() override;

  // One trace line under construction; implemented in recording_odbc_api.cpp.
  class Line;

 private:
  friend class Line;
  std::string handle_name(SQLHANDLE handle);
  std::string name_new_handle(SQLSMALLINT handle_type, SQLHANDLE handle);
  void forget_handle(SQLHANDLE handle);
  void write(const std::string& json_line);
  int64_t now_us() const;

  std::shared_ptr<IOdbcApi> inner_;
  std::string path_;
  size_t max_bytes_;

  mutable std::mutex mutex_;  // guards everything below; calls arrive from several threads
  std::ofstream out_;
  uint64_t seq_ = 0;
  std::map<SQLHANDLE, std::string> handle_names_;
  std::map<std::string, int> handle_counts_;
  std::chrono::steady_clock::time_point start_;
};

}  // namespace mssql
