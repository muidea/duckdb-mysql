#define DUCKDB_BUILD_LOADABLE_EXTENSION
#include "duckdb.hpp"

#include "mysql_connection_pool.hpp"
#include "mysql_scanner.hpp"
#include "fqe_fetch_metrics.hpp"
#include "mysql_storage.hpp"
#include "mysql_scanner_extension.hpp"
#include "mysql_temporal_utils.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/main/attached_database.hpp"
#include "storage/mysql_catalog.hpp"
#include "storage/mysql_optimizer.hpp"
#include "duckdb/parser/parsed_data/create_collation_info.hpp"
#include "duckdb/common/vector_operations/unary_executor.hpp"
#include "duckdb/common/exception/conversion_exception.hpp"

#include <mutex>

using namespace duckdb;

// Fixed-point source text must retain numeric order in local comparisons.
static void ExactDecimalKey(DataChunk &args, ExpressionState &, Vector &result) {
	UnaryExecutor::Execute<string_t, string_t>(args.data[0], result, args.size(), [&](string_t input) {
		auto text = input.GetString();
		bool negative = !text.empty() && text[0] == '-';
		idx_t start = (!text.empty() && (text[0] == '-' || text[0] == '+')) ? 1 : 0;
		string digits;
		idx_t scale = 0;
		bool dot = false;
		for (idx_t i = start; i < text.size(); i++) {
			auto c = text[i];
			if (c == '.' && !dot) { dot = true; continue; }
			if (c < '0' || c > '9') { throw ConversionException("Invalid exact MySQL decimal"); }
			digits += c;
			if (dot) { scale++; }
		}
		if (digits.empty() || scale > 30 || digits.size() > 65) {
			throw ConversionException("Exact MySQL decimal exceeds precision/scale");
		}
		digits.append(30 - scale, '0');
		digits.insert(0, 95 - digits.size(), '0');
		bool zero = digits.find_first_not_of('0') == string::npos;
		if (negative && !zero) {
			for (auto &c : digits) { c = '9' - (c - '0'); }
		}
		return StringVector::AddString(result, string(1, zero ? '1' : (negative ? '0' : '2')) + digits);
	});
}

static unique_ptr<FunctionData> BindExactDecimalKey(BindScalarFunctionInput &input) {
	auto &arguments = input.GetArguments();
	if (arguments.size() != 1 || arguments[0]->GetReturnType().id() != LogicalTypeId::VARCHAR) {
		throw BinderException("Exact MySQL decimal collation requires a string input");
	}
	// Keep the scanner alias on symbolic parameters. Casting it to plain
	// VARCHAR invalidates DuckDB's shared parameter type during comparisons.
	input.GetBoundFunction().GetArguments()[0] = arguments[0]->GetReturnType();
	return nullptr;
}

static void SetMySQLDebugQueryPrint(ClientContext &context, SetScope scope, Value &parameter) {
	MySQLConnection::DebugSetPrintQueries(BooleanValue::Get(parameter));
}

static void SetMySQLSessionTimeZone(ClientContext &context, SetScope scope, Value &parameter) {
	if (!parameter.IsNull()) {
		auto tz = parameter.ToString();
		if (!IsAllowedMySQLSessionTimeZone(tz)) {
			throw InvalidInputException(
			    "mysql_session_time_zone must remain UTC ('+00:00' or empty); non-UTC session time zones would diverge "
			    "from UTC TIMESTAMP encoding. Set DuckDB/client TimeZone instead.");
		}
	}
	MySQLClearCacheFunction::ClearCacheOnSetting(context, scope, parameter);
}

template <typename Fn>
static void ForEachMySQLCatalog(ClientContext &context, Fn &&fn) {
	auto databases = DatabaseManager::Get(context).GetDatabases(context);
	for (auto &db_ref : databases) {
		auto &db = *db_ref;
		auto &catalog = db.GetCatalog();
		if (catalog.GetCatalogType() != "mysql") {
			continue;
		}
		fn(catalog.Cast<MySQLCatalog>());
	}
}

