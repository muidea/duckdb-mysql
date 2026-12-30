#include "duckdb.hpp"
#include "guarded_source_error.hpp"
#include "guarded_crud_deadline.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/main/attached_database.hpp"
#include "storage/mysql_catalog.hpp"

namespace duckdb {
namespace {
// Fixed diagnostics only; never return SQL, credentials or vendor messages.
struct GuardRejection : public std::exception {
    const char *state;
    const char *stage;
    GuardRejection(const char *state_p, const char *stage_p) : state(state_p), stage(stage_p) {}
    const char *what() const noexcept override { return "guarded MySQL operation rejected"; }
};
static void Reject(const char *state = "0A000", const char *stage = "capability_dialect") {
    throw GuardRejection {state, stage};
}
static string Quote(const string &s) {
    string out = "\"";
    for (auto c : s) {
        switch (c) { case '"': out += "\\\""; break; case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break; case '\r': out += "\\r"; break; case '\t': out += "\\t"; break;
        default: if (static_cast<unsigned char>(c) < 32) Reject(); out += c; }
    }
    return out + "\"";
}
static bool SimpleName(const string &s) {
    if (s.empty() || s.size() > 64) return false;
    for (auto c : s) if (!(c >= 'a' && c <= 'z') && !(c >= 'A' && c <= 'Z') && !(c >= '0' && c <= '9') && c != '_') return false;
    return true;
}
struct Data : TableFunctionData {
    MySQLCatalog &catalog;
    string schema, table, expected, version, sql;
    vector<Value> params;
    bool execute;
    bool diagnostics = false;
    bool returning=false;
    string returning_name;
    int64_t returning_oid=0;
    vector<Value> returning_keys;
    Data(MySQLCatalog &c, bool exec) : catalog(c), execute(exec) {}
};
struct State : GlobalTableFunctionState { bool done = false; };
static unique_ptr<GlobalTableFunctionState> Init(ClientContext &, TableFunctionInitInput &) { return make_uniq<State>(); }
static unique_ptr<FunctionData> Bind(ClientContext &ctx, TableFunctionBindInput &in, vector<LogicalType> &types, vector<Identifier> &names) {
    for (auto &v : in.inputs) if (v.IsNull()) Reject();
    auto db = DatabaseManager::Get(ctx).GetDatabase(ctx, Identifier(in.inputs[0].GetValue<string>()));
    if (!db || db->GetCatalog().GetCatalogType() != "mysql") Reject();
    auto data = make_uniq<Data>(db->GetCatalog().Cast<MySQLCatalog>(),in.inputs.size() == 6);
    data->schema=in.inputs[1].GetValue<string>(); data->table=in.inputs[2].GetValue<string>();
    if (!SimpleName(data->schema) || !SimpleName(data->table)) Reject();
    if (data->execute) {
        data->expected=in.inputs[3].GetValue<string>(); data->version=in.inputs[4].GetValue<string>(); data->sql=in.inputs[5].GetValue<string>();
        auto it=in.named_parameters.find("params"); if (it!=in.named_parameters.end()) data->params=StructValue::GetChildren(it->second);
    }
    data->returning = in.table_function.GetName().GetIdentifierName()=="mysql_guarded_insert_returning";
    if(data->returning) {
        auto name=in.named_parameters.find("returning_name"),oid=in.named_parameters.find("returning_oid");
        if(name==in.named_parameters.end() || oid==in.named_parameters.end() || name->second.IsNull() || oid->second.IsNull()) Reject();
        data->returning_name=name->second.GetValue<string>();data->returning_oid=oid->second.GetValue<int64_t>();
        if(!SimpleName(data->returning_name) || (data->returning_oid!=20 && data->returning_oid!=21 && data->returning_oid!=23 && data->returning_oid!=1700)) Reject();
        auto keys=in.named_parameters.find("returning_keys");if(keys!=in.named_parameters.end()) data->returning_keys=StructValue::GetChildren(keys->second);
        if(data->returning_keys.size()>4096) Reject();
    }
    names={"status","affected_rows","sqlstate","stage","version","descriptor"};
    types={LogicalType::VARCHAR,LogicalType::BIGINT,LogicalType::VARCHAR,LogicalType::VARCHAR,LogicalType::VARCHAR,LogicalType::VARCHAR};
    if(data->returning) { names.push_back("returned_rows");types.push_back(LogicalType::VARCHAR); }
    auto diagnostics = in.named_parameters.find("source_diagnostics");
    data->diagnostics = diagnostics != in.named_parameters.end() && !diagnostics->second.IsNull() && diagnostics->second.GetValue<bool>();
    if (data->diagnostics) { names.push_back("source_error"); types.push_back(LogicalType::VARCHAR); }
    return std::move(data);
}
static string ErrorState(unsigned int code) {
    switch(code) {case 1062:return "23505"; case 1048:case 1364:return "23502"; case 1451:case 1452:return "23503"; case 3819:case 4025:return "23514";
    case 1264:case 1690:return "22003"; case 1265:case 1366:return "22P02"; case 1365:return "22012";
    case 1292:return "22007"; case 1406:return "22001"; case 1213:return "40P01"; case 1205:case 3572:return "55P03";
    case 1045:return "28P01"; case 1142:case 1143:case 1227:case 1044:return "42501";
    case 1050:return "42P07"; case 1064:return "42601"; case 1146:return "42P01"; case 1054:return "42703";
    case 2002:case 2003:case 2006:case 2013:case 2055:return "08006";
    default:return "HY000";}
}
static GuardedSourceError SourceError(MYSQL *raw, MYSQL_STMT *statement = nullptr) {
    GuardedSourceError result;
    auto code = statement ? mysql_stmt_errno(statement) : mysql_errno(raw);
    if (!code) return result;
    result.product = "mysql";
    auto state = statement ? mysql_stmt_sqlstate(statement) : mysql_sqlstate(raw);
    result.state = state && strlen(state)==5 ? state : "HY000";
    result.code = std::to_string(code);
    auto message = statement ? mysql_stmt_error(statement) : mysql_error(raw);
    result.message = message ? message : "";
    return result;
}
struct GuardedStatementError : public std::exception {
    unsigned int code;
    GuardedSourceError source;
    string state;
    GuardedStatementError(unsigned int code_p, GuardedSourceError source_p, string state_p)
        : code(code_p), source(std::move(source_p)), state(std::move(state_p)) {}
    const char *what() const noexcept override { return "guarded MySQL statement failed"; }
};
static unique_ptr<MySQLResult> Query(MySQLConnection &c,const string &sql,const vector<Value> &params={}) {
    MySQLStatementPtr prepared(mysql_stmt_init(c.GetConn()), MySQLStatementDelete);
    if (!prepared) {
        auto code = mysql_errno(c.GetConn());
        throw GuardedStatementError(code, SourceError(c.GetConn()), ErrorState(code));
    }
    if (mysql_stmt_prepare(prepared.get(), sql.c_str(), sql.size()) != 0) {
        auto code = mysql_stmt_errno(prepared.get());
        throw GuardedStatementError(code, SourceError(c.GetConn(), prepared.get()), ErrorState(code));
    }
    auto statement = make_uniq<MySQLStatement>(sql, prepared.release(), vector<MySQLField>());
    try {
        return c.Query(*statement, params, MySQLResultStreaming::FORCE_MATERIALIZATION);
    } catch (...) {
        if (auto *live_stmt = statement->get()) {
            auto code = mysql_stmt_errno(live_stmt);
            if (code != 0) {
                throw GuardedStatementError(code, SourceError(c.GetConn(), live_stmt), ErrorState(code));
            }
        }
        auto conn_code = mysql_errno(c.GetConn());
        if (conn_code != 0) {
            throw GuardedStatementError(conn_code, SourceError(c.GetConn()), ErrorState(conn_code));
        }
        throw;
    }
}
static string Scalar(MySQLConnection &c,const string &sql,const vector<Value> &params={}) {
    auto r=Query(c,sql,params); if (!r->Next() || r->IsNull(0)) Reject(); auto v=r->GetString(0); if (r->Next()) Reject(); return v;
}
static void CheckVisibility(MySQLConnection &c,const string &schema) {
    auto grants=Query(c,"SHOW GRANTS FOR CURRENT_USER"); bool visible=false;
    while(grants->Next()) {
        auto grant=grants->GetString(0); auto on=grant.find(" ON "),to=grant.find(" TO ");
        if (on==string::npos || to==string::npos) continue;
        auto object=grant.substr(on+4,to-on-4);
        if (object!="*.*" && object!=MySQLUtils::WriteIdentifier(schema)+".*") continue;
        auto permissions=","+grant.substr(6,on-6)+",";
        visible=visible || permissions.find(",ALL PRIVILEGES,")!=string::npos ||
            permissions.find(",TRIGGER,")!=string::npos || permissions.find(", TRIGGER,")!=string::npos;
    }
    if (!visible) Reject("42501", "capability_permission"); // Missing TRIGGER visibility must never certify an empty trigger list.
}
static string StableCreate(const string &ddl) {
    string out; char quote=0;int depth=0;
    for(idx_t i=0;i<ddl.size();) {
        char ch=ddl[i];
        if(quote) { out+=ch;i++;if(ch==quote) { if(i<ddl.size() && ddl[i]==quote) {out+=ddl[i++];}else quote=0; }continue; }
        if(ch=='\'' || ch=='`' || ch=='"') { quote=ch;out+=ch;i++;continue; }
        if(ch=='(') depth++;if(ch==')') depth--;
        if(depth==0 && ddl.compare(i,16," AUTO_INCREMENT=")==0) {
            auto end=i+16;while(end<ddl.size() && ddl[end]>='0' && ddl[end]<='9') end++;
            if(end==i+16 || (end<ddl.size() && ddl[end]!=' ')) Reject();i=end;continue;
        }
        out+=ch;i++;
    }
    return out;
}

// Canonical PostgreSQL type identity emitted to the federation. The extension
// owns the native -> PG mapping; the Go mutation layer must not branch on
// MySQL data_type/column_type for type identity.
struct CanonicalPGType {
    string name;
    int oid = 0;
    int typmod = -1;
    bool supported = false;
    string reason;
};

static bool Digits(const string &s) {
    if (s.empty()) return false;
    for (char ch : s) if (ch < '0' || ch > '9') return false;
    return true;
}

static bool ParenInt(const string &column_type, const string &prefix, int &value) {
    if (column_type.rfind(prefix + "(", 0) != 0) return false;
    auto close = column_type.find(')', prefix.size() + 1);
    if (close == string::npos || close + 1 != column_type.size()) return false;
    auto inner = column_type.substr(prefix.size() + 1, close - prefix.size() - 1);
    if (!Digits(inner) || inner.size() > 6) return false;
    value = 0;
    for (char ch : inner) value = value * 10 + (ch - '0');
    return true;
}

static bool DecimalArgs(const string &column_type, int &precision, int &scale) {
    if (column_type.rfind("decimal(", 0) != 0) return false;
    auto close = column_type.find(')');
    if (close == string::npos) return false;
    auto inner = column_type.substr(8, close - 8);
    auto comma = inner.find(',');
    if (comma == string::npos) return false;
    auto p = inner.substr(0, comma), s = inner.substr(comma + 1);
    if (!Digits(p) || !Digits(s) || p.size() > 4 || s.size() > 3) return false;
    precision = 0; scale = 0;
    for (char ch : p) precision = precision * 10 + (ch - '0');
    for (char ch : s) scale = scale * 10 + (ch - '0');
    return precision >= 1 && precision <= 65 && scale >= 0 && scale <= precision && scale <= 30;
}

static CanonicalPGType Canonical(const string &data_type, const string &column_type,
                                 const string &charset, const string &collation) {
    CanonicalPGType out;
    const bool no_text = charset.empty() && collation.empty();
    // Mirror the established compatibility rule: utf8/utf8mb3/utf8mb4 with a
    // matching collation prefix is eligible for assignment. The narrower
    // utf8mb4_0900_bin rule applies to text predicates, not to every write.
    const bool unicode_text = (charset == "utf8" || charset == "utf8mb3" || charset == "utf8mb4") &&
        collation.rfind(charset + "_", 0) == 0;
    const bool unsigned_type = column_type.find("unsigned") != string::npos || column_type.find("zerofill") != string::npos;
    int p = 0, s = 0;
    if (unsigned_type) {
        out.name = "numeric";
        out.oid = 1700;
        if (data_type == "tinyint") p = 3;
        else if (data_type == "smallint") p = 5;
        else if (data_type == "mediumint") p = 10; // DuckDB exposes this family as UINTEGER
        else if (data_type == "int") p = 10;
        else if (data_type == "bigint") p = 20;
        else if (data_type == "decimal") {
            if (!no_text || column_type.find("zerofill") != string::npos ||
                !DecimalArgs(column_type.substr(0, column_type.find(' ')), p, s)) {
                out.name.clear();
                return out;
            }
            if (p > 38) {
                out.name = "numeric";
                out.oid = 1700;
                out.typmod = -1;
                out.supported = false;
                out.reason = "wide_unsigned_decimal_not_supported";
                return out;
            }
        } else { out.name.clear(); return out; }
        out.typmod = ((p & 0xffff) << 16 | (s & 0x7ff)) + 4;
        // Canonical NUMERIC(p,0); pg_adapter normalizes the unsigned DuckDB
        // family before exporting the mutation plan.
        out.supported = true;
        return out;
    }
    if (data_type == "tinyint") {
        if (column_type == "tinyint(1)") {
            out.name = "bool";
            out.oid = 16;
        } else {
            out.name = "int2";
            out.oid = 21;
        }
        out.supported = no_text;
        if (!out.supported) out.reason = "tinyint_metadata_not_certified";
        return out;
    }
    if (data_type == "smallint") { out.name = "int2"; out.oid = 21; out.supported = true; return out; }
    if (data_type == "mediumint" || data_type == "int") { out.name = "int4"; out.oid = 23; out.supported = true; return out; }
    if (data_type == "bigint") { out.name = "int8"; out.oid = 20; out.supported = true; return out; }
    if (data_type == "decimal") {
        if (!DecimalArgs(column_type, p, s) || !no_text || p > 38) return out;
        out.name = "numeric"; out.oid = 1700;
        out.typmod = ((p & 0xffff) << 16 | (s & 0x7ff)) + 4;
        out.supported = true;
        return out;
    }
    if (data_type == "float" || data_type == "double") {
        out.name = data_type == "float" ? "float4" : "float8";
        out.oid = data_type == "float" ? 700 : 701;
        out.supported = column_type == data_type && no_text;
        if (!out.supported) out.reason = "float_display_or_collation_not_certified";
        return out;
    }
    if (data_type == "date") {
        out.name = "date"; out.oid = 1082;
        out.supported = column_type == "date" && no_text;
        if (!out.supported) out.reason = "date_metadata_not_certified";
        return out;
    }
    if (data_type == "datetime" || data_type == "timestamp" || data_type == "time") {
        int precision = 0;
        if (column_type != data_type && !ParenInt(column_type, data_type, precision)) return out;
        if (precision > 6 || !no_text) return out;
        if (data_type == "datetime") { out.name = "timestamp"; out.oid = 1114; out.typmod = precision; out.supported = true; }
        else if (data_type == "timestamp") { out.name = "timestamptz"; out.oid = 1184; out.typmod = precision; out.supported = true; }
        else { out.name = "time"; out.oid = 1083; out.typmod = precision; out.supported = true; }
        return out;
    }
    if (data_type == "year") { out.name = "int2"; out.oid = 21; out.supported = false; out.reason = "year_not_supported"; return out; }
    if (data_type == "char" || data_type == "varchar") {
        int length = 0;
        if (!ParenInt(column_type, data_type, length)) return out;
        out.name = data_type == "char" ? "bpchar" : "varchar";
        out.oid = data_type == "char" ? 1042 : 1043;
        out.typmod = length + 4;
        out.supported = unicode_text;
        if (!out.supported) out.reason = "text_collation_not_certified";
        return out;
    }
    if (data_type == "tinytext" || data_type == "text" || data_type == "mediumtext" || data_type == "longtext") {
        out.name = "text"; out.oid = 25;
        out.supported = unicode_text;
        if (!out.supported) out.reason = "text_collation_not_certified";
        return out;
    }
    if (data_type == "binary" || data_type == "varbinary") {
        int length = 0;
        if (!ParenInt(column_type, data_type, length)) return out;
        out.name = "bytea"; out.oid = 17;
        out.supported = no_text;
        if (!out.supported) out.reason = "binary_collation_not_certified";
        return out;
    }
    if (data_type == "tinyblob" || data_type == "blob" || data_type == "mediumblob" || data_type == "longblob") {
        out.name = "bytea"; out.oid = 17;
        out.supported = column_type == data_type && no_text;
        if (!out.supported) out.reason = "blob_metadata_not_certified";
        return out;
    }
    if (data_type == "enum") {
        out.name = "text"; out.oid = 25;
        out.supported = false;
        out.reason = "enum_not_supported";
        return out;
    }
    if (data_type == "set") { out.name = "text"; out.oid = 25; out.supported = false; out.reason = "set_not_supported"; return out; }
    if (data_type == "json") { out.name = "jsonb"; out.oid = 3802; out.supported = false; out.reason = "json_write_semantics_not_established"; return out; }
    if (data_type == "bit") {
        int length = 0;
        if (!ParenInt(column_type, "bit", length)) return out;
        out.name = "varbit"; out.oid = 1562; out.typmod = length; out.supported = false; out.reason = "bit_not_supported";
        return out;
    }
    if (data_type == "geometry" || data_type == "point" || data_type == "linestring" || data_type == "polygon" ||
        data_type == "multipoint" || data_type == "multilinestring" || data_type == "multipolygon" || data_type == "geomcollection") {
        out.name = "text"; out.oid = 25; out.supported = false; out.reason = "spatial_not_supported"; return out;
    }
    return out;
}

static string Metadata(MySQLConnection &c,const Data &d, bool modern_innodb, bool mariadb) {
    vector<Value> args={Value(d.schema),Value(d.table)};
    auto table=Query(c,"SELECT TABLE_TYPE,ENGINE FROM information_schema.TABLES WHERE TABLE_SCHEMA=? AND TABLE_NAME=?",args);
    if (!table->Next() || table->GetString(0)!="BASE TABLE" || table->GetString(1)!="InnoDB" || table->Next()) Reject();
    string id;
    try {
        id=Scalar(c, string("SELECT CAST(TABLE_ID AS CHAR) FROM information_schema.") +
            (modern_innodb ? "INNODB_TABLES" : "INNODB_SYS_TABLES") + " WHERE NAME=CONCAT(?,'/',?)",args);
    } catch (const GuardedStatementError &stmt_err) {
        if (stmt_err.code != 1227) {
            throw;
        }
        id=Scalar(c,
            "SELECT CONCAT('table_meta:', TABLE_SCHEMA, '/', TABLE_NAME, ':', "
            "COALESCE(DATE_FORMAT(CREATE_TIME, '%Y-%m-%d %H:%i:%s'), ''), ':', "
            "COALESCE(CAST(VERSION AS CHAR), ''), ':', COALESCE(TABLE_COLLATION, '')) "
            "FROM information_schema.TABLES WHERE TABLE_SCHEMA=? AND TABLE_NAME=?",
            args);
    }
    // Ordinary CHECK constraints and non-cascading foreign keys (NO ACTION /
    // RESTRICT) are source-enforced. Reject cascading FKs (both outgoing and
    // incoming), NOT ENFORCED CHECK constraints (when exposed), triggers, and
    // partitions outside the guarded mutation contract.
    auto features=Scalar(c,"SELECT CAST((SELECT COUNT(*) FROM information_schema.TRIGGERS WHERE TRIGGER_SCHEMA=? AND EVENT_OBJECT_TABLE=?) + (SELECT COUNT(*) FROM information_schema.PARTITIONS WHERE TABLE_SCHEMA=? AND TABLE_NAME=? AND PARTITION_NAME IS NOT NULL) + (SELECT COUNT(*) FROM information_schema.REFERENTIAL_CONSTRAINTS WHERE ((CONSTRAINT_SCHEMA=? AND TABLE_NAME=?) OR (UNIQUE_CONSTRAINT_SCHEMA=? AND REFERENCED_TABLE_NAME=?)) AND (UPPER(COALESCE(UPDATE_RULE,'')) NOT IN ('NO ACTION','RESTRICT') OR UPPER(COALESCE(DELETE_RULE,'')) NOT IN ('NO ACTION','RESTRICT'))) AS CHAR)",
        {Value(d.schema),Value(d.table),Value(d.schema),Value(d.table),Value(d.schema),Value(d.table),Value(d.schema),Value(d.table)});
    if (features!="0") Reject();
    auto has_enforced=Scalar(c,"SELECT CAST(COUNT(*) AS CHAR) FROM information_schema.COLUMNS WHERE TABLE_SCHEMA='information_schema' AND TABLE_NAME='TABLE_CONSTRAINTS' AND COLUMN_NAME='ENFORCED'",{});
    if (has_enforced!="0") {
        auto not_enforced=Scalar(c,"SELECT CAST(COUNT(*) AS CHAR) FROM information_schema.TABLE_CONSTRAINTS WHERE TABLE_SCHEMA=? AND TABLE_NAME=? AND CONSTRAINT_TYPE='CHECK' AND UPPER(COALESCE(ENFORCED,''))<>'YES'",args);
        if (not_enforced!="0") Reject();
    }
    auto incoming_fk_rows=Query(c,"SELECT CONSTRAINT_SCHEMA,TABLE_NAME,CONSTRAINT_NAME,UPDATE_RULE,DELETE_RULE FROM information_schema.REFERENTIAL_CONSTRAINTS WHERE UNIQUE_CONSTRAINT_SCHEMA=? AND REFERENCED_TABLE_NAME=? ORDER BY CONSTRAINT_SCHEMA,TABLE_NAME,CONSTRAINT_NAME",
        {Value(d.schema),Value(d.table)});
    string incoming_fks_json="[";
    bool first_fk=true;
    while(incoming_fk_rows->Next()) {
        if (!first_fk) incoming_fks_json+=",";
        first_fk=false;
        incoming_fks_json+="{\"schema\":"+Quote(incoming_fk_rows->GetString(0))+",\"table\":"+Quote(incoming_fk_rows->GetString(1))+",\"name\":"+Quote(incoming_fk_rows->GetString(2))+",\"update_rule\":"+Quote(incoming_fk_rows->GetString(3))+",\"delete_rule\":"+Quote(incoming_fk_rows->GetString(4))+"}";
        if (incoming_fks_json.size()>262144) Reject();
    }
    incoming_fks_json+="]";
    auto create=Query(c,"SHOW CREATE TABLE "+MySQLUtils::WriteIdentifier(d.schema)+"."+MySQLUtils::WriteIdentifier(d.table));
    if (!create->Next()) Reject(); auto ddl=StableCreate(create->GetString(1));
    string out="{\"database\":"+Quote(d.schema)+",\"table\":"+Quote(d.table)+",\"table_id\":"+Quote(id)+",\"create_sql\":"+Quote(ddl)+",\"incoming_fks\":"+incoming_fks_json+",\"columns\":[";
    auto pk_count=Scalar(c,"SELECT CAST(COUNT(*) AS CHAR) FROM information_schema.STATISTICS WHERE TABLE_SCHEMA=? AND TABLE_NAME=? AND INDEX_NAME='PRIMARY'",args);
    auto has_gen_expr=Scalar(c,"SELECT CAST(COUNT(*) AS CHAR) FROM information_schema.COLUMNS WHERE TABLE_SCHEMA='information_schema' AND TABLE_NAME='COLUMNS' AND COLUMN_NAME='GENERATION_EXPRESSION'",{});
    const string gen_expr_col=(has_gen_expr!="0")?"COALESCE(GENERATION_EXPRESSION,'')":"''";
    auto cols=Query(c,"SELECT COLUMN_NAME,DATA_TYPE,COLUMN_TYPE,IS_NULLABLE,COALESCE(CHARACTER_SET_NAME,''),COALESCE(COLLATION_NAME,''),COALESCE(EXTRA,''),"+gen_expr_col+",COLUMN_DEFAULT,COALESCE(COLUMN_KEY,'') FROM information_schema.COLUMNS c WHERE TABLE_SCHEMA=? AND TABLE_NAME=? ORDER BY ORDINAL_POSITION LIMIT 4097",args);
    bool first=true;
    while(cols->Next()) {
        bool automatic=cols->GetString(6)=="auto_increment";
        bool primary=pk_count=="1" && cols->GetString(9)=="PRI";
        // Generated columns are source-maintained and must be omitted from
        // writes. Keep the table usable for its other columns; reject only an
        // actual reference to the generated column through write.supported.
        bool generated=!cols->GetString(7).empty();
        const auto dt = cols->GetString(1);
        const auto ct = cols->GetString(2);
        const bool is_unsigned = ct.find("unsigned") != string::npos;
        const bool is_zerofill = ct.find("zerofill") != string::npos;
        const bool auto_signed_ok = !is_unsigned && !is_zerofill &&
            (dt == "smallint" || dt == "mediumint" || dt == "int" || dt == "bigint");
        const bool auto_unsigned_ok = is_unsigned && !is_zerofill &&
            (dt == "tinyint" || dt == "smallint" || dt == "mediumint" || dt == "int" || dt == "bigint");
        if ((!generated && !cols->GetString(6).empty() && !automatic) ||
            (automatic && (!primary || (!auto_signed_ok && !auto_unsigned_ok)))) Reject();
        // Literal defaults remain source semantics, never translated into SQL.
        // Generated/ON UPDATE expressions stay outside this contract. Older
        // MySQL versions do not mark CURRENT_TIMESTAMP DEFAULT_GENERATED.
        // MariaDB 10.2.7+ returns literal 'NULL' in COLUMN_DEFAULT for nullable
        // columns with no explicit default.
        const bool has_default = !cols->IsNull(8) && !(mariadb && cols->GetString(8) == "NULL");
        if (has_default && (dt=="datetime" || dt=="timestamp") &&
            StringUtil::Upper(cols->GetString(8)).find("CURRENT_TIMESTAMP")==0) Reject();
        if (!first) out+=","; first=false;
        out+="{\"name\":"+Quote(cols->GetString(0))+",\"data_type\":"+Quote(cols->GetString(1))+",\"column_type\":"+Quote(cols->GetString(2))+",\"nullable\":"+(cols->GetString(3)=="YES"?"true":"false")+",\"charset\":"+Quote(cols->GetString(4))+",\"collation\":"+Quote(cols->GetString(5))+",\"has_default\":"+(has_default?"true":"false")+",\"auto_increment\":"+(automatic?"true":"false")+",\"single_column_primary_key\":"+(primary?"true":"false");
        if (generated) out+=",\"generated\":true";
        auto pg = Canonical(cols->GetString(1), cols->GetString(2), cols->GetString(4), cols->GetString(5));
        if (generated) { pg.supported=false; pg.reason="generated_column_not_writable"; }
        if (!pg.name.empty()) {
            out+=",\"pg_type\":{\"schema\":\"pg_catalog\",\"name\":"+Quote(pg.name)+",\"oid\":"+std::to_string(pg.oid)+",\"typmod\":"+std::to_string(pg.typmod)+"}";
            out+=",\"write\":{\"supported\":"+string(pg.supported?"true":"false");
            if (!pg.reason.empty()) out+=",\"reason\":"+Quote(pg.reason);
            out+="}";
        }
        out+="}";
        if (out.size()>1024*1024) Reject();
    }
    return out+"]}";
}
static void Scan(ClientContext &ctx,TableFunctionInput &in,DataChunk &out) {
    auto &state=in.global_state->Cast<State>(); if (state.done)return; state.done=true;
    auto &d=in.bind_data->Cast<Data>(); string status="CONFIRMED_NOT_EXECUTED",error,stage="source_metadata",version,descriptor;
    GuardedSourceError source;
    int64_t affected=-1; bool sent=false,finished=false;string returned_rows="[";bool automatic_key=false;
    MySQLPooledConnection pooled;
    unique_ptr<GuardedCRUDDeadline> deadline;
    try {
        if (ctx.IsInterrupted()) throw InterruptException();
        const bool mariadb = d.catalog.GetBackendCapabilities().kind == MySQLBackendKind::MARIADB_STANDARD;
        if (!mariadb && d.catalog.GetBackendCapabilities().kind!=MySQLBackendKind::MYSQL_STANDARD) Reject("0A000", "capability_adapter");
        pooled=d.catalog.GetConnectionPool().Acquire(dbconnector::pool::AcquireMode::TRY);
        auto &c=pooled.GetConnection();
        deadline = make_uniq<GuardedCRUDDeadline>(ctx, mysql_get_socket(c.GetConn()));
        // Reject dirty pooled sessions; never implicitly commit a query transaction.
        if (c.GetConn()->server_status & SERVER_STATUS_IN_TRANS) Reject("HY000", "source_session");
        // Prove source identity before issuing MySQL-specific session controls.
        // Wire-compatible systems can expose VERSION()=8.x while rejecting SET.
        // Such a refusal is an adaptation gap, not a transport failure.
        stage="source_identity";
        version=Scalar(c,"SELECT VERSION()");
        if (d.execute && version!=d.version) Reject("0A000", "source_descriptor");
        auto comment = Scalar(c,"SELECT @@version_comment");
        auto lower_comment = StringUtil::Lower(comment);
        auto lower_version = StringUtil::Lower(version);
        // Distribution builds may identify their packager instead of using
        // the word MySQL/MariaDB. Do not admit arbitrary wire-compatible products.
        bool distribution =
            ((comment == "Ubuntu" || comment == "(Ubuntu)" || lower_comment.find("ubuntu") != string::npos) &&
             (lower_version.find("ubuntu") != string::npos || lower_version.find("ubu") != string::npos)) ||
            ((comment == "Debian" || comment == "(Debian)" || lower_comment.find("debian") != string::npos) &&
             (lower_version.find("debian") != string::npos || lower_version.find("deb") != string::npos));
        bool mariadb_identity =
            lower_comment.find("mariadb") != string::npos || lower_version.find("mariadb") != string::npos;
        bool mysql_identity =
            !mariadb_identity && (distribution || comment.find("MySQL") != string::npos);
        if (Scalar(c,"SELECT DATABASE()")!=d.schema ||
            (mariadb ? !mariadb_identity : !mysql_identity)) Reject("0A000", "capability_adapter");
        auto modern_innodb = Scalar(c,"SELECT CAST(COUNT(*) AS CHAR) FROM information_schema.TABLES WHERE TABLE_SCHEMA='information_schema' AND TABLE_NAME='INNODB_TABLES'") == "1";
        stage="source_session";
        c.Execute("SET SESSION autocommit=1");
        c.Execute("SET SESSION sql_mode='STRICT_ALL_TABLES,NO_ZERO_IN_DATE,NO_ZERO_DATE,ERROR_FOR_DIVISION_BY_ZERO,NO_ENGINE_SUBSTITUTION,NO_BACKSLASH_ESCAPES'");
        // Session encoding is shared; text predicates still require their own
        // source-column NO PAD contract in the connector. 5.7 has no 0900 collation.
        auto has_0900 = Scalar(c,"SELECT CAST(COUNT(*) AS CHAR) FROM information_schema.COLLATIONS WHERE COLLATION_NAME='utf8mb4_0900_bin'") == "1";
        c.Execute(has_0900 ? "SET NAMES utf8mb4 COLLATE utf8mb4_0900_bin" : "SET NAMES utf8mb4 COLLATE utf8mb4_bin");
        c.Execute("SET SESSION time_zone='+00:00'");
        c.Execute("SET SESSION lock_wait_timeout=5"); c.Execute("SET SESSION innodb_lock_wait_timeout=5");
        CheckVisibility(c,d.schema);
        c.Execute("SET TRANSACTION ISOLATION LEVEL READ COMMITTED"); c.Execute("START TRANSACTION");
        auto lock=Query(c,"SELECT * FROM "+MySQLUtils::WriteIdentifier(d.schema)+"."+MySQLUtils::WriteIdentifier(d.table)+" LIMIT 0 LOCK IN SHARE MODE");
        stage="source_metadata";
        descriptor=Metadata(c,d,modern_innodb,mariadb);
        if (d.execute) {
            stage="source_descriptor";
            if (descriptor!=d.expected) {error="0A000";Reject();}
            if (ctx.IsInterrupted()) {error="57014";throw InterruptException();}
            stage="source_execute";
            MySQLStatementPtr prepared(mysql_stmt_init(c.GetConn()),MySQLStatementDelete);
            if (!prepared) Reject();
            if (mysql_stmt_prepare(prepared.get(),d.sql.c_str(),d.sql.size())!=0) {source=SourceError(c.GetConn(),prepared.get());error=ErrorState(mysql_stmt_errno(prepared.get()));Reject();}
            auto statement=make_uniq<MySQLStatement>(d.sql,prepared.release(),vector<MySQLField>());
            auto field_count = mysql_stmt_field_count(statement->get());
            const bool is_delete_returning =
                d.returning && mariadb && StringUtil::Upper(d.sql).rfind("DELETE ", 0) == 0;
            const bool native_returning =
                d.returning && mariadb && (field_count == 1 || (field_count == 0 && is_delete_returning));
            if ((field_count != 0 && !native_returning) || mysql_stmt_param_count(statement->get())!=d.params.size()) Reject();
            if(d.returning && !native_returning) {
                auto key=Query(c,"SELECT DATA_TYPE,COALESCE(EXTRA,''),COLUMN_TYPE FROM information_schema.COLUMNS WHERE TABLE_SCHEMA=? AND TABLE_NAME=? AND COLUMN_NAME=? AND COLUMN_KEY='PRI' AND IS_NULLABLE='NO' AND (SELECT COUNT(*) FROM information_schema.STATISTICS k WHERE k.TABLE_SCHEMA=? AND k.TABLE_NAME=? AND k.INDEX_NAME='PRIMARY')=1",{Value(d.schema),Value(d.table),Value(d.returning_name),Value(d.schema),Value(d.table)});
                if(!key->Next()) Reject();auto type=key->GetString(0);automatic_key=key->GetString(1)=="auto_increment";auto col_type=key->GetString(2);
                const bool key_unsigned=col_type.find("unsigned")!=string::npos;
                const bool key_zerofill=col_type.find("zerofill")!=string::npos;
                int64_t oid=0;
                if (key_unsigned && !key_zerofill) {
                    if (type=="tinyint" || type=="smallint" || type=="mediumint" || type=="int" || type=="bigint") oid=1700;
                } else if (!key_unsigned && !key_zerofill) {
                    oid=type=="smallint"?21:type=="int"||type=="mediumint"?23:type=="bigint"?20:0;
                }
                if(oid!=d.returning_oid || key->Next() || (d.returning_keys.empty() && !automatic_key)) Reject();
            } else if (native_returning) {
                if (!d.returning_keys.empty()) Reject();
                auto col=Query(c,"SELECT DATA_TYPE,COLUMN_TYPE FROM information_schema.COLUMNS WHERE TABLE_SCHEMA=? AND TABLE_NAME=? AND COLUMN_NAME=?",{Value(d.schema),Value(d.table),Value(d.returning_name)});
                if(!col->Next()) Reject();
                auto type=col->GetString(0), ctype=col->GetString(1);
                const bool key_unsigned=ctype.find("unsigned")!=string::npos;
                const bool key_zerofill=ctype.find("zerofill")!=string::npos;
                if (col->Next() || key_zerofill) Reject();
                int64_t oid=0;
                if (key_unsigned) {
                    if (type=="tinyint" || type=="smallint" || type=="mediumint" || type=="int" || type=="bigint") oid=1700;
                } else {
                    oid=type=="smallint"?21:type=="int"||type=="mediumint"?23:type=="bigint"?20:0;
                }
                if(oid!=d.returning_oid) Reject();
            }
            auto raw_statement=statement->get();
            uint64_t insert_id = 0;
            sent=true;
            unique_ptr<MySQLResult> result;
            try {
                result=c.Query(*statement,d.params,MySQLResultStreaming::FORCE_MATERIALIZATION);
                if (!native_returning) {
                    affected=result->AffectedRows();
                    if (d.returning && d.returning_keys.empty()) {
                        insert_id = mysql_stmt_insert_id(raw_statement);
                    }
                }
            } catch (...) {
                auto *live_stmt = statement->get();
                source = SourceError(c.GetConn(), live_stmt);
                error = ErrorState(live_stmt ? mysql_stmt_errno(live_stmt) : mysql_errno(c.GetConn()));
                throw;
            }
            if (mysql_warning_count(c.GetConn())!=0) {error="01000";Reject();}
            if(native_returning) {
                if (result->Fields().size() != 1) Reject();
                int64_t count=0;
                const char *allowed_digits = d.returning_oid==1700 ? "0123456789" : "0123456789-";
                while(true) {
                    auto &chunk = result->NextChunk();
                    if (chunk.size() == 0) break;
                    if (chunk.ColumnCount() != 1) Reject();
                    for (idx_t r = 0; r < chunk.size(); r++) {
                        if (++count > 4096) Reject();
                        auto val = chunk.GetValue(0, r);
                        if (val.IsNull()) Reject();
                        auto id = val.DefaultCastAs(LogicalType::VARCHAR).ToString();
                        if(id.empty() || id.size()>20 || id.find_first_not_of(allowed_digits)!=string::npos) Reject();
                        if(count>1)returned_rows+=",";returned_rows+="["+Quote(id)+"]";
                    }
                }
                affected=count;
                if(mysql_warning_count(c.GetConn())!=0) Reject();
                returned_rows+="]";
            } else if(d.returning) {
                vector<Value> keys=d.returning_keys;
                if(keys.empty()) {
                    auto id = insert_id;
                    if (d.returning_oid==1700) {
                        if(affected!=1 || id==0) Reject();
                        keys.push_back(Value::UBIGINT(static_cast<uint64_t>(id)));
                    } else {
                        if(affected!=1 || id==0 || id>9223372036854775807ULL) Reject();
                        keys.push_back(Value::BIGINT(static_cast<int64_t>(id)));
                    }
                }
                if(affected<1 || affected>4096 || affected!=static_cast<int64_t>(keys.size())) Reject();
                string selectors;
                for(auto &v:keys) {
                    if (d.returning_oid==1700) {
                        if(v.IsNull() || v.type().id()!=LogicalTypeId::UBIGINT) Reject();
                    } else {
                        if(v.IsNull() || (v.type().id()!=LogicalTypeId::SMALLINT && v.type().id()!=LogicalTypeId::INTEGER && v.type().id()!=LogicalTypeId::BIGINT)) Reject();
                    }
                    if(!selectors.empty())selectors+=",";selectors+="?";
                }
                auto rows=Query(c,"SELECT CAST("+MySQLUtils::WriteIdentifier(d.returning_name)+" AS CHAR) FROM "+MySQLUtils::WriteIdentifier(d.schema)+"."+MySQLUtils::WriteIdentifier(d.table)+" WHERE "+MySQLUtils::WriteIdentifier(d.returning_name)+" IN ("+selectors+")",keys);
                int64_t count=0;
                const char *allowed_digits = d.returning_oid==1700 ? "0123456789" : "0123456789-";
                while(rows->Next()) {
                    if(rows->IsNull(0) || ++count>affected) Reject();
                    auto id=rows->GetString(0);
                    if(id.empty() || id.size()>20 || id.find_first_not_of(allowed_digits)!=string::npos) Reject();
                    if(count>1)returned_rows+=",";returned_rows+="["+Quote(id)+"]";
                }
                if(count!=affected || mysql_warning_count(c.GetConn())!=0) Reject();returned_rows+="]";
            }
            stage="source_commit";status="COMMIT_STATUS_UNKNOWN";finished=true;
            c.Execute("COMMIT"); status="COMMITTED";stage.clear();
        } else {c.Execute("ROLLBACK");finished=true;stage.clear();}
    } catch (const GuardRejection &rejection) {
        if (error.empty()) error = rejection.state;
        if (!sent && stage != "source_descriptor" && stage != "source_execute") stage = rejection.stage;
    } catch (const GuardedStatementError &stmt_err) {
        if (source.message.empty()) source = stmt_err.source;
        if (error.empty()) error = ctx.IsInterrupted() ? "57014" : stmt_err.state;
    } catch (...) {
        if (source.message.empty() && pooled) source=SourceError(pooled.GetConnection().GetConn());
        if (error.empty()) error=ctx.IsInterrupted()?"57014":
            (pooled ? ErrorState(mysql_errno(pooled.GetConnection().GetConn())) : "08006");
    }
    if (pooled) {
        auto &c=pooled.GetConnection();
        if (!finished) {
            try {c.Execute("ROLLBACK");if(sent)status="CONFIRMED_ROLLED_BACK";}
            catch (...) {if(sent)status="COMMIT_STATUS_UNKNOWN";}
        }
        deadline.reset(); // Stop/join the socket watcher before closing or returning the connection.
        pooled.Invalidate(); // No transport reconnect/retry, no session state reuse.
    }
    if (d.diagnostics) out.SetValue(6 + (d.returning ? 1 : 0), 0, Value(source.JSON()));
    out.SetValue(0,0,Value(status));out.SetValue(1,0,Value::BIGINT(affected));out.SetValue(2,0,Value(error));
    out.SetValue(3,0,Value(stage));out.SetValue(4,0,Value(version));out.SetValue(5,0,Value(descriptor));
    if(d.returning)out.SetValue(6,0,Value(status=="COMMITTED"?returned_rows:""));
    out.SetChildCardinality(1);
}
}
void RegisterMySQLGuardedCRUD(ExtensionLoader &loader) {
    TableFunction returning("mysql_guarded_insert_returning",vector<LogicalType>(6,LogicalType::VARCHAR),Scan,Bind,Init);
    returning.GetSignature().WithTypedKwargs("options", [](TypedKwargs &options) {
        options.Add("params", LogicalType::ANY)
               .Add("returning_keys", LogicalType::ANY)
               .Add("returning_name", LogicalType::VARCHAR)
               .Add("returning_oid", LogicalType::BIGINT)
               .Add("source_diagnostics", LogicalType::BOOLEAN);
    });
    loader.RegisterFunction(returning);

    TableFunction metadata("mysql_crud_metadata",vector<LogicalType>(3,LogicalType::VARCHAR),Scan,Bind,Init);
    metadata.GetSignature().WithTypedKwargs("options", [](TypedKwargs &options) {
        options.Add("source_diagnostics", LogicalType::BOOLEAN);
    });
    loader.RegisterFunction(metadata);
    TableFunction exec("mysql_guarded_mutation",vector<LogicalType>(6,LogicalType::VARCHAR),Scan,Bind,Init);
    exec.GetSignature().WithTypedKwargs("options", [](TypedKwargs &options) {
        options.Add("source_diagnostics", LogicalType::BOOLEAN)
               .Add("params", LogicalType::ANY);
    });
    loader.RegisterFunction(exec);
}
}
