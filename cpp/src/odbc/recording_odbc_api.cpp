#include <platform.h>
#include <odbc/recording_odbc_api.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <functional>
#include <iomanip>
#include <sstream>
#include <thread>

#ifdef _WIN32
#include <process.h>
#define MSSQL_GETPID _getpid
#else
#include <unistd.h>
#define MSSQL_GETPID getpid
#endif

namespace mssql {

namespace {

// Nothing here may read through a caller's pointer unless the call's own arguments say how
// many bytes are valid there. Integer-valued attributes travel in pointer arguments (and
// sometimes with a positive length beside them), so setters are only ever read for the
// fields known to be strings.

std::string ret_name(SQLRETURN r) {
  switch (r) {
    case SQL_SUCCESS:
      return "SQL_SUCCESS";
    case SQL_SUCCESS_WITH_INFO:
      return "SQL_SUCCESS_WITH_INFO";
    case SQL_ERROR:
      return "SQL_ERROR";
    case SQL_INVALID_HANDLE:
      return "SQL_INVALID_HANDLE";
    case SQL_NO_DATA:
      return "SQL_NO_DATA";
    case SQL_NEED_DATA:
      return "SQL_NEED_DATA";
    case SQL_STILL_EXECUTING:
      return "SQL_STILL_EXECUTING";
#ifdef SQL_PARAM_DATA_AVAILABLE
    case SQL_PARAM_DATA_AVAILABLE:
      return "SQL_PARAM_DATA_AVAILABLE";
#endif
    default:
      return std::to_string(r);
  }
}

void append_escaped(std::string& out, const std::string& s) {
  for (const unsigned char c : s) {
    switch (c) {
      case '"':
        out += "\\\"";
        break;
      case '\\':
        out += "\\\\";
        break;
      case '\n':
        out += "\\n";
        break;
      case '\r':
        out += "\\r";
        break;
      case '\t':
        out += "\\t";
        break;
      default:
        if (c < 0x20) {
          char buf[8];
          std::snprintf(buf, sizeof(buf), "\\u%04x", c);
          out += buf;
        } else {
          out += static_cast<char>(c);
        }
    }
  }
}

std::string json_str(const std::string& s) {
  std::string out = "\"";
  append_escaped(out, s);
  out += "\"";
  return out;
}

std::string json_int(int64_t v) {
  return std::to_string(v);
}

// UTF-16 code units to UTF-8. chars < 0 means up to the terminating NUL (bounded).
std::string utf16_to_utf8(const SQLWCHAR* s, int64_t chars) {
  std::string out;
  if (!s) return out;
  constexpr int64_t kMaxScan = 1 << 20;
  const int64_t limit = chars < 0 ? kMaxScan : chars;
  for (int64_t i = 0; i < limit; ++i) {
    uint32_t c = static_cast<uint16_t>(s[i]);
    if (chars < 0 && c == 0) break;
    if (c >= 0xD800 && c <= 0xDBFF && i + 1 < limit) {
      const uint32_t lo = static_cast<uint16_t>(s[i + 1]);
      if (lo >= 0xDC00 && lo <= 0xDFFF) {
        c = 0x10000 + ((c - 0xD800) << 10) + (lo - 0xDC00);
        ++i;
      }
    }
    if (c < 0x80) {
      out += static_cast<char>(c);
    } else if (c < 0x800) {
      out += static_cast<char>(0xC0 | (c >> 6));
      out += static_cast<char>(0x80 | (c & 0x3F));
    } else if (c < 0x10000) {
      out += static_cast<char>(0xE0 | (c >> 12));
      out += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
      out += static_cast<char>(0x80 | (c & 0x3F));
    } else {
      out += static_cast<char>(0xF0 | (c >> 18));
      out += static_cast<char>(0x80 | ((c >> 12) & 0x3F));
      out += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
      out += static_cast<char>(0x80 | (c & 0x3F));
    }
  }
  return out;
}

// Size of a fixed-length C type, or 0 for variable-length / unknown ones.
size_t c_type_size(SQLSMALLINT c_type) {
  switch (c_type) {
    case SQL_C_BIT:
    case SQL_C_TINYINT:
    case SQL_C_STINYINT:
    case SQL_C_UTINYINT:
      return 1;
    case SQL_C_SHORT:
    case SQL_C_SSHORT:
    case SQL_C_USHORT:
      return 2;
    case SQL_C_LONG:
    case SQL_C_SLONG:
    case SQL_C_ULONG:
    case SQL_C_FLOAT:
      return 4;
    case SQL_C_SBIGINT:
    case SQL_C_UBIGINT:
    case SQL_C_DOUBLE:
      return 8;
    case SQL_C_TYPE_DATE:
    case SQL_C_TYPE_TIME:
      return 6;
    case SQL_C_TYPE_TIMESTAMP:
      return sizeof(SQL_TIMESTAMP_STRUCT);
    case SQL_C_NUMERIC:
      return sizeof(SQL_NUMERIC_STRUCT);
    case SQL_C_GUID:
      return 16;
    default:
      return 0;
  }
}

bool is_char_type(SQLSMALLINT c_type) {
  return c_type == SQL_C_CHAR;
}
bool is_wchar_type(SQLSMALLINT c_type) {
  return c_type == SQL_C_WCHAR;
}

// {"bytes":n,"text":"..."} for character data, {"bytes":n,"hex":"..."} otherwise; at most
// max_bytes are written, with "truncated":true when there were more.
std::string data_json(SQLSMALLINT c_type, const void* p, size_t n, size_t max_bytes) {
  std::string out = "{\"bytes\":" + std::to_string(n);
  if (!p || n == 0) return out + "}";
  const size_t shown = std::min(n, max_bytes);
  const auto* b = static_cast<const unsigned char*>(p);
  if (is_wchar_type(c_type)) {
    out += ",\"text\":" + json_str(utf16_to_utf8(static_cast<const SQLWCHAR*>(p),
                                                  static_cast<int64_t>(shown / sizeof(SQLWCHAR))));
  } else if (is_char_type(c_type)) {
    // a code page we do not know: bytes above 0x7f are shown as \xNN
    std::string text;
    text.reserve(shown);
    for (size_t i = 0; i < shown; ++i) {
      if (b[i] < 0x80) {
        text += static_cast<char>(b[i]);
      } else {
        char buf[8];
        std::snprintf(buf, sizeof(buf), "\\x%02x", b[i]);
        text += buf;
      }
    }
    out += ",\"text\":" + json_str(text);
  } else {
    static const char* hex = "0123456789abcdef";
    std::string h;
    h.reserve(shown * 2);
    for (size_t i = 0; i < shown; ++i) {
      h += hex[b[i] >> 4];
      h += hex[b[i] & 0xF];
    }
    out += ",\"hex\":\"" + h + "\"";
  }
  if (shown < n) out += ",\"truncated\":true";
  return out + "}";
}

// An integer that travelled in a pointer argument.
std::string pointer_value_json(SQLPOINTER v) {
  return json_int(static_cast<int64_t>(reinterpret_cast<intptr_t>(v)));
}

bool is_pointer_stmt_attr(SQLINTEGER attr) {
  switch (attr) {
    case SQL_ATTR_PARAM_BIND_OFFSET_PTR:
    case SQL_ATTR_PARAM_OPERATION_PTR:
    case SQL_ATTR_PARAM_STATUS_PTR:
    case SQL_ATTR_PARAMS_PROCESSED_PTR:
    case SQL_ATTR_ROW_BIND_OFFSET_PTR:
    case SQL_ATTR_ROW_OPERATION_PTR:
    case SQL_ATTR_ROW_STATUS_PTR:
    case SQL_ATTR_ROWS_FETCHED_PTR:
    case SQL_ATTR_APP_PARAM_DESC:
    case SQL_ATTR_APP_ROW_DESC:
    case SQL_ATTR_IMP_PARAM_DESC:
    case SQL_ATTR_IMP_ROW_DESC:
      return true;
    default:
      return false;
  }
}

bool is_descriptor_attr(SQLINTEGER attr) {
  return attr == SQL_ATTR_APP_PARAM_DESC || attr == SQL_ATTR_APP_ROW_DESC ||
         attr == SQL_ATTR_IMP_PARAM_DESC || attr == SQL_ATTR_IMP_ROW_DESC;
}

// An integer out-value whose width the caller states as SQL_IS_* or a byte count.
bool read_sized_int(const void* p, int64_t width, int64_t& value) {
  if (!p) return false;
  switch (width) {
    case SQL_IS_INTEGER:
    case 4:
      value = *static_cast<const int32_t*>(p);
      return true;
    case SQL_IS_UINTEGER:
      value = *static_cast<const uint32_t*>(p);
      return true;
    case SQL_IS_SMALLINT:
    case 2:
      value = *static_cast<const int16_t*>(p);
      return true;
    case SQL_IS_USMALLINT:
      value = *static_cast<const uint16_t*>(p);
      return true;
    case 8:
      value = *static_cast<const int64_t*>(p);
      return true;
    default:
      return false;
  }
}

const char* handle_prefix(SQLSMALLINT type) {
  switch (type) {
    case SQL_HANDLE_ENV:
      return "env";
    case SQL_HANDLE_DBC:
      return "dbc";
    case SQL_HANDLE_STMT:
      return "stmt";
    case SQL_HANDLE_DESC:
      return "desc";
    default:
      return "handle";
  }
}

std::string thread_tag() {
  std::ostringstream os;
  os << std::hex << (std::hash<std::thread::id>{}(std::this_thread::get_id()) & 0xFFFFFF);
  return os.str();
}

std::string iso_now() {
  const auto t = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
  std::tm tm{};
#ifdef _WIN32
  gmtime_s(&tm, &t);
#else
  gmtime_r(&t, &tm);
#endif
  char buf[32];
  std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm);
  return buf;
}

std::atomic<int> g_recorder_count{0};

// Environment handles are shared by every connection but allocated through the first
// recorder only; their names are kept process-wide so every trace file can show them.
std::mutex& env_names_mutex() {
  static std::mutex m;
  return m;
}
std::map<SQLHANDLE, std::string>& env_names() {
  static std::map<SQLHANDLE, std::string> names;
  return names;
}

}  // namespace