static void ValidatePoolSize(ClientContext &context, SetScope scope, Value &parameter) {
	auto new_size = parameter.GetValue<uint64_t>();
	if (new_size == 0) {
		Value acquire_mode_val;
		if (context.TryGetCurrentSetting("mysql_pool_acquire_mode", acquire_mode_val)) {
			auto mode = StringUtil::Lower(acquire_mode_val.ToString());
			if (mode != "force") {
				throw InvalidInputException(
				    "mysql_pool_size=0 (pooling disabled) requires mysql_pool_acquire_mode='force'");
			}
		}
	}
}

static void ValidatePoolAcquireMode(ClientContext &context, SetScope scope, Value &parameter) {
	auto mode = StringUtil::Lower(parameter.ToString());
	if (mode != "force" && mode != "wait" && mode != "try") {
		throw InvalidInputException("mysql_pool_acquire_mode must be 'force', 'wait', or 'try'");
	}
	if (mode != "force") {
		Value pool_size_val;
		if (context.TryGetCurrentSetting("mysql_pool_size", pool_size_val)) {
			auto pool_size = pool_size_val.GetValue<uint64_t>();
			if (pool_size == 0) {
				throw InvalidInputException(
				    "mysql_pool_acquire_mode='%s' requires mysql_pool_size > 0 (pooling enabled)", mode);
			}
		}
	}
}

static void SetMySQLPoolSize(ClientContext &context, SetScope scope, Value &parameter) {
	ValidatePoolSize(context, scope, parameter);
	if (scope == SetScope::LOCAL) {
		throw InvalidInputException("mysql_pool_size can only be set globally");
	}
	auto new_max = parameter.GetValue<uint64_t>();
	ForEachMySQLCatalog(context, [&](MySQLCatalog &catalog) { catalog.GetConnectionPool().SetMaxConnections(new_max); });
	auto &config = DBConfig::GetConfig(context);
	config.SetOption("mysql_pool_size", parameter);
}

static void SetMySQLPoolAcquireMode(ClientContext &context, SetScope scope, Value &parameter) {
	ValidatePoolAcquireMode(context, scope, parameter);
	if (scope == SetScope::LOCAL) {
		throw InvalidInputException("mysql_pool_acquire_mode can only be set globally");
	}
	auto mode = StringUtil::Lower(parameter.ToString());
	ForEachMySQLCatalog(context, [&](MySQLCatalog &catalog) { catalog.GetConnectionPool().SetAcquireMode(mode); });
	auto &config = DBConfig::GetConfig(context);
	config.SetOption("mysql_pool_acquire_mode", Value(mode));
}

static void SetMySQLPoolWaitTimeoutMillis(ClientContext &context, SetScope scope, Value &parameter) {
	if (scope == SetScope::LOCAL) {
		throw InvalidInputException("mysql_pool_wait_timeout_millis can only be set globally");
	}
	auto timeout_millis = parameter.GetValue<uint64_t>();
	ForEachMySQLCatalog(context,
	                    [&](MySQLCatalog &catalog) { catalog.GetConnectionPool().SetWaitTimeoutMillis(timeout_millis); });
	auto &config = DBConfig::GetConfig(context);
	config.SetOption("mysql_pool_wait_timeout_millis", parameter);
}

static void SetMySQLPoolThreadLocalCache(ClientContext &context, SetScope scope, Value &parameter) {
	if (scope == SetScope::LOCAL) {
		throw InvalidInputException("mysql_pool_enable_thread_local_cache can only be set globally");
	}
	auto enabled = BooleanValue::Get(parameter);
	ForEachMySQLCatalog(context,
	                    [&](MySQLCatalog &catalog) { catalog.GetConnectionPool().SetThreadLocalCacheEnabled(enabled); });
	auto &config = DBConfig::GetConfig(context);
	config.SetOption("mysql_pool_enable_thread_local_cache", parameter);
}

