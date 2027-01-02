#include "quackapi_api_keys.hpp"

#include <algorithm>
#include <random>

#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/interval.hpp"
#include "duckdb/execution/execution_context.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/extension/extension_loader.hpp"

#include "quackapi_auth.hpp"
#include "quackapi_clause.hpp"
#include "quackapi_listing.hpp"
#include "quackapi_saved.hpp"
#include "quackapi_state.hpp"
#include "quackapi_util.hpp"

namespace duckdb {

namespace {

int64_t NowMicros() {
	return Timestamp::GetCurrentTimestamp().value;
}

date_t DayOf(int64_t micros) {
	return Timestamp::GetDate(timestamp_t(micros));
}

//! Letters and digits only, so that a double click selects a whole key. About 5.95 bits per character.
string RandomText(idx_t length) {
	static constexpr char ALPHABET[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789";
	std::random_device device;
	string text;
	while (text.size() < length) {
		auto bits = device();
		for (idx_t i = 0; i < sizeof(bits) && text.size() < length; i++, bits >>= 8) {
			auto byte = bits & 0xFF;
			// 248 = 4 * 62: larger bytes would make the first letters more likely.
			if (byte < 248) {
				text += ALPHABET[byte % 62];
			}
		}
	}
	return text;
}

string NewKeyId() {
	return "qk_" + RandomText(12);
}

//! About 256 random bits.
string NewKey(const string &id) {
	return id + "_" + RandomText(43);
}

uint64_t HashIndex(const string &hash) {
	D_ASSERT(hash.size() == 32);
	uint64_t index = 0;
	for (idx_t i = 0; i < sizeof(index); i++) {
		index = (index << 8) | static_cast<unsigned char>(hash[i]);
	}
	return index;
}

date_t PeriodStart(QuackapiQuotaPeriod period, date_t day) {
	if (period != QuackapiQuotaPeriod::MONTH) {
		return day;
	}
	return Date::FromDate(Date::ExtractYear(day), Date::ExtractMonth(day), 1);
}

int64_t PeriodEndMicros(QuackapiQuotaPeriod period, date_t start) {
	auto end = start + 1;
	if (period == QuackapiQuotaPeriod::MONTH) {
		auto year = Date::ExtractYear(start), month = Date::ExtractMonth(start);
		end = month == 12 ? Date::FromDate(year + 1, 1, 1) : Date::FromDate(year, month + 1, 1);
	}
	return Timestamp::FromDatetime(end, dtime_t(0)).value;
}

//! The earlier of two times, where 0 means never.
int64_t EarlierStop(int64_t left, int64_t right) {
	if (left == 0 || right == 0) {
		return MaxValue(left, right);
	}
	return MinValue(left, right);
}

} // namespace

//===--------------------------------------------------------------------===//
// Scopes
//===--------------------------------------------------------------------===//

string QuackapiNormalizeScopes(const string &scopes) {
	vector<string> names;
	for (auto &name : StringUtil::Split(scopes, ' ')) {
		if (name.empty()) {
			continue;
		}
		for (unsigned char c : name) {
			// scope-token of RFC 6749
			if (c <= 0x20 || c >= 0x7F || c == '"' || c == '\\') {
				throw InvalidInputException("A scope can hold printable ASCII except spaces, \" and \\");
			}
		}
		names.push_back(name);
	}
	std::sort(names.begin(), names.end());
	names.erase(std::unique(names.begin(), names.end()), names.end());
	return StringUtil::Join(names, " ");
}

bool QuackapiScopesInclude(const string &granted, const string &required) {
	auto next = [](const string &text, idx_t &pos, idx_t &size) {
		while (pos < text.size() && text[pos] == ' ') {
			pos++;
		}
		auto end = MinValue<idx_t>(text.find(' ', pos), text.size());
		size = end - pos;
		return size > 0;
	};
	idx_t required_pos = 0, required_size;
	while (next(required, required_pos, required_size)) {
		bool found = false;
		idx_t granted_pos = 0, granted_size;
		while (!found && next(granted, granted_pos, granted_size)) {
			found = granted_size == required_size &&
			        granted.compare(granted_pos, granted_size, required, required_pos, required_size) == 0;
			granted_pos += granted_size;
		}
		if (!found) {
			return false;
		}
		required_pos += required_size;
	}
	return true;
}

string QuackapiConsumeScopes(string &rest, string &scopes) {
	string text;
	if (!QuackapiConsumeQuoted(rest, text)) {
		return "SCOPE expects a quoted string, for example SCOPE 'orders:read'";
	}
	try {
		text = QuackapiNormalizeScopes(text);
		if (text.empty()) {
			return "SCOPE must not be empty";
		}
		scopes = QuackapiNormalizeScopes(scopes + " " + text);
	} catch (std::exception &ex) {
		return ErrorData(ex).RawMessage();
	}
	return string();
}

//===--------------------------------------------------------------------===//
// The keys
//===--------------------------------------------------------------------===//

void QuackapiApiKeys::ApplyEntry(Key &key) {
	auto &entry = key.entry;
	if (!key.meter) {
		key.meter = make_shared_ptr<QuackapiApiKeyMeter>();
		key.meter->key_id = entry.id;
	}
	auto &meter = *key.meter;
	meter.stops_at.store(EarlierStop(entry.expires_at, entry.revoked_at), std::memory_order_release);
	shared_ptr<QuackapiApiKeyMeter::Quota> quota;
	if (entry.quota_period != QuackapiQuotaPeriod::NONE) {
		auto &shared = quotas[entry.quota_group];
		if (!shared) {
			shared = make_shared_ptr<QuackapiApiKeyMeter::Quota>();
		}
		quota = shared;
	}
	std::lock_guard<std::mutex> guard(meter.mutex);
	meter.quota = std::move(quota);
	meter.quota_limit = entry.quota;
	meter.quota_period = entry.quota_period;
}

void QuackapiApiKeys::Insert(QuackapiApiKeyEntry entry) {
	auto key = make_shared_ptr<Key>();
	key->entry = std::move(entry);
	ApplyEntry(*key);
	by_hash.emplace(HashIndex(key->entry.key_hash), key);
	by_id[key->entry.id] = key;
	keys.push_back(std::move(key));
}

void QuackapiApiKeys::Add(QuackapiApiKeyEntry &entry) {
	std::lock_guard<std::mutex> guard(mutex);
	if (entry.created_at == 0) {
		entry.created_at = NowMicros();
	}
	auto range = by_hash.equal_range(HashIndex(entry.key_hash));
	for (auto it = range.first; it != range.second; ++it) {
		auto &key = *it->second;
		if (!StringUtil::CIEquals(key.entry.auth_name, entry.auth_name) ||
		    !QuackapiConstantTimeEquals(key.entry.key_hash, entry.key_hash)) {
			continue;
		}
		if (key.entry.revoked_at != 0) {
			// A start script that adds a leaked key again must not bring it back.
			throw InvalidInputException("API key %s was revoked and cannot be added again. Create a new key",
			                            key.entry.id);
		}
		entry.id = key.entry.id;
		entry.created_at = key.entry.created_at;
		entry.rotated_from = key.entry.rotated_from;
		entry.quota_group = key.entry.quota_group;
		key.entry = entry;
		ApplyEntry(key);
		return;
	}
	while (entry.id.empty() || by_id.find(entry.id) != by_id.end()) {
		entry.id = NewKeyId();
	}
	if (entry.quota_group.empty()) {
		entry.quota_group = entry.id;
	}
	Insert(entry);
}

QuackapiApiKeyMatch QuackapiApiKeys::Find(const string &auth_name, const string &hash, int64_t now) {
	QuackapiApiKeyMatch match;
	std::lock_guard<std::mutex> guard(mutex);
	auto range = by_hash.equal_range(HashIndex(hash));
	for (auto it = range.first; it != range.second; ++it) {
		auto &key = *it->second;
		if (!StringUtil::CIEquals(key.entry.auth_name, auth_name) ||
		    !QuackapiConstantTimeEquals(key.entry.key_hash, hash)) {
			continue;
		}
		match.id = key.entry.id;
		if (key.entry.revoked_at != 0) {
			match.status = QuackapiApiKeyMatch::Status::REVOKED;
		} else if (key.meter->Stopped(now)) {
			match.status = QuackapiApiKeyMatch::Status::EXPIRED;
		} else {
			match.status = QuackapiApiKeyMatch::Status::VALID;
			match.subject = key.entry.subject;
			match.scopes = key.entry.scopes;
			match.meter = key.meter;
		}
		break;
	}
	return match;
}

shared_ptr<QuackapiApiKeys::Key> QuackapiApiKeys::FindById(const string &id) {
	auto entry = by_id.find(id);
	return entry == by_id.end() ? nullptr : entry->second;
}

bool QuackapiApiKeys::Revoke(const string &id, int64_t now) {
	std::lock_guard<std::mutex> guard(mutex);
	auto key = FindById(id);
	if (!key || key->entry.revoked_at != 0) {
		return false;
	}
	key->entry.revoked_at = now;
	ApplyEntry(*key);
	return true;
}

void QuackapiApiKeys::Rotate(const string &id, QuackapiApiKeyEntry &replacement, int64_t now, int64_t old_stops_at,
                             int64_t expires_at) {
	std::lock_guard<std::mutex> guard(mutex);
	auto old = FindById(id);
	if (!old) {
		throw InvalidInputException("API key \"%s\" does not exist", id);
	}
	if (old->meter->Stopped(now)) {
		throw InvalidInputException("API key %s was revoked or has expired. Create a new key", id);
	}
	for (auto &key : keys) {
		if (key->entry.rotated_from == id) {
			throw InvalidInputException("API key %s was already replaced by %s", id, key->entry.id);
		}
	}
	auto hash = replacement.key_hash;
	auto new_id = replacement.id;
	replacement = old->entry;
	replacement.key_hash = std::move(hash);
	replacement.id = std::move(new_id);
	replacement.rotated_from = id;
	replacement.created_at = now;
	if (expires_at != 0) {
		replacement.expires_at = expires_at;
	} else if (old->entry.expires_at != 0) {
		// The new key lives as long as the old one was meant to.
		replacement.expires_at = now + (old->entry.expires_at - old->entry.created_at);
	}
	Insert(replacement);
	if (old_stops_at <= now) {
		old->entry.revoked_at = now;
	} else {
		old->entry.expires_at = EarlierStop(old->entry.expires_at, old_stops_at);
	}
	ApplyEntry(*old);
}

void QuackapiApiKeys::RemoveScheme(const string &auth_name) {
	std::lock_guard<std::mutex> guard(mutex);
	vector<shared_ptr<Key>> kept;
	by_hash.clear();
	for (auto &key : keys) {
		if (StringUtil::CIEquals(key->entry.auth_name, auth_name)) {
			// Ends streams that this key opened.
			key->meter->stops_at.store(1, std::memory_order_release);
			by_id.erase(key->entry.id);
			quotas.erase(key->entry.quota_group);
			continue;
		}
		by_hash.emplace(HashIndex(key->entry.key_hash), key);
		kept.push_back(key);
	}
	keys = std::move(kept);
}

void QuackapiApiKeys::RenameScheme(const string &old_name, const string &new_name) {
	std::lock_guard<std::mutex> guard(mutex);
	for (auto &key : keys) {
		if (StringUtil::CIEquals(key->entry.auth_name, old_name)) {
			key->entry.auth_name = new_name;
		}
	}
}

vector<QuackapiApiKeyEntry> QuackapiApiKeys::Snapshot() {
	std::lock_guard<std::mutex> guard(mutex);
	vector<QuackapiApiKeyEntry> result;
	for (auto &key : keys) {
		result.push_back(key->entry);
	}
	return result;
}

vector<QuackapiApiKeyListing> QuackapiApiKeys::SnapshotListing(int64_t now) {
	std::lock_guard<std::mutex> guard(mutex);
	vector<QuackapiApiKeyListing> result;
	for (auto &key : keys) {
		QuackapiApiKeyListing row;
		row.entry = key->entry;
		auto &meter = *key->meter;
		std::lock_guard<std::mutex> meter_guard(meter.mutex);
		for (auto &day : meter.usage) {
			for (auto &counter : day.second) {
				row.requests += counter.second.requests;
				row.last_used_at = MaxValue(row.last_used_at, counter.second.last_used_at);
			}
		}
		if (meter.quota) {
			auto start = PeriodStart(meter.quota_period, DayOf(now));
			row.quota_resets_at = PeriodEndMicros(meter.quota_period, start);
			std::lock_guard<std::mutex> quota_guard(meter.quota->mutex);
			row.quota_used = meter.quota->period_start == start ? meter.quota->used : 0;
		}
		result.push_back(std::move(row));
	}
	return result;
}

//===--------------------------------------------------------------------===//
// Usage and quotas
//===--------------------------------------------------------------------===//

bool QuackapiApiKeys::Charge(QuackapiApiKeyMeter &meter, const string &route, int64_t now, int64_t &retry_after) {
	const auto day = DayOf(now);
	std::lock_guard<std::mutex> guard(meter.mutex);
	bool allowed = true;
	if (meter.quota) {
		auto start = PeriodStart(meter.quota_period, day);
		auto &quota = *meter.quota;
		std::lock_guard<std::mutex> quota_guard(quota.mutex);
		if (quota.period_start != start) {
			quota.period_start = start;
			quota.used = 0;
		}
		allowed = quota.used < meter.quota_limit;
		if (allowed) {
			quota.used++;
		} else {
			retry_after = (PeriodEndMicros(meter.quota_period, start) - now) / Interval::MICROS_PER_SEC + 1;
		}
	}
	auto days = meter.usage.find(day);
	if (days == meter.usage.end()) {
		meter.usage.erase(meter.usage.begin(), meter.usage.lower_bound(day - USAGE_DAYS));
		days = meter.usage.emplace(day, unordered_map<string, QuackapiApiKeyMeter::Counter>()).first;
	}
	auto &counter = days->second[route];
	(allowed ? counter.requests : counter.refused)++;
	counter.last_used_at = now;
	counter.unsaved = true;
	return allowed;
}

void QuackapiApiKeys::CountRefused(QuackapiApiKeyMeter &meter, const string &route, int64_t now) {
	std::lock_guard<std::mutex> guard(meter.mutex);
	auto &counter = meter.usage[DayOf(now)][route];
	counter.refused++;
	counter.last_used_at = now;
	counter.unsaved = true;
}

static void AppendUsage(vector<QuackapiApiKeyUsage> &rows, const string &key_id, date_t day, const string &route,
                        int64_t requests, int64_t refused, int64_t last_used_at) {
	QuackapiApiKeyUsage row;
	row.key_id = key_id;
	row.route = route;
	row.day = day;
	row.requests = requests;
	row.refused = refused;
	row.last_used_at = last_used_at;
	rows.push_back(std::move(row));
}

vector<QuackapiApiKeyUsage> QuackapiApiKeys::SnapshotUsage() {
	std::lock_guard<std::mutex> guard(mutex);
	vector<QuackapiApiKeyUsage> rows;
	for (auto &key : keys) {
		std::lock_guard<std::mutex> meter_guard(key->meter->mutex);
		for (auto &day : key->meter->usage) {
			for (auto &counter : day.second) {
				auto &count = counter.second;
				AppendUsage(rows, key->entry.id, day.first, counter.first, count.requests, count.refused,
				            count.last_used_at);
			}
		}
	}
	return rows;
}

vector<QuackapiApiKeyUsage> QuackapiApiKeys::TakeUnsavedUsage() {
	std::lock_guard<std::mutex> guard(mutex);
	vector<QuackapiApiKeyUsage> rows;
	for (auto &key : keys) {
		std::lock_guard<std::mutex> meter_guard(key->meter->mutex);
		for (auto &day : key->meter->usage) {
			for (auto &counter : day.second) {
				auto &count = counter.second;
				if (count.unsaved) {
					count.unsaved = false;
					AppendUsage(rows, key->entry.id, day.first, counter.first, count.requests, count.refused,
					            count.last_used_at);
				}
			}
		}
	}
	return rows;
}

void QuackapiApiKeys::MarkUnsaved(const vector<QuackapiApiKeyUsage> &usage) {
	std::lock_guard<std::mutex> guard(mutex);
	for (auto &row : usage) {
		if (auto key = FindById(row.key_id)) {
			std::lock_guard<std::mutex> meter_guard(key->meter->mutex);
			key->meter->usage[row.day][row.route].unsaved = true;
		}
	}
}

void QuackapiApiKeys::RestoreUsage(const vector<QuackapiApiKeyUsage> &usage, int64_t now) {
	const auto today = DayOf(now);
	std::lock_guard<std::mutex> guard(mutex);
	for (auto &row : usage) {
		auto key = FindById(row.key_id);
		if (!key || row.day < today - USAGE_DAYS) {
			continue;
		}
		auto &meter = *key->meter;
		std::lock_guard<std::mutex> meter_guard(meter.mutex);
		auto &counter = meter.usage[row.day][row.route];
		counter.requests += row.requests;
		counter.refused += row.refused;
		counter.last_used_at = MaxValue(counter.last_used_at, row.last_used_at);
		if (!meter.quota) {
			continue;
		}
		auto start = PeriodStart(meter.quota_period, today);
		std::lock_guard<std::mutex> quota_guard(meter.quota->mutex);
		if (meter.quota->period_start != start) {
			meter.quota->period_start = start;
			meter.quota->used = 0;
		}
		if (row.day >= start) {
			meter.quota->used += row.requests;
		}
	}
}

//===--------------------------------------------------------------------===//
// SQL functions
//===--------------------------------------------------------------------===//

namespace {

Value TimeOrNull(int64_t micros) {
	return micros == 0 ? Value(LogicalType::TIMESTAMP_TZ) : Value::TIMESTAMPTZ(timestamp_tz_t(micros));
}

Value ScopeList(const string &scopes) {
	vector<Value> names;
	for (auto &name : StringUtil::Split(scopes, ' ')) {
		if (!name.empty()) {
			names.emplace_back(name);
		}
	}
	return Value::LIST(LogicalType::VARCHAR, std::move(names));
}

const char *PeriodName(QuackapiQuotaPeriod period) {
	return period == QuackapiQuotaPeriod::DAY ? "day" : "month";
}

//! The options of one call, by name. All of them may come from a row or from a request.
struct KeyOptions {
	string label;
	string scopes;
	int64_t expires_at = 0;
	int64_t grace_until = 0;
	int64_t quota = 0;
	QuackapiQuotaPeriod quota_period = QuackapiQuotaPeriod::NONE;
};

struct KeyFunctionInfo : public TableFunctionInfo {
	KeyFunctionInfo(vector<string> arguments_p, vector<QuackapiColumn> options_p, vector<QuackapiColumn> columns_p,
	                vector<Value> (*run_p)(ClientContext &, const vector<string> &, const KeyOptions &))
	    : arguments(std::move(arguments_p)), options(std::move(options_p)), columns(std::move(columns_p)), run(run_p) {
	}
	vector<string> arguments;
	vector<QuackapiColumn> options;
	vector<QuackapiColumn> columns;
	vector<Value> (*run)(ClientContext &context, const vector<string> &arguments, const KeyOptions &options);
};

struct KeyFunctionBindData : public TableFunctionData {
	string function;
	shared_ptr<KeyFunctionInfo> info;
	//! Names of the options that the call gives.
	vector<string> options;
	//! Their values when every argument is a constant. Otherwise they are the input columns after the positional ones.
	vector<Value> constants;
};

//! Arguments can come from another table. Then they all arrive as columns, a named argument as a column with that name.
unique_ptr<FunctionData> KeyFunctionBind(ClientContext &, TableFunctionBindInput &input,
                                         vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto result = make_uniq<KeyFunctionBindData>();
	result->function = input.table_function.GetName().GetIdentifierName();
	result->info = shared_ptr_cast<TableFunctionInfo, KeyFunctionInfo>(input.table_function.function_info);
	auto &info = *result->info;
	auto unnamed = [&]() {
		vector<string> options;
		for (auto &option : info.options) {
			options.push_back(option.name);
		}
		return BinderException("%s: after %s come only named arguments: %s", result->function,
		                       StringUtil::Join(info.arguments, ", "), StringUtil::Join(options, ", "));
	};
	const bool constant = !input.inputs.empty();
	if (constant) {
		if (input.inputs.size() > info.arguments.size()) {
			throw unnamed();
		}
		for (auto &option : input.named_parameters) {
			result->options.push_back(option.first.GetIdentifierName());
			result->constants.push_back(option.second);
		}
	}
	for (idx_t i = info.arguments.size(); !constant && i < input.input_table_names.size(); i++) {
		auto name = StringUtil::Lower(input.input_table_names[i].GetIdentifierName());
		if (std::none_of(info.options.begin(), info.options.end(),
		                 [&](const QuackapiColumn &option) { return option.name == name; })) {
			throw unnamed();
		}
		if (std::find(result->options.begin(), result->options.end(), name) != result->options.end()) {
			throw BinderException("%s: %s is given twice", result->function, name);
		}
		result->options.push_back(std::move(name));
	}
	for (auto &column : info.columns) {
		names.emplace_back(column.name);
		return_types.push_back(column.type);
	}
	return std::move(result);
}

int64_t AfterNow(int64_t now, const Value &interval) {
	auto length = interval.DefaultCastAs(LogicalType::INTERVAL).GetValue<interval_t>();
	return Interval::Add(timestamp_t(now), length).value;
}

KeyOptions ReadOptions(const string &function, const vector<string> &names, const vector<Value> &values, int64_t now) {
	KeyOptions result;
	bool has_period = false, has_quota = false;
	for (idx_t i = 0; i < names.size(); i++) {
		auto &name = names[i];
		auto &value = values[i];
		if (value.IsNull()) {
			continue;
		}
		if (name == "name") {
			result.label = value.ToString();
		} else if (name == "scopes") {
			auto list = value.DefaultCastAs(LogicalType::LIST(LogicalType::VARCHAR));
			for (auto &scope : ListValue::GetChildren(list)) {
				if (!scope.IsNull()) {
					result.scopes += scope.ToString() + " ";
				}
			}
			result.scopes = QuackapiNormalizeScopes(result.scopes);
		} else if (name == "expires_in" || name == "expires_at") {
			if (result.expires_at != 0) {
				throw InvalidInputException("%s: give expires_in or expires_at, not both", function);
			}
			result.expires_at = name == "expires_in"
			                        ? AfterNow(now, value)
			                        : value.DefaultCastAs(LogicalType::TIMESTAMP_TZ).GetValue<timestamp_tz_t>().value;
			if (result.expires_at <= now) {
				throw InvalidInputException("%s: %s must be in the future", function, name);
			}
		} else if (name == "grace") {
			result.grace_until = AfterNow(now, value);
			if (result.grace_until < now) {
				throw InvalidInputException("%s: grace must not be negative", function);
			}
		} else if (name == "quota") {
			has_quota = true;
			result.quota = value.DefaultCastAs(LogicalType::BIGINT).GetValue<int64_t>();
			if (result.quota < 1) {
				throw InvalidInputException("%s: quota must be at least 1", function);
			}
		} else {
			D_ASSERT(name == "quota_per");
			has_period = true;
			auto period = StringUtil::Lower(value.ToString());
			if (period != "day" && period != "month") {
				throw InvalidInputException("%s: quota_per is 'day' or 'month'", function);
			}
			result.quota_period = period == "day" ? QuackapiQuotaPeriod::DAY : QuackapiQuotaPeriod::MONTH;
		}
	}
	if (has_quota != has_period) {
		throw InvalidInputException("%s: quota and quota_per belong together, for example quota := 1000, "
		                            "quota_per := 'day'",
		                            function);
	}
	return result;
}

struct KeyFunctionLocalState : public LocalTableFunctionState {
	bool answered = false;
};

unique_ptr<LocalTableFunctionState> KeyFunctionInitLocal(ExecutionContext &, TableFunctionInitInput &,
                                                         GlobalTableFunctionState *) {
	return make_uniq<KeyFunctionLocalState>();
}

//! Called with the same arguments until it returns no rows: with constant arguments DuckDB looks at nothing else.
OperatorResultType KeyFunctionExec(ExecutionContext &context, TableFunctionInput &input, DataChunk &arguments,
                                   DataChunk &output) {
	auto &bind_data = input.bind_data->Cast<KeyFunctionBindData>();
	auto &info = *bind_data.info;
	auto &local = input.local_state->Cast<KeyFunctionLocalState>();
	if (local.answered) {
		local.answered = false;
		output.SetChildCardinality(0);
		return OperatorResultType::NEED_MORE_INPUT;
	}
	local.answered = true;
	const auto count = arguments.size();
	try {
		for (idx_t row = 0; row < count; row++) {
			vector<string> positional;
			for (idx_t i = 0; i < info.arguments.size(); i++) {
				auto value = arguments.GetValue(i, row);
				if (value.IsNull() || value.ToString().empty()) {
					throw InvalidInputException("%s: %s must not be empty", bind_data.function, info.arguments[i]);
				}
				positional.push_back(value.ToString());
			}
			auto values = bind_data.constants;
			for (idx_t i = info.arguments.size(); i < arguments.ColumnCount(); i++) {
				values.push_back(arguments.GetValue(i, row));
			}
			auto options = ReadOptions(bind_data.function, bind_data.options, values, NowMicros());
			auto columns = info.run(context.client, positional, options);
			for (idx_t i = 0; i < columns.size(); i++) {
				output.SetValue(i, row, columns[i]);
			}
		}
	} catch (...) {
		// The keys of the rows before it have changed, and must not change back at a restart.
		try {
			QuackapiKeepSaved(context.client);
		} catch (const std::exception &) { // NOLINT: the server tries again
		}
		throw;
	}
	output.SetChildCardinality(count);
	QuackapiKeepSaved(context.client);
	return OperatorResultType::HAVE_MORE_OUTPUT;
}

TableFunction KeyFunction(const char *name, shared_ptr<KeyFunctionInfo> info) {
	FunctionSignature signature;
	for (auto &argument : info->arguments) {
		signature.AddParameter(Identifier(argument), LogicalType(LogicalType::VARCHAR));
	}
	signature.AddParameter("options", LogicalType(LogicalType::ANY), {}, FunctionParameterKind::VAR_POSITIONAL);
	for (auto &option : info->options) {
		signature.AddParameter(Identifier(option.name), option.type, Value(option.type),
		                       FunctionParameterKind::KEYWORD_ONLY);
	}
	TableFunction function(name, std::move(signature), nullptr, KeyFunctionBind, nullptr, KeyFunctionInitLocal);
	function.in_out_function = KeyFunctionExec;
	function.function_info = std::move(info);
	return function;
}

QuackapiApiKeyEntry NewEntry(const string &auth_name, const string &raw_key, const string &subject,
                             const KeyOptions &options) {
	QuackapiApiKeyEntry entry;
	entry.auth_name = auth_name;
	entry.key_hash = QuackapiSha256(raw_key);
	entry.subject = subject;
	entry.label = options.label;
	entry.scopes = options.scopes;
	entry.expires_at = options.expires_at;
	entry.quota = options.quota;
	entry.quota_period = options.quota_period;
	return entry;
}

vector<QuackapiColumn> NewKeyColumns() {
	return {{"key_id", LogicalType::VARCHAR},
	        {"api_key", LogicalType::VARCHAR},
	        {"subject", LogicalType::VARCHAR},
	        {"scopes", LogicalType::LIST(LogicalType::VARCHAR)},
	        {"expires_at", LogicalType::TIMESTAMP_TZ}};
}

vector<Value> NewKeyRow(const QuackapiApiKeyEntry &entry, const string &raw_key) {
	return {Value(entry.id), Value(raw_key), Value(entry.subject), ScopeList(entry.scopes),
	        TimeOrNull(entry.expires_at)};
}

vector<Value> CreateKey(ClientContext &context, const vector<string> &arguments, const KeyOptions &options) {
	auto id = NewKeyId();
	auto raw_key = NewKey(id);
	auto entry = NewEntry(arguments[0], raw_key, arguments[1], options);
	entry.id = std::move(id);
	QuackapiState::Get(*context.db).AddApiKey(entry);
	return NewKeyRow(entry, raw_key);
}

vector<Value> RotateKey(ClientContext &context, const vector<string> &arguments, const KeyOptions &options) {
	QuackapiApiKeyEntry entry;
	entry.id = NewKeyId();
	auto raw_key = NewKey(entry.id);
	entry.key_hash = QuackapiSha256(raw_key);
	QuackapiState::Get(*context.db)
	    .ApiKeys()
	    .Rotate(arguments[0], entry, NowMicros(), options.grace_until, options.expires_at);
	return NewKeyRow(entry, raw_key);
}

vector<Value> AddKey(ClientContext &context, const vector<string> &arguments, const KeyOptions &options) {
	auto entry = NewEntry(arguments[0], arguments[1], arguments[2], options);
	QuackapiState::Get(*context.db).AddApiKey(entry);
	return {Value(entry.subject)};
}

void RevokeKeyFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &keys = QuackapiState::Get(*state.GetContext().db).ApiKeys();
	result.SetVectorType(VectorType::FLAT_VECTOR);
	bool changed = false;
	for (idx_t row = 0; row < args.size(); row++) {
		auto id = args.GetValue(0, row);
		if (id.IsNull()) {
			result.SetValue(row, Value(LogicalType::BOOLEAN));
			continue;
		}
		const bool revoked = keys.Revoke(id.ToString(), NowMicros());
		changed = changed || revoked;
		result.SetValue(row, Value::BOOLEAN(revoked));
	}
	if (changed) {
		QuackapiKeepSaved(state.GetContext());
	}
}

vector<QuackapiApiKeyListing> ListKeys(ClientContext &context, const vector<Value> &) {
	return QuackapiState::Get(*context.db).ApiKeys().SnapshotListing(NowMicros());
}

vector<Value> KeyRow(const QuackapiApiKeyListing &row) {
	auto &entry = row.entry;
	const bool has_quota = entry.quota_period != QuackapiQuotaPeriod::NONE;
	const char *status = "active";
	if (entry.revoked_at != 0) {
		status = "revoked";
	} else if (entry.expires_at != 0 && entry.expires_at <= NowMicros()) {
		status = "expired";
	}
	return {Value(entry.id),
	        Value(entry.auth_name),
	        Value(entry.subject),
	        QuackapiTextOrNull(entry.label),
	        ScopeList(entry.scopes),
	        Value(status),
	        TimeOrNull(entry.created_at),
	        TimeOrNull(entry.expires_at),
	        TimeOrNull(entry.revoked_at),
	        QuackapiTextOrNull(entry.rotated_from),
	        has_quota ? Value::BIGINT(entry.quota) : Value(LogicalType::BIGINT),
	        has_quota ? Value(PeriodName(entry.quota_period)) : Value(LogicalType::VARCHAR),
	        has_quota ? Value::BIGINT(row.quota_used) : Value(LogicalType::BIGINT),
	        TimeOrNull(row.quota_resets_at),
	        Value::BIGINT(row.requests),
	        TimeOrNull(row.last_used_at)};
}

vector<QuackapiApiKeyUsage> ListUsage(ClientContext &context, const vector<Value> &) {
	return QuackapiState::Get(*context.db).ApiKeys().SnapshotUsage();
}

vector<Value> UsageRow(const QuackapiApiKeyUsage &row) {
	return {Value(row.key_id),           Value(row.route),           Value::DATE(row.day),
	        Value::BIGINT(row.requests), Value::BIGINT(row.refused), TimeOrNull(row.last_used_at)};
}

} // namespace

void RegisterQuackapiApiKeyFunctions(ExtensionLoader &loader) {
	const vector<QuackapiColumn> settings {
	    {"name", LogicalType::VARCHAR},        {"scopes", LogicalType::LIST(LogicalType::VARCHAR)},
	    {"expires_in", LogicalType::INTERVAL}, {"expires_at", LogicalType::TIMESTAMP_TZ},
	    {"quota", LogicalType::BIGINT},        {"quota_per", LogicalType::VARCHAR}};
	QuackapiRegister(loader, KeyFunction("quackapi_create_api_key",
	                                     make_shared_ptr<KeyFunctionInfo>(vector<string> {"auth_name", "subject"},
	                                                                      settings, NewKeyColumns(), CreateKey)));
	QuackapiRegister(loader, KeyFunction("quackapi_rotate_api_key",
	                                     make_shared_ptr<KeyFunctionInfo>(
	                                         vector<string> {"key_id"},
	                                         vector<QuackapiColumn> {{"grace", LogicalType::INTERVAL},
	                                                                 {"expires_in", LogicalType::INTERVAL},
	                                                                 {"expires_at", LogicalType::TIMESTAMP_TZ}},
	                                         NewKeyColumns(), RotateKey)));
	QuackapiRegister(loader, KeyFunction("quackapi_add_api_key",
	                                     make_shared_ptr<KeyFunctionInfo>(
	                                         vector<string> {"auth_name", "raw_key", "subject"}, settings,
	                                         vector<QuackapiColumn> {{"subject", LogicalType::VARCHAR}}, AddKey)));

	ScalarFunction revoke("quackapi_revoke_api_key", {LogicalType::VARCHAR}, LogicalType::BOOLEAN, RevokeKeyFunction);
	revoke.SetVolatile();
	RegisterFallible(loader, revoke);

	QuackapiRegister(
	    loader, QuackapiListing<QuackapiApiKeyListing>::Function("quackapi_api_keys", {},
	                                                             {{"key_id", LogicalType::VARCHAR},
	                                                              {"auth_name", LogicalType::VARCHAR},
	                                                              {"subject", LogicalType::VARCHAR},
	                                                              {"name", LogicalType::VARCHAR},
	                                                              {"scopes", LogicalType::LIST(LogicalType::VARCHAR)},
	                                                              {"status", LogicalType::VARCHAR},
	                                                              {"created_at", LogicalType::TIMESTAMP_TZ},
	                                                              {"expires_at", LogicalType::TIMESTAMP_TZ},
	                                                              {"revoked_at", LogicalType::TIMESTAMP_TZ},
	                                                              {"rotated_from", LogicalType::VARCHAR},
	                                                              {"quota", LogicalType::BIGINT},
	                                                              {"quota_per", LogicalType::VARCHAR},
	                                                              {"quota_used", LogicalType::BIGINT},
	                                                              {"quota_resets_at", LogicalType::TIMESTAMP_TZ},
	                                                              {"requests", LogicalType::BIGINT},
	                                                              {"last_used_at", LogicalType::TIMESTAMP_TZ}},
	                                                             ListKeys, KeyRow));
	QuackapiRegister(loader,
	                 QuackapiListing<QuackapiApiKeyUsage>::Function("quackapi_api_key_usage", {},
	                                                                {{"key_id", LogicalType::VARCHAR},
	                                                                 {"route", LogicalType::VARCHAR},
	                                                                 {"day", LogicalType::DATE},
	                                                                 {"requests", LogicalType::BIGINT},
	                                                                 {"refused", LogicalType::BIGINT},
	                                                                 {"last_used_at", LogicalType::TIMESTAMP_TZ}},
	                                                                ListUsage, UsageRow));
}

} // namespace duckdb