// ---------------------------------------------------------------------------------------
// One trace line: arguments are added before the inner call, outputs after it.

class RecordingOdbcApi::Line {
 public:
  Line(RecordingOdbcApi& api, const char* fn) : api_(api), fn_(fn), start_(api.now_us()) {}

  Line& arg(const char* key, const std::string& json) {
    add(args_, key, json);
    return *this;
  }
  Line& arg_handle(const char* key, SQLHANDLE h) {
    return arg(key, h ? json_str(api_.handle_name(h)) : "null");
  }
  Line& out(const char* key, const std::string& json) {
    add(out_, key, json);
    return *this;
  }

  void finish(SQLRETURN ret) {
    const auto end = api_.now_us();
    std::string line = "{\"t_us\":" + json_int(start_) + ",\"dur_us\":" + json_int(end - start_) +
                       ",\"tid\":\"" + thread_tag() + "\",\"fn\":\"" + fn_ + "\",\"args\":{" +
                       args_ + "}";
    if (!out_.empty()) line += ",\"out\":{" + out_ + "}";
    line += ",\"ret\":" + json_str(ret_name(ret)) + "}";
    api_.write(line);
  }

 private:
  static void add(std::string& dst, const char* key, const std::string& json) {
    if (!dst.empty()) dst += ',';
    dst += '"';
    dst += key;
    dst += "\":";
    dst += json;
  }
  RecordingOdbcApi& api_;
  const char* fn_;
  int64_t start_;
  std::string args_;
  std::string out_;
};

