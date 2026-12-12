# ODBC call trace

The driver can write down every call it makes to ODBC: the arguments, what came back, how
long it took, and on which thread. It is built into the released package and switched on
with an environment variable, so a trace can be taken from any installation, including on a
machine where a problem happens and we cannot reproduce it.

## Turning it on

Set `MSNODESQLV8_ODBC_TRACE` to a directory before the driver is loaded:

```sh
# bash
MSNODESQLV8_ODBC_TRACE=./odbc-trace node app.js

# PowerShell
$env:MSNODESQLV8_ODBC_TRACE = ".\odbc-trace"; node app.js
```

Or from JavaScript, before `require('msnodesqlv8')`:

```js
process.env.MSNODESQLV8_ODBC_TRACE = './odbc-trace'
const sql = require('msnodesqlv8')
```

The directory is created if needed. Each connection writes its own file,
`odbc-<pid>-<n>.jsonl`; the first file holds the shared ODBC environment set up when the
module loads.

| Variable | Meaning | Default |
| --- | --- | --- |
| `MSNODESQLV8_ODBC_TRACE` | Directory for trace files. Unset or empty: no tracing. | unset |
| `MSNODESQLV8_ODBC_TRACE_BYTES` | The most bytes of any one data value written. | 256 |

With the variable unset the recorder is not installed at all, so tracing costs nothing when
it is off. When it is on, every call writes and flushes a line, so expect queries to run
slower; it is a diagnostic tool, not something to leave on in production.

## What is in a trace

**SQL text and data values are written as they are.** That includes parameter values and
the column values read back (up to `MSNODESQLV8_ODBC_TRACE_BYTES` of each). Passwords in
the connection string (`PWD=`, `Password=`) are replaced by `***`, and access tokens are
never written. Before sharing a trace, check it holds nothing you cannot share, or take it
against test data.

The first line describes the trace. Each line after it is one call:

```json
{"seq":472,"t_us":81233,"dur_us":3,"tid":"c98927","fn":"SQLBindParameter",
 "args":{"stmt":"stmt#15","param":2,"io":1,"c_type":1,"sql_type":12,"column_size":6,
         "digits":0,"buffer":"ptr","buffer_len":6,"ind":6,
         "value":{"bytes":6,"text":"a user"}},
 "ret":"SQL_SUCCESS"}
```

| Field | Meaning |
| --- | --- |
| `seq` | Order the calls finished in, within this file. |
| `t_us`, `dur_us` | When the call started (microseconds since the file was opened) and how long it took. |
| `tid` | The thread. Queries run on worker threads and cancels on another, so this shows overlap. |
| `fn` | The ODBC function. |
| `args` | Its inputs. Numbers are the raw ODBC values (`c_type` 1 is `SQL_C_CHAR`, `sql_type` 12 is `SQL_VARCHAR`). |
| `out` | What the call wrote back: row counts, column descriptions, data read, diagnostic records. |
| `ret` | The return code. |

Handles are written as names, not addresses: `env#1`, `dbc#1`, `stmt#7`, `desc#2`. A
handle freed and allocated again gets a new name. Pointers the driver passes but that hold
nothing meaningful to record appear as `"ptr"`.

Data values are `{"bytes":n,"text":"..."}` for character data and
`{"bytes":n,"hex":"..."}` otherwise, with `"truncated":true` when only the first bytes were
written. `bytes` is always the full length.

## Reading a trace

Each line is JSON, so any JSON tool works. With [jq](https://jqlang.org/), for example:

```sh
# the SQL each connection ran
jq -r 'select(.fn=="SQLExecDirectW" or .fn=="SQLPrepareW") | .args.sql' odbc-trace/*.jsonl

# every error and the diagnostic that followed it
jq -c 'select(.ret=="SQL_ERROR" or .fn=="SQLGetDiagRecW")' odbc-trace/odbc-1234-2.jsonl

# how parameters were bound
jq -c 'select(.fn=="SQLBindParameter") | .args' odbc-trace/*.jsonl
```

## How it works

Every ODBC call goes through one interface, `IOdbcApi` (see
[odbc-api-audit.md](odbc-api-audit.md)). When tracing is on, each connection's api is a
`RecordingOdbcApi` (`cpp/src/odbc/recording_odbc_api.cpp`) wrapped around the real one: it
writes the line and passes the call on unchanged. It never reads through a pointer unless
the call's own arguments say how many bytes are valid there.
