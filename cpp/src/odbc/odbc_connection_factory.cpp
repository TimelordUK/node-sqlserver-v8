#include <platform.h>
#include <odbc/odbc_connection_factory.h>
#include <common/odbc_common.h>
#include <odbc/iodbc_api.h>
#include <odbc/odbc_connection.h>

// Removed unnecessary #pragma once which should only be used in header files

namespace mssql {
IdFactory OdbcConnectionFactory::idFactory_;

std::shared_ptr<IOdbcConnection> OdbcConnectionFactory::CreateConnection(
    std::shared_ptr<IOdbcEnvironment> environment) {
  return std::make_shared<OdbcConnection>(
      environment, CreateOdbcApi(), idFactory_.getNextId());
}
}  // namespace mssql