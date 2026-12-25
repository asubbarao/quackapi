#include "quackapi_secret.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/settings.hpp"

#include "quackapi_clause.hpp"

namespace duckdb {

void QuackapiSecret::TryRead(DatabaseInstance &db) {
	if (!variable.empty()) {
		// The same rule as getenv() in DuckDB's shell.
		value = Settings::Get<EnableExternalAccessSetting>(db) ? FileSystem::GetEnvVariable(variable) : string();
	}
}

void QuackapiSecret::Read(DatabaseInstance &db) {
	TryRead(db);
	if (variable.empty() || !value.empty()) {
		return;
	}
	if (!Settings::Get<EnableExternalAccessSetting>(db)) {
		throw PermissionException("getenv('%s') is not allowed while enable_external_access is false", variable);
	}
	throw InvalidInputException("The environment variable %s is not set, or is empty", variable);
}

string QuackapiConsumeSecret(string &rest, const string &name, QuackapiSecret &secret) {
	secret = QuackapiSecret();
	if (QuackapiConsumeQuoted(rest, secret.value)) {
		return secret.value.empty() ? name + " must not be empty" : string();
	}
	string argument;
	if (QuackapiConsumeKeyword(rest, "getenv") && QuackapiConsumeParens(rest, argument) &&
	    QuackapiConsumeQuoted(argument, secret.variable) && argument.empty() && !secret.variable.empty()) {
		return string();
	}
	return name + " expects a quoted string or getenv('NAME')";
}

} // namespace duckdb