// ---------------------------------------------------------------------------------------

RecordingOdbcApi::RecordingOdbcApi(std::shared_ptr<IOdbcApi> inner,
                                   const std::string& path,
                                   size_t max_bytes)
    : inner_(std::move(inner)),
      path_(path),
      max_bytes_(max_bytes),
      out_(path, std::ios::out | std::ios::trunc | std::ios::binary),
      start_(std::chrono::steady_clock::now()) {
  if (out_.is_open()) {
    out_ << "{\"trace\":\"msnodesqlv8-odbc\",\"version\":1,\"pid\":" << MSSQL_GETPID()
         << ",\"started\":\"" << iso_now() << "\",\"max_bytes\":" << max_bytes_ << "}\n";
    out_.flush();
  }
}

RecordingOdbcApi::~RecordingOdbcApi() = default;

std::shared_ptr<IOdbcApi> RecordingOdbcApi::Create(std::shared_ptr<IOdbcApi> inner,
                                                   const std::string& directory,
                                                   size_t max_bytes) {
  std::error_code ec;
  std::filesystem::create_directories(directory, ec);
  const int n = ++g_recorder_count;
  const auto file = std::filesystem::path(directory) /
                    ("odbc-" + std::to_string(MSSQL_GETPID()) + "-" + std::to_string(n) + ".jsonl");
  auto recorder = std::make_shared<RecordingOdbcApi>(std::move(inner), file.string(), max_bytes);
  if (!recorder->is_open()) return nullptr;
  return recorder;
}

bool RecordingOdbcApi::is_open() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return out_.is_open();
}

std::string RecordingOdbcApi::RedactConnectionString(const std::string& cs) {
  std::string out;
  size_t i = 0;
  while (i < cs.size()) {
    const size_t eq = cs.find('=', i);
    if (eq == std::string::npos) {
      out += cs.substr(i);
      break;
    }
    std::string key = cs.substr(i, eq - i);
    std::string lower;
    for (const char c : key) {
      if (c != ' ' && c != '\t') lower += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    size_t end = eq + 1;
    while (end < cs.size() && (cs[end] == ' ' || cs[end] == '\t')) ++end;
    if (end < cs.size() && cs[end] == '{') {
      // braced value: runs to the closing }, where }} is a literal }
      ++end;
      while (end < cs.size()) {
        if (cs[end] == '}') {
          if (end + 1 < cs.size() && cs[end + 1] == '}') {
            end += 2;
            continue;
          }
          ++end;
          break;
        }
        ++end;
      }
    }
    end = cs.find(';', end);
    const std::string value = cs.substr(eq + 1, end == std::string::npos ? std::string::npos : end - eq - 1);
    out += key + "=";
    out += (lower == "pwd" || lower == "password") ? "***" : value;
    if (end == std::string::npos) break;
    out += ";";
    i = end + 1;
  }
  return out;
}

int64_t RecordingOdbcApi::now_us() const {
  return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() -
                                                               start_)
      .count();
}

std::string RecordingOdbcApi::handle_name(SQLHANDLE handle) {
  std::lock_guard<std::mutex> lock(mutex_);
  const auto it = handle_names_.find(handle);
  if (it != handle_names_.end()) return it->second;
  {
    std::lock_guard<std::mutex> env_lock(env_names_mutex());
    const auto env = env_names().find(handle);
    if (env != env_names().end()) return env->second;
  }
  // not allocated through any recorder
  std::ostringstream os;
  os << "unknown@" << handle;
  return os.str();
}

std::string RecordingOdbcApi::name_new_handle(SQLSMALLINT handle_type, SQLHANDLE handle) {
  std::lock_guard<std::mutex> lock(mutex_);
  const auto existing = handle_names_.find(handle);
  if (existing != handle_names_.end()) return existing->second;
  const std::string prefix = handle_prefix(handle_type);
  const auto name = prefix + "#" + std::to_string(++handle_counts_[prefix]);
  handle_names_[handle] = name;
  if (handle_type == SQL_HANDLE_ENV) {
    std::lock_guard<std::mutex> env_lock(env_names_mutex());
    env_names()[handle] = name;
  }
  return name;
}

