#include "storage/mysql_transaction.hpp"

#include "duckdb/parser/parsed_data/create_view_info.hpp"
#include "duckdb/catalog/catalog_entry/index_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/view_catalog_entry.hpp"

#include "mysql_result.hpp"
#include "mysql_types.hpp"
#include "storage/mysql_catalog.hpp"

namespace duckdb {

MySQLTransaction::MySQLTransaction(MySQLCatalog &mysql_catalog, TransactionManager &manager, ClientContext &context)
    : Transaction(manager, context), catalog(mysql_catalog),
      transaction_state(MySQLTransactionState::TRANSACTION_NOT_YET_STARTED), access_mode(mysql_catalog.access_mode) {

	const auto &caps = mysql_catalog.GetBackendCapabilities();
	if (caps.IsStarRocksLegacy() || !caps.supports_transactions) {
		this->transactions_enabled = false;
	} else {
		Value mysql_enable_transactions;
		if (context.TryGetCurrentSetting("mysql_enable_transactions", mysql_enable_transactions)) {
			this->transactions_enabled = BooleanValue::Get(mysql_enable_transactions);
		}
	}

	Value mysql_session_time_zone;
	if (context.TryGetCurrentSetting("mysql_session_time_zone", mysql_session_time_zone)) {
		time_zone = mysql_session_time_zone.ToString();
	}

	acquire_mode = MySQLConnectionPool::GetAcquireMode(context);
}

MySQLTransaction::~MySQLTransaction() = default;

void MySQLTransaction::Start() {
	lock_guard<mutex> l(transaction_lock);
	transaction_state = MySQLTransactionState::TRANSACTION_NOT_YET_STARTED;
}

void MySQLTransaction::Commit() {
	lock_guard<mutex> l(transaction_lock);
	if (transactions_enabled && transaction_state == MySQLTransactionState::TRANSACTION_STARTED) {
		transaction_state = MySQLTransactionState::TRANSACTION_FINISHED;
		try {
			pooled_connection.GetConnection().Execute("COMMIT");
		} catch (...) {
			pooled_connection.Invalidate();
			throw;
		}
	}
}

void MySQLTransaction::Rollback() {
	lock_guard<mutex> l(transaction_lock);
	if (transactions_enabled && transaction_state == MySQLTransactionState::TRANSACTION_STARTED) {
		transaction_state = MySQLTransactionState::TRANSACTION_FINISHED;
		try {
			pooled_connection.GetConnection().Execute("ROLLBACK");
		} catch (...) {
			pooled_connection.Invalidate();
			throw;
		}
	}
}

void MySQLTransaction::EnsureConnection() {
	if (pooled_connection) {
		return;
	}
	pooled_connection = catalog.GetConnectionPool().Acquire(acquire_mode, time_zone);
}

MySQLConnection &MySQLTransaction::GetConnection() {
	lock_guard<mutex> l(transaction_lock);
	EnsureConnection();

	auto ctx = context.lock();
	if (ctx) {
		pooled_connection.GetConnection().SetTypeConfig(MySQLTypeConfig(*ctx));
	}

	if (transactions_enabled && transaction_state == MySQLTransactionState::TRANSACTION_NOT_YET_STARTED) {
		string query = "START TRANSACTION";
		if (access_mode == AccessMode::READ_ONLY) {
			query += " READ ONLY";
		}
		try {
			pooled_connection.GetConnection().Execute(query);
			transaction_state = MySQLTransactionState::TRANSACTION_STARTED;
		} catch (...) {
			pooled_connection.Invalidate();
			throw;
		}
	}
	return pooled_connection.GetConnection();
}

unique_ptr<MySQLResultReader> MySQLTransaction::Query(const string &query) {
	lock_guard<mutex> l(transaction_lock);
	EnsureConnection();
	auto &con = pooled_connection.GetConnection();
	auto ctx = context.lock();
	if (ctx) {
		con.SetTypeConfig(MySQLTypeConfig(*ctx));
	}

	auto run_query = [&]() -> unique_ptr<MySQLResultReader> {
		if (!catalog.GetBackendCapabilities().supports_prepared_statement) {
			return con.QueryText(query);
		}
		return con.Query(query, MySQLResultStreaming::FORCE_MATERIALIZATION);
	};

	if (transactions_enabled && transaction_state == MySQLTransactionState::TRANSACTION_NOT_YET_STARTED) {
		string transaction_start = "START TRANSACTION";
		if (access_mode == AccessMode::READ_ONLY) {
			transaction_start += " READ ONLY";
		}
		try {
			con.Execute(transaction_start);
			transaction_state = MySQLTransactionState::TRANSACTION_STARTED;
			return run_query();
		} catch (...) {
			pooled_connection.Invalidate();
			throw;
		}
	}
	try {
		return run_query();
	} catch (...) {
		pooled_connection.Invalidate();
		throw;
	}
}

MySQLTransaction &MySQLTransaction::Get(ClientContext &context, Catalog &catalog) {
	return Transaction::Get(context, catalog).Cast<MySQLTransaction>();
}

} // namespace duckdb
