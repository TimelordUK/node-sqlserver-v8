// RecordingOdbcApi: what it writes for each call, driven by the gmock ODBC api.

#include <platform.h>
#include <odbc/recording_odbc_api.h>

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "mock_odbc_api.h"

using namespace mssql;
using ::testing::_;
using ::testing::DoAll;
using ::testing::Return;
using ::testing::SetArgPointee;

namespace {

std::vector<SQLWCHAR> wide(const std::string& s) {
  std::vector<SQLWCHAR> w(s.begin(), s.end());
  w.push_back(0);
  return w;
}

class RecordingOdbcApiTest : public ::testing::Test {
 protected:
  void SetUp() override {
    const auto* info = ::testing::UnitTest::GetInstance()->current_test_info();
    path_ = (std::filesystem::temp_directory_path() /
             (std::string("msnodesqlv8-trace-") + info->name() + ".jsonl"))
                .string();
    mock_ = std::make_shared<::testing::NiceMock<MockOdbcApi>>();
    recorder_ = std::make_shared<RecordingOdbcApi>(mock_, path_, 16);
    ASSERT_TRUE(recorder_->is_open());
  }

  void TearDown() override {
    recorder_.reset();
    std::error_code ec;
    std::filesystem::remove(path_, ec);
  }

  // The call lines written so far (the header line is skipped).
  std::vector<std::string> lines() const {
    std::ifstream in(path_);
    std::vector<std::string> out;
    std::string line;
    bool header = true;
    while (std::getline(in, line)) {
      if (header) {
        header = false;
        continue;
      }
      out.push_back(line);
    }
    return out;
  }

  std::string last() const {
    const auto all = lines();
    return all.empty() ? std::string() : all.back();
  }

  // Allocates a handle of the given type through the recorder, served as `address`.
  SQLHANDLE alloc(SQLSMALLINT type, SQLHANDLE parent, uintptr_t address) {
    const auto h = reinterpret_cast<SQLHANDLE>(address);
    EXPECT_CALL(*mock_, SQLAllocHandle(type, parent, _))
        .WillOnce(DoAll(SetArgPointee<2>(h), Return(SQL_SUCCESS)));
    SQLHANDLE out = nullptr;
    recorder_->SQLAllocHandle(type, parent, &out);
    return out;
  }

