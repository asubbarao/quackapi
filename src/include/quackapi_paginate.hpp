#pragma once

#include "duckdb/common/string.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/common/vector.hpp"

namespace duckdb {
class Connection;
class DataChunk;
class LogicalType;
struct QuackapiRoute;

//! One key of PAGINATE BY: an output column of the handler and its direction.
struct QuackapiPageKey {
	string column;
	bool descending = false;
};

//! PAGINATE BY <key> [ASC|DESC] [, ...] [LIMIT <n> [MAX <n>]], after the keyword PAGINATE. Adds the keys and the
//! parameters `limit` and `after` to the route. Returns an error message, or an empty string.
string QuackapiParsePaginate(string &rest, QuackapiRoute &route);

//! Rewrites the route's SELECT into one that returns the rows after a cursor, in the order of the keys, and one row
//! more than the page holds. Throws when that cannot work.
void QuackapiPaginateHandler(Connection &con, QuackapiRoute &route);

//! The hidden parameter that carries the cursor's value of key `index`.
string QuackapiPageKeyParameter(idx_t index);
bool QuackapiIsPageKeyParameter(const string &name);

//! The cursor after a row with these values, safe to put in a URL.
string QuackapiEncodeCursor(const vector<Value> &keys);
//! The text of each value, or NULL. False when `cursor` is not one with `count` values.
bool QuackapiDecodeCursor(const string &cursor, idx_t count, vector<Value> &keys);

//! Ends the page before the additional row, which only says that there is a next page.
class QuackapiPageCut {
public:
	//! `columns` are those of the keys in the handler's answer. Without any there are no pages.
	QuackapiPageCut(vector<idx_t> columns, idx_t page_rows);
	//! How many rows of the next chunk belong to the page. Throws when the next page would leave a row out.
	idx_t Take(DataChunk &chunk);
	//! Drops the other rows of the next chunk.
	void Cut(DataChunk &chunk);
	//! The cursor of the next page. Empty: this is the last one.
	const string &NextCursor() const {
		return cursor;
	}

private:
	vector<Value> KeysAt(DataChunk &chunk, idx_t row) const;

	vector<idx_t> columns;
	idx_t left;
	vector<Value> last_keys;
	string cursor;
};

//! The Link header that names the next page: the same query with another cursor. Relative, so that it also holds
//! behind a proxy that changes the path.
string QuackapiNextPageLink(const string &target, const string &cursor);

} // namespace duckdb