void RecordingOdbcApi::forget_handle(SQLHANDLE handle) {
  std::lock_guard<std::mutex> lock(mutex_);
  handle_names_.erase(handle);
  std::lock_guard<std::mutex> env_lock(env_names_mutex());
  env_names().erase(handle);
}

void RecordingOdbcApi::write(const std::string& json_line) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!out_.is_open()) return;
  // seq is the order calls completed in; t_us is when each started
  out_ << "{\"seq\":" << ++seq_ << "," << json_line.substr(1) << "\n";
  out_.flush();  // a trace is most wanted when the process dies
}

// ---------------------------------------------------------------------------------------
// Handles

SQLRETURN RecordingOdbcApi::SQLAllocHandle(SQLSMALLINT HandleType,
                                           SQLHANDLE InputHandle,
                                           SQLHANDLE* OutputHandle) {
  Line line(*this, "SQLAllocHandle");
  line.arg("type", json_str(handle_prefix(HandleType))).arg_handle("parent", InputHandle);
  const auto ret = inner_->SQLAllocHandle(HandleType, InputHandle, OutputHandle);
  if (SQL_SUCCEEDED(ret) && OutputHandle && *OutputHandle) {
    line.out("handle", json_str(name_new_handle(HandleType, *OutputHandle)));
  }
  line.finish(ret);
  return ret;
}

SQLRETURN RecordingOdbcApi::SQLFreeHandle(SQLSMALLINT HandleType, SQLHANDLE Handle) {
  Line line(*this, "SQLFreeHandle");
  line.arg("type", json_str(handle_prefix(HandleType))).arg_handle("handle", Handle);
  const auto ret = inner_->SQLFreeHandle(HandleType, Handle);
  if (SQL_SUCCEEDED(ret)) forget_handle(Handle);  // the driver may hand the address out again
  line.finish(ret);
  return ret;
}

// ---------------------------------------------------------------------------------------
// Environment and connection

SQLRETURN RecordingOdbcApi::SQLSetEnvAttr(SQLHENV EnvironmentHandle,
                                          SQLINTEGER Attribute,
                                          SQLPOINTER Value,
                                          SQLINTEGER StringLength) {
  Line line(*this, "SQLSetEnvAttr");
  line.arg_handle("env", EnvironmentHandle)
      .arg("attr", json_int(Attribute))
      .arg("value", pointer_value_json(Value))
      .arg("len", json_int(StringLength));
  const auto ret = inner_->SQLSetEnvAttr(EnvironmentHandle, Attribute, Value, StringLength);
  line.finish(ret);
  return ret;
}

SQLRETURN RecordingOdbcApi::SQLDisconnect(SQLHDBC ConnectionHandle) {
  Line line(*this, "SQLDisconnect");
  line.arg_handle("dbc", ConnectionHandle);
  const auto ret = inner_->SQLDisconnect(ConnectionHandle);
  line.finish(ret);
  return ret;
}

SQLRETURN RecordingOdbcApi::SQLSetConnectAttr(SQLHDBC ConnectionHandle,
                                              SQLINTEGER Attribute,
                                              SQLPOINTER Value,
                                              SQLINTEGER StringLength) {
  Line line(*this, "SQLSetConnectAttr");
  line.arg_handle("dbc", ConnectionHandle)
      .arg("attr", json_int(Attribute))
      .arg("value", StringLength == SQL_IS_POINTER ? "\"ptr\"" : pointer_value_json(Value))
      .arg("len", json_int(StringLength));
  const auto ret = inner_->SQLSetConnectAttr(ConnectionHandle, Attribute, Value, StringLength);
  line.finish(ret);
  return ret;
}

SQLRETURN RecordingOdbcApi::SQLDriverConnect(SQLHDBC ConnectionHandle,
                                             SQLHWND WindowHandle,
                                             SQLWCHAR* InConnectionString,
                                             SQLSMALLINT StringLength1,
                                             SQLWCHAR* OutConnectionString,
                                             SQLSMALLINT BufferLength,
                                             SQLSMALLINT* StringLength2Ptr,
                                             SQLUSMALLINT DriverCompletion) {
  Line line(*this, "SQLDriverConnect");
  const int64_t in_chars = StringLength1 == SQL_NTS ? -1 : StringLength1;
  line.arg_handle("dbc", ConnectionHandle)
      .arg("connection_string",
           json_str(RedactConnectionString(utf16_to_utf8(InConnectionString, in_chars))))
      .arg("completion", json_int(DriverCompletion));
  const auto ret = inner_->SQLDriverConnect(ConnectionHandle,
                                            WindowHandle,
                                            InConnectionString,
                                            StringLength1,
                                            OutConnectionString,
                                            BufferLength,
                                            StringLength2Ptr,
                                            DriverCompletion);
  if (SQL_SUCCEEDED(ret) && OutConnectionString && StringLength2Ptr && BufferLength > 0) {
    const int64_t n = std::min<int64_t>(*StringLength2Ptr, BufferLength - 1);
    if (n > 0) {
      line.out("connection_string",
               json_str(RedactConnectionString(utf16_to_utf8(OutConnectionString, n))));
    }
  }
  line.finish(ret);
  return ret;
}