static void ValidateUnitInterval(ClientContext &context, SetScope scope, Value &parameter) {
	auto val = parameter.GetValue<double>();
	if (val < 0.0 || val > 1.0) {
		throw InvalidInputException("Value must be between 0.0 and 1.0, got %f", val);
	}
}

unique_ptr<BaseSecret> CreateMySQLSecretFunction(ClientContext &, CreateSecretInput &input) {
	// apply any overridden settings
	vector<string> prefix_paths;
	auto result = make_uniq<KeyValueSecret>(prefix_paths, "mysql", "config", input.name);
	for (const auto &named_param : input.options) {
		auto lower_name = StringUtil::Lower(named_param.first);

		if (lower_name == "host") {
			result->secret_map["host"] = named_param.second.ToString();
		} else if (lower_name == "user") {
			result->secret_map["user"] = named_param.second.ToString();
		} else if (lower_name == "database") {
			result->secret_map["database"] = named_param.second.ToString();
		} else if (lower_name == "password") {
			result->secret_map["password"] = named_param.second.ToString();
		} else if (lower_name == "port") {
			result->secret_map["port"] = named_param.second.ToString();
		} else if (lower_name == "socket") {
			result->secret_map["socket"] = named_param.second.ToString();
		} else if (lower_name == "ssl_mode") {
			result->secret_map["ssl_mode"] = named_param.second.ToString();
		} else if (lower_name == "ssl_ca") {
			result->secret_map["ssl_ca"] = named_param.second.ToString();
		} else if (lower_name == "ssl_capath") {
			result->secret_map["ssl_capath"] = named_param.second.ToString();
		} else if (lower_name == "ssl_cert") {
			result->secret_map["ssl_cert"] = named_param.second.ToString();
		} else if (lower_name == "ssl_cipher") {
			result->secret_map["ssl_cipher"] = named_param.second.ToString();
		} else if (lower_name == "ssl_crl") {
			result->secret_map["ssl_crl"] = named_param.second.ToString();
		} else if (lower_name == "ssl_crlpath") {
			result->secret_map["ssl_crlpath"] = named_param.second.ToString();
		} else if (lower_name == "ssl_key") {
			result->secret_map["ssl_key"] = named_param.second.ToString();
		} else {
			throw InternalException("Unknown named parameter passed to CreateMySQLSecretFunction: " + lower_name);
		}
	}

	//! Set redact keys
	result->redact_keys = {"password"};
	return std::move(result);
}

void SetMySQLSecretParameters(CreateSecretFunction &function) {
	function.named_parameters["host"] = LogicalType::VARCHAR;
	function.named_parameters["port"] = LogicalType::VARCHAR;
	function.named_parameters["password"] = LogicalType::VARCHAR;
	function.named_parameters["user"] = LogicalType::VARCHAR;
	function.named_parameters["database"] = LogicalType::VARCHAR;
	function.named_parameters["socket"] = LogicalType::VARCHAR;
	function.named_parameters["ssl_mode"] = LogicalType::VARCHAR;
	function.named_parameters["ssl_ca"] = LogicalType::VARCHAR;
	function.named_parameters["ssl_capath"] = LogicalType::VARCHAR;
	function.named_parameters["ssl_cert"] = LogicalType::VARCHAR;
	function.named_parameters["ssl_cipher"] = LogicalType::VARCHAR;
	function.named_parameters["ssl_crl"] = LogicalType::VARCHAR;
	function.named_parameters["ssl_crlpath"] = LogicalType::VARCHAR;
	function.named_parameters["ssl_key"] = LogicalType::VARCHAR;
}

namespace duckdb {
void RegisterMySQLGuardedCRUD(ExtensionLoader &loader);
void RegisterMySQLDDLMetadata(ExtensionLoader &loader);
void RegisterMySQLGuardedDDL(ExtensionLoader &loader);
}

