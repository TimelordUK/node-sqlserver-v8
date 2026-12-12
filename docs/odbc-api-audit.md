# ODBC API audit

Every call the native driver makes to ODBC goes through one interface, `IOdbcApi`
(`cpp/include/odbc/iodbc_api.h`). `RealOdbcApi` (`cpp/src/odbc/odbc_api.cpp`) is the only code
that calls the ODBC functions themselves. That gives two things:

- **Tests can swap in a fake driver.** Hand a different `IOdbcApi` to `OdbcConnection`, or
  set one for the whole process with `SetOdbcApiFactory`, and the real connection and
  statement code runs against it, from handle allocation onwards. No SQL Server needed.
- **One place sees every call.** A recorder wrapped around `RealOdbcApi` can log each call with
  its arguments and results. That gives an exact trace of what a query does, and a corpus of
  real traces to replay.

The only calls that do not go through `IOdbcApi` are the bulk copy functions (`bcp_init`,
`bcp_bind`, `bcp_sendrow`, `bcp_done`). They go through `plugin_bcp` (`cpp/src/odbc/bcp.cpp`),
which loads them from the msodbcsql library at run time.

## The interface

| Area | Calls |
| --- | --- |
| Handles | `SQLAllocHandle`, `SQLFreeHandle` |
| Environment | `SQLSetEnvAttr` |
| Connection | `SQLDriverConnect`, `SQLDisconnect`, `SQLSetConnectAttr`, `SQLEndTran` |
| Execute | `SQLExecDirectW`, `SQLPrepareW`, `SQLExecute`, `SQLMoreResults`, `SQLRowCount` |
| Parameters | `SQLBindParameter`, `SQLSetDescField`, `SQLGetDescField` |
| Columns | `SQLNumResultCols`, `SQLDescribeColW`, `SQLColAttributeW`, `SQLBindCol` |
| Fetch | `SQLFetch`, `SQLFetchScroll`, `SQLGetData` |
| Statement | `SQLSetStmtAttrW`, `SQLGetStmtAttr`, `SQLCancelHandle`, `SQLCancel`, `SQLCloseCursor`, `SQLFreeStmt` |
| Diagnostics | `SQLGetDiagRecW`, `SQLGetDiagField` |

## Calls that used to go straight to ODBC

Before December 2026 these skipped the interface, so no fake could stand in for them:

| Call | Where | Now |
| --- | --- | --- |
| `SQLAllocHandle`, `SQLFreeHandle` | `OdbcHandleImpl` (`odbc_handles.h`) | Each handle is created with the api it is allocated and freed through; the handle factories take it as an argument. |
| `SQLCancel`, `SQLCancelHandle`, `SQLCloseCursor`, `SQLFreeStmt` | `ConnectionHandles::clear` (statement cleanup when a connection closes) | `ConnectionHandles` is given the connection's api. |
| `SQLEndTran` | `OdbcTransactionManager::try_end_tran` | Uses the manager's api, like its other calls. |
| `SQLSetStmtAttr`, `SQLFetch` | `ResultBuffer` (`core/result_buffer.h`) | Removed: nothing used it. |

The environment handle is now created in `OdbcEnvironment::Initialize`, which is given the api,
rather than in its constructor.

## Choosing the api

`CreateOdbcApi()` returns the api for new connections and for the shared environment: a
`RealOdbcApi`, unless `SetOdbcApiFactory` has set something else. Set the factory before
the first connection, since the shared environment is created once, when the module loads.
C++ tests do not need the factory: they construct `OdbcConnection(environment, api, id)`
directly.

## Keeping it this way

A new ODBC call goes into `IOdbcApi`, `RealOdbcApi` and the test mocks together. This finds
direct calls outside the api; a match in a comment or a log string is fine:

```sh
grep -rnE "(^|[^>A-Za-z_:.])(::)?SQL[A-Z][A-Za-z]+W?\s*\(" cpp/src cpp/include \
  | grep -v "odbc_api.cpp\|iodbc_api.h\|sqlncli.h" \
  | grep -vE "SQL_SUCCEEDED|SQLRETURN|SQLWCHAR|SQLLEN|SQLULEN|SQLSMALLINT|SQLUSMALLINT|SQLINTEGER|SQLPOINTER|SQLCHAR|SQLHANDLE|SQL_LOG"
```