SQLRETURN RecordingOdbcApi::SQLEndTran(SQLSMALLINT HandleType,
                                       SQLHANDLE Handle,
                                       SQLSMALLINT CompletionType) {
  Line line(*this, "SQLEndTran");
  line.arg_handle("handle", Handle)
      .arg("completion", json_str(CompletionType == SQL_COMMIT ? "commit" : "rollback"));
  const auto ret = inner_->SQLEndTran(HandleType, Handle, CompletionType);
  line.finish(ret);
  return ret;
}

// ---------------------------------------------------------------------------------------
// Execute

SQLRETURN RecordingOdbcApi::SQLExecDirectW(SQLHSTMT hstmt, SQLWCHAR* szSqlStr, SQLINTEGER TextLength) {
  Line line(*this, "SQLExecDirectW");
  line.arg_handle("stmt", hstmt)
      .arg("sql", json_str(utf16_to_utf8(szSqlStr, TextLength == SQL_NTS ? -1 : TextLength)));
  const auto ret = inner_->SQLExecDirectW(hstmt, szSqlStr, TextLength);
  line.finish(ret);
  return ret;
}

SQLRETURN RecordingOdbcApi::SQLPrepareW(SQLHSTMT StatementHandle,
                                        SQLWCHAR* StatementText,
                                        SQLINTEGER TextLength) {
  Line line(*this, "SQLPrepareW");
  line.arg_handle("stmt", StatementHandle)
      .arg("sql", json_str(utf16_to_utf8(StatementText, TextLength == SQL_NTS ? -1 : TextLength)));
  const auto ret = inner_->SQLPrepareW(StatementHandle, StatementText, TextLength);
  line.finish(ret);
  return ret;
}

SQLRETURN RecordingOdbcApi::SQLExecute(SQLHSTMT StatementHandle) {
  Line line(*this, "SQLExecute");
  line.arg_handle("stmt", StatementHandle);
  const auto ret = inner_->SQLExecute(StatementHandle);
  line.finish(ret);
  return ret;
}

SQLRETURN RecordingOdbcApi::SQLMoreResults(SQLHSTMT StatementHandle) {
  Line line(*this, "SQLMoreResults");
  line.arg_handle("stmt", StatementHandle);
  const auto ret = inner_->SQLMoreResults(StatementHandle);
  line.finish(ret);
  return ret;
}

SQLRETURN RecordingOdbcApi::SQLRowCount(SQLHSTMT StatementHandle, SQLLEN* RowCount) {
  Line line(*this, "SQLRowCount");
  line.arg_handle("stmt", StatementHandle);
  const auto ret = inner_->SQLRowCount(StatementHandle, RowCount);
  if (SQL_SUCCEEDED(ret) && RowCount) line.out("rows", json_int(*RowCount));
  line.finish(ret);
  return ret;
}

// ---------------------------------------------------------------------------------------
// Parameters and descriptors

SQLRETURN RecordingOdbcApi::SQLBindParameter(SQLHSTMT hstmt,
                                             SQLUSMALLINT ipar,
                                             SQLSMALLINT fParamType,
                                             SQLSMALLINT fCType,
                                             SQLSMALLINT fSqlType,
                                             SQLULEN cbColDef,
                                             SQLSMALLINT ibScale,
                                             SQLPOINTER rgbValue,
                                             SQLLEN cbValueMax,
                                             SQLLEN* pcbValue) {
  Line line(*this, "SQLBindParameter");
  line.arg_handle("stmt", hstmt)
      .arg("param", json_int(ipar))
      .arg("io", json_int(fParamType))
      .arg("c_type", json_int(fCType))
      .arg("sql_type", json_int(fSqlType))
      .arg("column_size", json_int(static_cast<int64_t>(cbColDef)))
      .arg("digits", json_int(ibScale))
      .arg("buffer", rgbValue ? "\"ptr\"" : "null")
      .arg("buffer_len", json_int(cbValueMax));
  if (pcbValue) {
    const SQLLEN ind = *pcbValue;
    line.arg("ind", json_int(ind));
    // the value as bound (first row only), for input parameters with a stated length
    if (rgbValue && fParamType != SQL_PARAM_OUTPUT && ind != SQL_NULL_DATA) {
      size_t n = c_type_size(fCType);
      if (n == 0 && ind >= 0 && cbValueMax > 0) n = static_cast<size_t>(std::min<SQLLEN>(ind, cbValueMax));
      if (n > 0) line.arg("value", data_json(fCType, rgbValue, n, max_bytes_));
    }
  } else {
    line.arg("ind", "null");
  }
  const auto ret = inner_->SQLBindParameter(
      hstmt, ipar, fParamType, fCType, fSqlType, cbColDef, ibScale, rgbValue, cbValueMax, pcbValue);
  line.finish(ret);
  return ret;
}