static void LoadInternal(ExtensionLoader &loader) {
	ScalarFunction decimal_key(Identifier("mysql_exact_decimal"), {LogicalType::VARCHAR}, LogicalType::VARCHAR,
	                           ExactDecimalKey, BindExactDecimalKey);
	decimal_key.SetCollationHandling(FunctionCollationHandling::IGNORE_COLLATIONS);
	CreateCollationInfo exact_decimal(Identifier("mysql_exact_decimal"), decimal_key, false, false);
	loader.RegisterCollation(exact_decimal);
#ifdef MYSQL_GUARDED_CRUD
    RegisterMySQLGuardedCRUD(loader);
    RegisterMySQLDDLMetadata(loader);
    RegisterMySQLGuardedDDL(loader);
#endif
	static std::once_flag mysql_library_init_once;
	std::call_once(mysql_library_init_once, []() { mysql_library_init(0, NULL, NULL); });
	TableFunctionSet clear_cache_set("mysql_clear_cache");
	clear_cache_set.AddFunction(MySQLClearCacheFunction(false));
	clear_cache_set.AddFunction(MySQLClearCacheFunction(true));
	loader.RegisterFunction(clear_cache_set);

	MySQLExecuteFunction execute_function;
	loader.RegisterFunction(execute_function);

	MySQLQueryFunction query_function;
	loader.RegisterFunction(query_function);
	static auto bind_fn = +[](ClientContext &, TableFunctionBindInput &, vector<LogicalType> &return_types,
	                          vector<Identifier> &names) -> unique_ptr<FunctionData> {
		names = {Identifier("rows_fetched"), Identifier("bytes_fetched")};
		return_types = {LogicalType::BIGINT, LogicalType::BIGINT};
		return make_uniq<FQEFetchMetricsBindData>("fqe_mysql_fetch_metrics");
	};
	RegisterFQEFetchMetricsFunction(loader, "mysql_fetch_metrics", bind_fn);

	MySQLExplainFederatedFunction explain_federated_function;
	loader.RegisterFunction(explain_federated_function);

	MySQLDebugExecutionPlanFunction debug_plan_function;
	loader.RegisterFunction(debug_plan_function);

	SecretType secret_type;
	secret_type.name = "mysql";
	secret_type.deserializer = KeyValueSecret::Deserialize<KeyValueSecret>;
	secret_type.default_provider = "config";

	loader.RegisterSecretType(secret_type);

	CreateSecretFunction mysql_secret_function = {"mysql", "config", CreateMySQLSecretFunction};
	SetMySQLSecretParameters(mysql_secret_function);
	loader.RegisterFunction(mysql_secret_function);

	auto &db = loader.GetDatabaseInstance();

	dbconnector::pool::ConnectionPoolConfig default_pool_config;
	default_pool_config.acquire_mode = dbconnector::pool::AcquireMode::WAIT;
	default_pool_config.tl_cache_enabled = true;
	auto &config = DBConfig::GetConfig(db);
	StorageExtension::Register(config, "mysql_scanner", make_shared_ptr<MySQLStorageExtension>());

	config.AddExtensionOption("mysql_experimental_filter_pushdown",
	                          "Whether or not to use filter pushdown (currently experimental)", LogicalType::BOOLEAN,
	                          Value::BOOLEAN(true));
	config.AddExtensionOption("mysql_debug_show_queries", "DEBUG SETTING: print all queries sent to MySQL to stdout",
	                          LogicalType::BOOLEAN, Value::BOOLEAN(false), SetMySQLDebugQueryPrint);
	config.AddExtensionOption("mysql_tinyint1_as_boolean", "Whether or not to convert TINYINT(1) columns to BOOLEAN",
	                          LogicalType::BOOLEAN, Value::BOOLEAN(true), MySQLClearCacheFunction::ClearCacheOnSetting);
	config.AddExtensionOption("mysql_bit1_as_boolean", "Whether or not to convert BIT(1) columns to BOOLEAN",
	                          LogicalType::BOOLEAN, Value::BOOLEAN(true), MySQLClearCacheFunction::ClearCacheOnSetting);
	config.AddExtensionOption("mysql_session_time_zone",
	                          "Session time zone for MySQL connections (locked to UTC / '+00:00')",
	                          LogicalType::VARCHAR, Value(""), SetMySQLSessionTimeZone);
	config.AddExtensionOption("mysql_time_as_time", "Whether or not to convert MySQL's TIME columns to DuckDB's TIME",
	                          LogicalType::BOOLEAN, Value::BOOLEAN(true),
	                          MySQLClearCacheFunction::ClearCacheOnSetting);
	config.AddExtensionOption("mysql_incomplete_dates_as_nulls",
	                          "Whether to return DATEs with zero month or day as NULLs", LogicalType::BOOLEAN,
	                          Value::BOOLEAN(false), MySQLClearCacheFunction::ClearCacheOnSetting);
	config.AddExtensionOption("mysql_enable_transactions",
	                          "Whether to run 'START TRANSACTION'/'COMMIT'/'ROLLBACK' on MySQL connections",
	                          LogicalType::BOOLEAN, Value::BOOLEAN(true), MySQLClearCacheFunction::ClearCacheOnSetting);
	config.AddExtensionOption(
	    "mysql_pool_size",
	    "Maximum number of connections per MySQL catalog (default: min(cpu_count, 4 <= cpu_count * 1.5 <= 32))",
	    LogicalType::UBIGINT, Value::UBIGINT(default_pool_config.max_connections), SetMySQLPoolSize);
	config.AddExtensionOption("mysql_pool_wait_timeout_millis",
	                          "Timeout in milliseconds when waiting for a connection from the pool (default: 30000)",
	                          LogicalType::UBIGINT, Value::UBIGINT(default_pool_config.wait_timeout_millis),
	                          SetMySQLPoolWaitTimeoutMillis);
	config.AddExtensionOption("mysql_pool_connection_max_lifetime_millis",
	                          "Maximum age in milliseconds of a pooled connection since it was first opened. When "
	                          "exceeded, the connection is closed instead of being returned to the cache (default: 0 - "
	                          "disabled)",
	                          LogicalType::UBIGINT, Value::UBIGINT(default_pool_config.max_lifetime_millis));
	config.AddExtensionOption("mysql_pool_connection_idle_timeout_millis",
	                          "Maximum time in milliseconds a connection can sit idle in the cache before being closed "
	                          "(default: 60000 - disabled)",
	                          LogicalType::UBIGINT, Value::UBIGINT(default_pool_config.idle_timeout_millis));
	config.AddExtensionOption("mysql_pool_enable_reaper_thread",
	                          "Whether to run a dedicated thread that periodically scans the pool and removes expired "
	                          "connections (default: true)",
	                          LogicalType::BOOLEAN, Value::BOOLEAN(default_pool_config.start_reaper_thread));
	config.AddExtensionOption(
	    "mysql_pool_acquire_mode",
	    "How to acquire connections from the pool: 'force' (always connect, ignore pool limit), "
	    "'wait' (block until available), 'try' (fail immediately if unavailable) (default: force)",
	    LogicalType::VARCHAR, Value(dbconnector::pool::AcquireModeHelpers::ToString(default_pool_config.acquire_mode)),
	    SetMySQLPoolAcquireMode);
	config.AddExtensionOption(
	    "mysql_pool_enable_thread_local_cache",
	    "Enable thread-local connection caching for faster same-thread connection reuse (default: false)",
	    LogicalType::BOOLEAN, Value::BOOLEAN(default_pool_config.tl_cache_enabled), SetMySQLPoolThreadLocalCache);
	config.AddExtensionOption("mysql_compression_aware_costs",
	                          "Apply compression ratios when estimating transfer costs (default: true)",
	                          LogicalType::BOOLEAN, Value::BOOLEAN(true));
	config.AddExtensionOption("mysql_compression_ratio",
	                          "Compression ratio for transfer cost estimation (default: 0.7)", LogicalType::DOUBLE,
	                          Value::DOUBLE(0.7), ValidateUnitInterval);
	config.AddExtensionOption("mysql_push_threshold_with_index",
	                          "Selectivity threshold for pushing filters with index support (default: 0.5)",
	                          LogicalType::DOUBLE, Value::DOUBLE(0.5), ValidateUnitInterval);
	config.AddExtensionOption("mysql_push_threshold_no_index",
	                          "Selectivity threshold for pushing filters without index support (default: 0.3)",
	                          LogicalType::DOUBLE, Value::DOUBLE(0.3), ValidateUnitInterval);
	config.AddExtensionOption("mysql_hint_injection_enabled",
	                          "Inject MySQL optimizer hints when statistics appear stale (default: false)",
	                          LogicalType::BOOLEAN, Value::BOOLEAN(false));
	config.AddExtensionOption("mysql_hint_staleness_threshold",
	                          "Staleness score threshold for injecting optimizer hints (default: 0.5)",
	                          LogicalType::DOUBLE, Value::DOUBLE(0.5), ValidateUnitInterval);
	config.AddExtensionOption("mysql_adaptive_replan_enabled",
	                          "Enable adaptive execution strategy based on actual vs estimated rows (default: true)",
	                          LogicalType::BOOLEAN, Value::BOOLEAN(true));
	config.AddExtensionOption("mysql_explain_validation_enabled",
	                          "Validate MySQL execution plans with EXPLAIN (default: false)", LogicalType::BOOLEAN,
	                          Value::BOOLEAN(false));
	config.AddExtensionOption("mysql_query_timeout_enabled",
	                          "Add MAX_EXECUTION_TIME hint to MySQL queries for safety (default: true)",
	                          LogicalType::BOOLEAN, Value::BOOLEAN(true));
	config.AddExtensionOption("mysql_query_timeout_min_ms", "Minimum query timeout in milliseconds (default: 5000)",
	                          LogicalType::UBIGINT, Value::UBIGINT(5000));
	config.AddExtensionOption("mysql_query_timeout_max_ms", "Maximum query timeout in milliseconds (default: 300000)",
	                          LogicalType::UBIGINT, Value::UBIGINT(300000));
	config.AddExtensionOption("mysql_sql_buffer_result",
	                          "Add SQL_BUFFER_RESULT for large result sets to release row locks faster (default: true)",
	                          LogicalType::BOOLEAN, Value::BOOLEAN(true));
	config.AddExtensionOption("mysql_aggregate_pushdown_enabled",
	                          "Push aggregate functions (COUNT, SUM, etc.) to MySQL (default: true)",
	                          LogicalType::BOOLEAN, Value::BOOLEAN(true));
	config.AddExtensionOption("mysql_order_pushdown_enabled",
	                          "Push ORDER BY and LIMIT clauses to MySQL (default: true)", LogicalType::BOOLEAN,
	                          Value::BOOLEAN(true));
	config.AddExtensionOption("mysql_skip_network_calibration",
	                          "Skip MySQL connection pool latency/bandwidth calibration probes (default: false)",
	                          LogicalType::BOOLEAN, Value::BOOLEAN(false));
	OptimizerExtension mysql_optimizer;
	mysql_optimizer.optimize_function = MySQLOptimizer::Optimize;
	OptimizerExtension::Register(config, std::move(mysql_optimizer));
}

void MysqlScannerExtension::Load(ExtensionLoader &loader) {
	LoadInternal(loader);
}

extern "C" {

DUCKDB_CPP_EXTENSION_ENTRY(mysql_scanner, loader) {
	LoadInternal(loader);
}
}
