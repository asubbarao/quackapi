#pragma once

#include "duckdb/common/string.hpp"

namespace duckdb {

class DatabaseInstance;

//! A secret in a statement: SECRET '<text>' or SECRET getenv('<NAME>').
struct QuackapiSecret {
	//! Never shown: not in a listing, a log or an error.
	string value;
	//! The environment variable that `value` comes from. Empty for a secret written in the statement. Its name is not a
	//! secret: it is shown and saved, and `value` is read again after a restart.
	string variable;

	bool Empty() const {
		return value.empty();
	}
	//! Written in the statement, so a restart loses it unless quackapi_save() may keep secrets.
	bool Written() const {
		return variable.empty() && !value.empty();
	}
	//! Reads `value` from `variable`, if there is one. An error that names the variable when it is unset or empty, or
	//! when this database may not read the environment.
	void Read(DatabaseInstance &db);
	//! The same for a restored definition: `value` stays empty instead, which refuses every request.
	void TryRead(DatabaseInstance &db);
};

//! Consumes '<text>' or getenv('<NAME>') after the keyword `name`. Returns an error, or "". The variable is not read
//! yet: a parser has no database whose settings it could respect.
string QuackapiConsumeSecret(string &rest, const string &name, QuackapiSecret &secret);

} // namespace duckdb