SQLRETURN RecordingOdbcApi::SQLSetDescField(SQLHDESC DescriptorHandle,
                                            SQLSMALLINT RecNumber,
                                            SQLSMALLINT FieldIdentifier,
                                            SQLPOINTER Value,
                                            SQLINTEGER BufferLength) {
  Line line(*this, "SQLSetDescField");
  line.arg_handle("desc", DescriptorHandle)
      .arg("rec", json_int(RecNumber))
      .arg("field", json_int(FieldIdentifier))
      .arg("len", json_int(BufferLength));
  if (FieldIdentifier == SQL_DESC_NAME && Value && BufferLength > 0) {
    line.arg("value", json_str(utf16_to_utf8(static_cast<const SQLWCHAR*>(Value),
                                             BufferLength / static_cast<SQLINTEGER>(sizeof(SQLWCHAR)))));
  } else if (FieldIdentifier == SQL_DESC_DATA_PTR || FieldIdentifier == SQL_DESC_INDICATOR_PTR ||
             FieldIdentifier == SQL_DESC_OCTET_LENGTH_PTR) {
    line.arg("value", Value ? "\"ptr\"" : "null");
  } else {
    line.arg("value", pointer_value_json(Value));
  }
  const auto ret = inner_->SQLSetDescField(DescriptorHandle, RecNumber, FieldIdentifier, Value, BufferLength);
  line.finish(ret);
  return ret;
}

SQLRETURN RecordingOdbcApi::SQLGetDescField(SQLHDESC DescriptorHandle,
                                            SQLSMALLINT RecNumber,
                                            SQLSMALLINT FieldIdentifier,
                                            SQLPOINTER Value,
                                            SQLINTEGER BufferLength,
                                            SQLINTEGER* StringLength) {
  Line line(*this, "SQLGetDescField");
  line.arg_handle("desc", DescriptorHandle)
      .arg("rec", json_int(RecNumber))
      .arg("field", json_int(FieldIdentifier))
      .arg("len", json_int(BufferLength));
  const auto ret =
      inner_->SQLGetDescField(DescriptorHandle, RecNumber, FieldIdentifier, Value, BufferLength, StringLength);
  int64_t v = 0;
  if (SQL_SUCCEEDED(ret) && read_sized_int(Value, BufferLength, v)) line.out("value", json_int(v));
  line.finish(ret);
  return ret;
}

// ---------------------------------------------------------------------------------------
// Columns and fetch

SQLRETURN RecordingOdbcApi::SQLNumResultCols(SQLHSTMT StatementHandle, SQLSMALLINT* ColumnCount) {
  Line line(*this, "SQLNumResultCols");
  line.arg_handle("stmt", StatementHandle);
  const auto ret = inner_->SQLNumResultCols(StatementHandle, ColumnCount);
  if (SQL_SUCCEEDED(ret) && ColumnCount) line.out("columns", json_int(*ColumnCount));
  line.finish(ret);
  return ret;
}

SQLRETURN RecordingOdbcApi::SQLDescribeColW(SQLHSTMT StatementHandle,
                                            SQLUSMALLINT ColumnNumber,
                                            SQLWCHAR* ColumnName,
                                            SQLSMALLINT BufferLength,
                                            SQLSMALLINT* NameLength,
                                            SQLSMALLINT* DataType,
                                            SQLULEN* ColumnSize,
                                            SQLSMALLINT* DecimalDigits,
                                            SQLSMALLINT* Nullable) {
  Line line(*this, "SQLDescribeColW");
  line.arg_handle("stmt", StatementHandle).arg("column", json_int(ColumnNumber));
  const auto ret = inner_->SQLDescribeColW(StatementHandle,
                                           ColumnNumber,
                                           ColumnName,
                                           BufferLength,
                                           NameLength,
                                           DataType,
                                           ColumnSize,
                                           DecimalDigits,
                                           Nullable);
  if (SQL_SUCCEEDED(ret)) {
    if (ColumnName && NameLength && BufferLength > 0) {
      line.out("name", json_str(utf16_to_utf8(ColumnName, std::min<int64_t>(*NameLength, BufferLength - 1))));
    }
    if (DataType) line.out("sql_type", json_int(*DataType));
    if (ColumnSize) line.out("size", json_int(static_cast<int64_t>(*ColumnSize)));
    if (DecimalDigits) line.out("digits", json_int(*DecimalDigits));
    if (Nullable) line.out("nullable", json_int(*Nullable));
  }
  line.finish(ret);
  return ret;
}

SQLRETURN RecordingOdbcApi::SQLColAttributeW(SQLHSTMT StatementHandle,
                                             SQLUSMALLINT ColumnNumber,
                                             SQLUSMALLINT FieldIdentifier,
                                             SQLPOINTER CharacterAttributePtr,
                                             SQLSMALLINT BufferLength,
                                             SQLSMALLINT* StringLengthPtr,
                                             SQLLEN* NumericAttributePtr) {
  Line line(*this, "SQLColAttributeW");
  line.arg_handle("stmt", StatementHandle)
      .arg("column", json_int(ColumnNumber))
      .arg("field", json_int(FieldIdentifier));
  const auto ret = inner_->SQLColAttributeW(StatementHandle,
                                            ColumnNumber,
                                            FieldIdentifier,
                                            CharacterAttributePtr,
                                            BufferLength,
                                            StringLengthPtr,
                                            NumericAttributePtr);
  if (SQL_SUCCEEDED(ret)) {
    // a string attribute reports its length in bytes; bounded by the caller's buffer
    if (CharacterAttributePtr && StringLengthPtr && *StringLengthPtr >= 0 && BufferLength > 0) {
      const int64_t bytes = std::min<int64_t>(*StringLengthPtr, BufferLength - static_cast<int64_t>(sizeof(SQLWCHAR)));
      if (bytes > 0) {
        line.out("text", json_str(utf16_to_utf8(static_cast<const SQLWCHAR*>(CharacterAttributePtr),
                                                bytes / static_cast<int64_t>(sizeof(SQLWCHAR)))));
      }
    }
    if (NumericAttributePtr) line.out("numeric", json_int(*NumericAttributePtr));
  }
  line.finish(ret);
  return ret;
}