  std::string path_;
  std::shared_ptr<::testing::NiceMock<MockOdbcApi>> mock_;
  std::shared_ptr<RecordingOdbcApi> recorder_;
};

TEST_F(RecordingOdbcApiTest, EveryLineIsOneJsonObjectWithSeqFnAndRet) {
  const auto env = alloc(SQL_HANDLE_ENV, nullptr, 0x10);
  alloc(SQL_HANDLE_DBC, env, 0x20);
  const auto all = lines();
  ASSERT_EQ(all.size(), 2u);
  EXPECT_THAT(all[0], ::testing::StartsWith("{\"seq\":1,"));
  EXPECT_THAT(all[1], ::testing::StartsWith("{\"seq\":2,"));
  for (const auto& l : all) {
    EXPECT_EQ(l.back(), '}');
    EXPECT_THAT(l, ::testing::HasSubstr("\"fn\":\"SQLAllocHandle\""));
    EXPECT_THAT(l, ::testing::HasSubstr("\"ret\":\"SQL_SUCCESS\""));
  }
}

TEST_F(RecordingOdbcApiTest, HandlesAreNamedNotPrinted) {
  const auto env = alloc(SQL_HANDLE_ENV, nullptr, 0x1000);
  const auto dbc = alloc(SQL_HANDLE_DBC, env, 0x2000);
  const auto stmt = alloc(SQL_HANDLE_STMT, dbc, 0x3000);
  EXPECT_THAT(last(), ::testing::HasSubstr("\"parent\":\"dbc#1\""));
  EXPECT_THAT(last(), ::testing::HasSubstr("\"handle\":\"stmt#1\""));

  recorder_->SQLExecute(stmt);
  EXPECT_THAT(last(), ::testing::HasSubstr("\"stmt\":\"stmt#1\""));
  EXPECT_THAT(last(), ::testing::Not(::testing::HasSubstr("3000")));
}

TEST_F(RecordingOdbcApiTest, AFreedAddressHandedOutAgainGetsANewName) {
  const auto dbc = alloc(SQL_HANDLE_DBC, nullptr, 0x2000);
  const auto stmt = alloc(SQL_HANDLE_STMT, dbc, 0x3000);
  recorder_->SQLFreeHandle(SQL_HANDLE_STMT, stmt);
  EXPECT_THAT(last(), ::testing::HasSubstr("\"handle\":\"stmt#1\""));

  const auto again = alloc(SQL_HANDLE_STMT, dbc, 0x3000);
  EXPECT_EQ(again, stmt);
  EXPECT_THAT(last(), ::testing::HasSubstr("\"handle\":\"stmt#2\""));
}

// What #534 needs to see: the SQL type, size and C type the bind chose, and the value.
TEST_F(RecordingOdbcApiTest, BindParameterRecordsTypesSizeAndValue) {
  const auto stmt = alloc(SQL_HANDLE_STMT, nullptr, 0x3000);
  std::string value = "hello";
  SQLLEN ind = static_cast<SQLLEN>(value.size());
  recorder_->SQLBindParameter(stmt, 2, SQL_PARAM_INPUT, SQL_C_CHAR, SQL_VARCHAR, 0, 0,
                              value.data(), static_cast<SQLLEN>(value.size()), &ind);
  const auto l = last();
  EXPECT_THAT(l, ::testing::HasSubstr("\"param\":2"));
  EXPECT_THAT(l, ::testing::HasSubstr("\"c_type\":1"));
  EXPECT_THAT(l, ::testing::HasSubstr("\"sql_type\":12"));
  EXPECT_THAT(l, ::testing::HasSubstr("\"column_size\":0"));
  EXPECT_THAT(l, ::testing::HasSubstr("\"ind\":5"));
  EXPECT_THAT(l, ::testing::HasSubstr("\"value\":{\"bytes\":5,\"text\":\"hello\"}"));
}

TEST_F(RecordingOdbcApiTest, DataValuesAreCappedAtMaxBytes) {
  const auto stmt = alloc(SQL_HANDLE_STMT, nullptr, 0x3000);
  std::string value(40, 'x');
  SQLLEN ind = 40;
  recorder_->SQLBindParameter(stmt, 1, SQL_PARAM_INPUT, SQL_C_BINARY, SQL_VARBINARY, 40, 0,
                              value.data(), 40, &ind);
  // the recorder was made with max_bytes 16: 16 bytes of 'x' (0x78) as hex, marked truncated
  std::string hex;
  for (int i = 0; i < 16; ++i) hex += "78";
  EXPECT_THAT(last(), ::testing::HasSubstr("\"bytes\":40,\"hex\":\"" + hex + "\",\"truncated\":true"));
}

// SQL_NO_TOTAL: the driver filled the whole buffer except the terminator.
TEST_F(RecordingOdbcApiTest, GetDataWithNoTotalRecordsTheFilledPart) {
  const auto stmt = alloc(SQL_HANDLE_STMT, nullptr, 0x3000);
  EXPECT_CALL(*mock_, SQLGetData(_, 1, SQL_C_WCHAR, _, 10, _))
      .WillOnce([](SQLHSTMT, SQLUSMALLINT, SQLSMALLINT, SQLPOINTER target, SQLLEN, SQLLEN* ind) {
        auto* w = static_cast<SQLWCHAR*>(target);
        for (int i = 0; i < 4; ++i) w[i] = 'a' + i;
        w[4] = 0;
        *ind = SQL_NO_TOTAL;
        return SQL_SUCCESS_WITH_INFO;
      });
  SQLWCHAR buffer[5] = {};
  SQLLEN ind = 0;
  recorder_->SQLGetData(stmt, 1, SQL_C_WCHAR, buffer, sizeof(buffer), &ind);
  const auto l = last();
  EXPECT_THAT(l, ::testing::HasSubstr("\"ind\":-4"));
  EXPECT_THAT(l, ::testing::HasSubstr("\"value\":{\"bytes\":8,\"text\":\"abcd\"}"));
  EXPECT_THAT(l, ::testing::HasSubstr("\"ret\":\"SQL_SUCCESS_WITH_INFO\""));
}

// Integer attributes travel in the pointer argument, sometimes beside a positive length
// (SQL_DESC_TYPE is set that way): the recorder must print them, never read through them.
TEST_F(RecordingOdbcApiTest, IntegerSetterValuesAreNeverDereferenced) {
  const auto desc = reinterpret_cast<SQLHDESC>(0x4000);
  recorder_->SQLSetDescField(desc, 1, SQL_DESC_TYPE, reinterpret_cast<SQLPOINTER>(5), 4);
  EXPECT_THAT(last(), ::testing::HasSubstr("\"field\":1002,\"len\":4,\"value\":5"));
  recorder_->SQLSetStmtAttrW(desc, SQL_ATTR_QUERY_TIMEOUT, reinterpret_cast<SQLPOINTER>(30), SQL_IS_UINTEGER);
  EXPECT_THAT(last(), ::testing::HasSubstr("\"value\":30"));
}

TEST_F(RecordingOdbcApiTest, SqlTextIsRecorded) {
  const auto stmt = alloc(SQL_HANDLE_STMT, nullptr, 0x3000);
  auto sql = wide("select 1 as \"x\"");
  recorder_->SQLExecDirectW(stmt, sql.data(), SQL_NTS);
  EXPECT_THAT(last(), ::testing::HasSubstr("\"sql\":\"select 1 as \\\"x\\\"\""));
}

TEST(RecordingRedactTest, PasswordsAreMasked) {
  EXPECT_EQ(RecordingOdbcApi::RedactConnectionString(
                "Driver={ODBC Driver 18 for SQL Server};Server=db;UID=sa;PWD=secret;Database=node"),
            "Driver={ODBC Driver 18 for SQL Server};Server=db;UID=sa;PWD=***;Database=node");
  EXPECT_EQ(RecordingOdbcApi::RedactConnectionString("Server=db; Password = {se;cr}}et};Encrypt=no"),
            "Server=db; Password =***;Encrypt=no");
  EXPECT_EQ(RecordingOdbcApi::RedactConnectionString("pwd=x"), "pwd=***");
}

}  // namespace
