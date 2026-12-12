#include <odbc/odbc_handles.h>

#include <odbc/connection_handles.h>
#include <odbc/odbc_error.h>

namespace mssql {
// Define the factory implementations with default lambdas
EnvironmentHandleFactory create_environment_handle = [](shared_ptr<IOdbcApi> api) {
  return std::make_shared<OdbcEnvironmentHandleImpl>(std::move(api));
};

ConnectionHandleFactory create_connection_handle = [](shared_ptr<IOdbcApi> api) {
  return std::make_shared<OdbcConnectionHandleImpl>(std::move(api));
};

StatementHandleFactory create_statement_handle = [](shared_ptr<IOdbcApi> api) {
  return std::make_shared<OdbcStatementHandleImpl>(std::move(api));
};

DescriptorHandleFactory create_descriptor_handle = [](shared_ptr<IOdbcApi> api) {
  return std::make_shared<OdbcDescriptorHandleImpl>(std::move(api));
};
}  // namespace mssql