SQLRETURN RecordingOdbcApi::SQLBindCol(SQLHSTMT StatementHandle,
                                       SQLUSMALLINT ColumnNumber,
                                       SQLSMALLINT TargetType,
                                       SQLPOINTER TargetValue,
                                       SQLLEN BufferLength,
                                       SQLLEN* StrLen_or_Ind) {
  Line line(*this, "SQLBindCol");
  line.arg_handle("stmt", StatementHandle)
      .arg("column", json_int(ColumnNumber))
      .arg("c_type", json_int(TargetType))
      .arg("buffer", TargetValue ? "\"ptr\"" : "null")
      .arg("buffer_len", json_int(BufferLength));
  const auto ret =
      inner_->SQLBindCol(StatementHandle, ColumnNumber, TargetType, TargetValue, BufferLength, StrLen_or_Ind);
  line.finish(ret);
  return ret;
}

SQLRETURN RecordingOdbcApi::SQLFetch(SQLHSTMT StatementHandle) {
  Line line(*this, "SQLFetch");
  line.arg_handle("stmt", StatementHandle);
  const auto ret = inner_->SQLFetch(StatementHandle);
  line.finish(ret);
  return ret;
}

SQLRETURN RecordingOdbcApi::SQLFetchScroll(SQLHSTMT StatementHandle,
                                           SQLSMALLINT FetchOrientation,
                                           SQLLEN FetchOffset) {
  Line line(*this, "SQLFetchScroll");
  line.arg_handle("stmt", StatementHandle)
      .arg("orientation", json_int(FetchOrientation))
      .arg("offset", json_int(FetchOffset));
  const auto ret = inner_->SQLFetchScroll(StatementHandle, FetchOrientation, FetchOffset);
  line.finish(ret);
  return ret;
}

SQLRETURN RecordingOdbcApi::SQLGetData(SQLHSTMT StatementHandle,
                                       SQLUSMALLINT ColumnNumber,
                                       SQLSMALLINT TargetType,
                                       SQLPOINTER TargetValue,
                                       SQLLEN BufferLength,
                                       SQLLEN* StrLen_or_Ind) {
  Line line(*this, "SQLGetData");
  line.arg_handle("stmt", StatementHandle)
      .arg("column", json_int(ColumnNumber))
      .arg("c_type", json_int(TargetType))
      .arg("buffer_len", json_int(BufferLength));
  const auto ret =
      inner_->SQLGetData(StatementHandle, ColumnNumber, TargetType, TargetValue, BufferLength, StrLen_or_Ind);
  if (SQL_SUCCEEDED(ret) && StrLen_or_Ind) {
    const SQLLEN ind = *StrLen_or_Ind;
    line.out("ind", json_int(ind));
    if (TargetValue && ind != SQL_NULL_DATA) {
      // how much of the buffer this call filled
      size_t n = c_type_size(TargetType);
      if (n == 0 && BufferLength > 0) {
        const SQLLEN terminator = is_wchar_type(TargetType) ? static_cast<SQLLEN>(sizeof(SQLWCHAR))
                                  : is_char_type(TargetType) ? 1
                                                             : 0;
        const SQLLEN room = BufferLength - terminator;
        const SQLLEN filled = (ind == SQL_NO_TOTAL || ind > room) ? room : ind;
        n = filled > 0 ? static_cast<size_t>(filled) : 0;
      }
      if (n > 0) line.out("value", data_json(TargetType, TargetValue, n, max_bytes_));
    }
  }
  line.finish(ret);
  return ret;
}

// ---------------------------------------------------------------------------------------
// Statement attributes, cancel and cleanup

SQLRETURN RecordingOdbcApi::SQLSetStmtAttrW(SQLHSTMT StatementHandle,
                                            SQLINTEGER Attribute,
                                            SQLPOINTER Value,
                                            SQLINTEGER StringLength) {
  Line line(*this, "SQLSetStmtAttrW");
  line.arg_handle("stmt", StatementHandle)
      .arg("attr", json_int(Attribute))
      .arg("value", is_pointer_stmt_attr(Attribute) ? (Value ? "\"ptr\"" : "null") : pointer_value_json(Value))
      .arg("len", json_int(StringLength));
  const auto ret = inner_->SQLSetStmtAttrW(StatementHandle, Attribute, Value, StringLength);
  line.finish(ret);
  return ret;
}

SQLRETURN RecordingOdbcApi::SQLGetStmtAttr(SQLHSTMT StatementHandle,
                                           SQLINTEGER Attribute,
                                           SQLPOINTER Value,
                                           SQLINTEGER BufferLength,
                                           SQLINTEGER* StringLength) {
  Line line(*this, "SQLGetStmtAttr");
  line.arg_handle("stmt", StatementHandle).arg("attr", json_int(Attribute));
  const auto ret = inner_->SQLGetStmtAttr(StatementHandle, Attribute, Value, BufferLength, StringLength);
  if (SQL_SUCCEEDED(ret) && Value) {
    if (is_descriptor_attr(Attribute)) {
      const auto desc = *static_cast<SQLHDESC*>(Value);
      if (desc) line.out("desc", json_str(name_new_handle(SQL_HANDLE_DESC, desc)));
    } else {
      int64_t v = 0;
      if (read_sized_int(Value, BufferLength, v)) line.out("value", json_int(v));
    }
  }
  line.finish(ret);
  return ret;
}

