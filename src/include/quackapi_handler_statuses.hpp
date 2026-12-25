#pragma once

#include "duckdb/common/string.hpp"
#include "duckdb/common/vector.hpp"

namespace duckdb {

//! The statuses that a handler's SQL spells out, for the API description. Read from the text, without planning, so a
//! status that comes from a table, a parameter or a macro is only known to exist.
struct QuackapiHandlerStatuses {
	struct Refusal {
		int status;
		//! The message, when the SQL has it in full.
		string message;
		//! False when quackapi_error may send something other than text.
		bool text;
	};
	//! quackapi_error(404, 'No such book')
	vector<Refusal> refusals;
	//! Some quackapi_error takes its status from an expression.
	bool other_refusals = false;
	//! 404 AS response_status, CASE WHEN found THEN 200 ELSE 404 END AS response_status
	vector<int> chosen;
	//! The column response_status has values that the SQL does not spell out.
	bool other_chosen = false;
};

//! `sets_status`: the handler's answer has a column response_status.
QuackapiHandlerStatuses QuackapiReadHandlerStatuses(const string &sql, bool sets_status);

} // namespace duckdb