SQLRETURN RecordingOdbcApi::SQLCancelHandle(SQLSMALLINT HandleType, SQLHANDLE Handle) {
  Line line(*this, "SQLCancelHandle");
  line.arg("type", json_str(handle_prefix(HandleType))).arg_handle("handle", Handle);
  const auto ret = inner_->SQLCancelHandle(HandleType, Handle);
  line.finish(ret);
  return ret;
}

SQLRETURN RecordingOdbcApi::SQLCancel(SQLHSTMT StatementHandle) {
  Line line(*this, "SQLCancel");
  line.arg_handle("stmt", StatementHandle);
  const auto ret = inner_->SQLCancel(StatementHandle);
  line.finish(ret);
  return ret;
}

SQLRETURN RecordingOdbcApi::SQLFreeStmt(SQLHSTMT StatementHandle, SQLUSMALLINT Option) {
  Line line(*this, "SQLFreeStmt");
  line.arg_handle("stmt", StatementHandle).arg("option", json_int(Option));
  const auto ret = inner_->SQLFreeStmt(StatementHandle, Option);
  line.finish(ret);
  return ret;
}

SQLRETURN RecordingOdbcApi::SQLCloseCursor(SQLHSTMT StatementHandle) {
  Line line(*this, "SQLCloseCursor");
  line.arg_handle("stmt", StatementHandle);
  const auto ret = inner_->SQLCloseCursor(StatementHandle);
  line.finish(ret);
  return ret;
}

// ---------------------------------------------------------------------------------------
// Diagnostics

SQLRETURN RecordingOdbcApi::SQLGetDiagRecW(SQLSMALLINT HandleType,
                                           SQLHANDLE Handle,
                                           SQLSMALLINT RecNumber,
                                           SQLWCHAR* SQLState,
                                           SQLINTEGER* NativeErrorPtr,
                                           SQLWCHAR* MessageText,
                                           SQLSMALLINT BufferLength,
                                           SQLSMALLINT* TextLengthPtr) {
  Line line(*this, "SQLGetDiagRecW");
  line.arg("type", json_str(handle_prefix(HandleType)))
      .arg_handle("handle", Handle)
      .arg("rec", json_int(RecNumber))
      .arg("buffer_len", json_int(BufferLength));
  const auto ret = inner_->SQLGetDiagRecW(
      HandleType, Handle, RecNumber, SQLState, NativeErrorPtr, MessageText, BufferLength, TextLengthPtr);
  if (SQL_SUCCEEDED(ret)) {
    if (SQLState) line.out("state", json_str(utf16_to_utf8(SQLState, 5)));
    if (NativeErrorPtr) line.out("native", json_int(*NativeErrorPtr));
    if (TextLengthPtr) line.out("text_len", json_int(*TextLengthPtr));
    if (MessageText && TextLengthPtr && BufferLength > 0) {
      const int64_t n = std::min<int64_t>(*TextLengthPtr, BufferLength - 1);
      if (n > 0) line.out("message", json_str(utf16_to_utf8(MessageText, n)));
    }
  }
  line.finish(ret);
  return ret;
}

SQLRETURN RecordingOdbcApi::SQLGetDiagField(SQLSMALLINT HandleType,
                                            SQLHANDLE Handle,
                                            SQLSMALLINT RecNumber,
                                            SQLSMALLINT DiagIdentifier,
                                            SQLPOINTER DiagInfo,
                                            SQLSMALLINT BufferLength,
                                            SQLSMALLINT* StringLength) {
  Line line(*this, "SQLGetDiagField");
  line.arg("type", json_str(handle_prefix(HandleType)))
      .arg_handle("handle", Handle)
      .arg("rec", json_int(RecNumber))
      .arg("field", json_int(DiagIdentifier));
  const auto ret =
      inner_->SQLGetDiagField(HandleType, Handle, RecNumber, DiagIdentifier, DiagInfo, BufferLength, StringLength);
  if (SQL_SUCCEEDED(ret) && DiagInfo) {
    int64_t v = 0;
    if (BufferLength < 0 && read_sized_int(DiagInfo, BufferLength, v)) {
      line.out("value", json_int(v));
    } else if (StringLength && BufferLength > 0 && *StringLength >= 0) {
      // string fields report their length in bytes
      const int64_t bytes = std::min<int64_t>(*StringLength, BufferLength - static_cast<int64_t>(sizeof(SQLWCHAR)));
      if (bytes > 0) {
        line.out("text", json_str(utf16_to_utf8(static_cast<const SQLWCHAR*>(DiagInfo),
                                                bytes / static_cast<int64_t>(sizeof(SQLWCHAR)))));
      }
    }
  }
  line.finish(ret);
  return ret;
}

std::vector<DiagnosticInfo> RecordingOdbcApi::GetDiagnostics() const {
  return inner_->GetDiagnostics();
}

void RecordingOdbcApi::ClearDiagnostics() {
  inner_->ClearDiagnostics();
}

}  // namespace mssql
