#include "quackapi_type_issue.hpp"

#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/date.hpp"

#include "quackapi_param.hpp"
#include "quackapi_util.hpp"

#include <cmath>

namespace duckdb {

namespace {

//! An ENUM made from a table column can have thousands of values.
constexpr idx_t MAX_LISTED_ENUM_VALUES = 20;

//! Pydantic's reasons for a date and a time, in the order in which it looks for them. Empty when there is none: DuckDB
//! reads more spellings than Pydantic, and refuses some for reasons of its own.
class DateTimeReason {
public:
	explicit DateTimeReason(const string &text_p) : text(text_p) {
	}

	string Date() {
		int32_t year, month, day;
		if (text.size() < 10) {
			return "input is too short";
		}
		if (!Digits(0, 4, year)) {
			return "invalid character in year";
		}
		if (text[4] != '-') {
			return "invalid date separator, expected `-`";
		}
		if (!Digits(5, 2, month)) {
			return "invalid character in month";
		}
		if (text[7] != '-') {
			return "invalid date separator, expected `-`";
		}
		if (!Digits(8, 2, day)) {
			return "invalid character in day";
		}
		if (month < 1 || month > 12) {
			return "month value is outside expected range of 1-12";
		}
		return duckdb::Date::IsValid(year, month, day) ? string() : "day value is outside expected range";
	}

	string DateWithTime() {
		auto reason = Date();
		if (!reason.empty() || text.size() == 10) {
			return reason;
		}
		if (string("Tt_ ").find(text[10]) == string::npos) {
			return "invalid datetime separator, expected `T`, `t`, `_` or space";
		}
		return Time(11);
	}

	string Time(idx_t start) {
		int32_t hour, minute, second;
		if (text.size() < start + 5) {
			return "input is too short";
		}
		if (!Digits(start, 2, hour)) {
			return "invalid character in hour";
		}
		if (text[start + 2] != ':') {
			return "invalid time separator, expected `:`";
		}
		if (!Digits(start + 3, 2, minute)) {
			return "invalid character in minute";
		}
		if (hour > 23) {
			return "hour value is outside expected range of 0-23";
		}
		if (minute > 59) {
			return "minute value is outside expected range of 0-59";
		}
		auto end = start + 5;
		if (end < text.size() && text[end] == ':') {
			if (text.size() < end + 3) {
				return "input is too short";
			}
			if (!Digits(end + 1, 2, second)) {
				return "invalid character in second";
			}
			if (second > 59) {
				return "second value is outside expected range of 0-59";
			}
			end += 3;
			if (end < text.size() && text[end] == '.') {
				end = MinValue(text.find_first_not_of("0123456789", end + 1), text.size());
			}
		}
		return end == text.size() || string("Zz+-").find(text[end]) != string::npos ? string()
		                                                                            : "invalid timezone sign";
	}

private:
	bool Digits(idx_t start, idx_t count, int32_t &number) const {
		number = 0;
		for (idx_t i = start; i < start + count; i++) {
			if (!StringUtil::CharacterIsDigit(text[i])) {
				return false;
			}
			number = number * 10 + (text[i] - '0');
		}
		return true;
	}

	const string &text;
};

string UuidReason(const string &text) {
	for (idx_t i = 0; i < text.size(); i++) {
		if (StringUtil::CharacterIsHex(text[i]) || text[i] == '-') {
			continue;
		}
		// The whole character, which can be more than one byte.
		auto end = i + 1;
		while (end < text.size() && (static_cast<unsigned char>(text[end]) & 0xc0) == 0x80) {
			end++;
		}
		return "invalid character: found `" + text.substr(i, end - i) + "` at " + std::to_string(i + 1);
	}
	auto groups = StringUtil::Split(text, '-');
	if (groups.size() < 2) {
		return "invalid length: expected length 32 for simple format, found " + std::to_string(text.size());
	}
	static constexpr idx_t GROUP_LENGTHS[] = {8, 4, 4, 4, 12};
	if (groups.size() != 5) {
		return "invalid group count: expected 5, found " + std::to_string(groups.size());
	}
	for (idx_t i = 0; i < groups.size(); i++) {
		if (groups[i].size() != GROUP_LENGTHS[i]) {
			return "invalid group length in group " + std::to_string(i) + ": expected " +
			       std::to_string(GROUP_LENGTHS[i]) + ", found " + std::to_string(groups[i].size());
		}
	}
	return string();
}

string WithReason(const string &message, const string &reason) {
	return reason.empty() ? message : message + ", " + reason;
}

string Digits(idx_t count) {
	return std::to_string(count) + " digit" + (count == 1 ? "" : "s");
}

string EnumMessage(const LogicalType &type) {
	auto count = EnumType::GetSize(type);
	if (count == 0 || count > MAX_LISTED_ENUM_VALUES) {
		return "Input should be one of the allowed values";
	}
	string message = "Input should be ";
	for (idx_t i = 0; i < count; i++) {
		message += i == 0 ? "" : i + 1 == count ? " or " : ", ";
		message += "'" + EnumType::GetString(type, i).GetString() + "'";
	}
	return message;
}

//! The message and the type for a whole number.
std::pair<string, string> IntegerProblem(const LogicalType &type, QuackapiInputKind kind, const string &text) {
	if (kind == QuackapiInputKind::OTHER) {
		return {"Input should be a valid integer", "int_type"};
	}
	if (kind == QuackapiInputKind::TEXT && !QuackapiIsWholeNumber(text)) {
		return {"Input should be a valid integer, unable to parse string as an integer", "int_parsing"};
	}
	Value number;
	if (!QuackapiIsWholeValue(text) && QuackapiTryCast(Value(text), LogicalType::DOUBLE, number) &&
	    std::isfinite(number.GetValue<double>())) {
		return {"Input should be a valid integer, got a number with a fractional part", "int_from_float"};
	}
	if (!type.IsIntegral()) {
		return {"Unable to parse input string as an integer, exceeded maximum size", "int_parsing_size"};
	}
	// Any other whole number: it is too large or too small for the type, as for Field(ge=..., le=...).
	if (text[0] == '-') {
		return {"Input should be greater than or equal to " + Value::MinimumValue(type).ToString(),
		        "greater_than_equal"};
	}
	return {"Input should be less than or equal to " + Value::MaximumValue(type).ToString(), "less_than_equal"};
}

std::pair<string, string> DecimalProblem(const LogicalType &type, QuackapiInputKind kind, const string &text) {
	if (kind == QuackapiInputKind::OTHER) {
		return {"Decimal input should be an integer, float, string or Decimal object", "decimal_type"};
	}
	Value number;
	if (text.empty() || !QuackapiTryCast(Value(text), LogicalType::DOUBLE, number)) {
		return {"Input should be a valid decimal", "decimal_parsing"};
	}
	const auto digits = text.substr(0, text.find_first_of("eE"));
	if (digits.find_first_of("0123456789") == string::npos) {
		return {"Input should be a finite number", "finite_number"};
	}
	const idx_t width = DecimalType::GetWidth(type);
	const auto first = digits.find_first_of("123456789");
	idx_t count = 0;
	for (idx_t i = first; i < digits.size(); i++) {
		count += StringUtil::CharacterIsDigit(digits[i]);
	}
	if (count > width || digits.size() != text.size()) {
		return {"Decimal input should have no more than " + Digits(width) + " in total", "decimal_max_digits"};
	}
	return {"Decimal input should have no more than " + Digits(width - DecimalType::GetScale(type)) +
	            " before the decimal point",
	        "decimal_whole_digits"};
}

std::pair<string, string> TypeProblem(const LogicalType &type, QuackapiInputKind kind, const string &text) {
	const bool is_text = kind == QuackapiInputKind::TEXT;
	if (type.IsJSONType()) {
		return {"Input should be valid JSON", "json_invalid"};
	}
	if (type.IsIntegral()) {
		return IntegerProblem(type, kind, text);
	}
	switch (type.id()) {
	case LogicalTypeId::BIGNUM:
		return IntegerProblem(type, kind, text);
	case LogicalTypeId::DECIMAL:
		return DecimalProblem(type, kind, text);
	case LogicalTypeId::ENUM:
		return {EnumMessage(type), "enum"};
	case LogicalTypeId::FLOAT:
	case LogicalTypeId::DOUBLE:
		if (kind == QuackapiInputKind::NUMBER) {
			return {"Input should be a finite number", "finite_number"};
		}
		return is_text ? std::make_pair("Input should be a valid number, unable to parse string as a number",
		                                "float_parsing")
		               : std::make_pair("Input should be a valid number", "float_type");
	case LogicalTypeId::BOOLEAN:
		return is_text || (kind == QuackapiInputKind::NUMBER && QuackapiIsWholeValue(text))
		           ? std::make_pair("Input should be a valid boolean, unable to interpret input", "bool_parsing")
		           : std::make_pair("Input should be a valid boolean", "bool_type");
	// A parameter without a type of its own is text.
	case LogicalTypeId::UNKNOWN:
	case LogicalTypeId::VARCHAR:
	case LogicalTypeId::CHAR:
		return {"Input should be a valid string", "string_type"};
	case LogicalTypeId::DATE:
		if (!is_text) {
			return {"Input should be a valid date", "date_type"};
		}
		return {WithReason("Input should be a valid date or datetime", DateTimeReason(text).DateWithTime()),
		        "date_from_datetime_parsing"};
	case LogicalTypeId::TIMESTAMP:
	case LogicalTypeId::TIMESTAMP_SEC:
	case LogicalTypeId::TIMESTAMP_MS:
	case LogicalTypeId::TIMESTAMP_NS:
	case LogicalTypeId::TIMESTAMP_TZ:
	case LogicalTypeId::TIMESTAMP_TZ_NS: {
		if (!is_text) {
			return {"Input should be a valid datetime", "datetime_type"};
		}
		auto reason = DateTimeReason(text).Date();
		if (reason.empty() && text.size() > 10) {
			// All that Pydantic says when the time is wrong.
			reason = "unexpected extra characters at the end of the input";
		}
		return {WithReason("Input should be a valid datetime or date", reason), "datetime_from_date_parsing"};
	}
	case LogicalTypeId::TIME:
	case LogicalTypeId::TIME_NS:
	case LogicalTypeId::TIME_TZ:
		if (!is_text) {
			return {"Input should be a valid time", "time_type"};
		}
		return {WithReason("Input should be in a valid time format", DateTimeReason(text).Time(0)), "time_parsing"};
	case LogicalTypeId::INTERVAL:
		// Pydantic's reasons are about ISO 8601, and DuckDB reads '3 days'.
		return {"Input should be a valid timedelta", is_text ? "time_delta_parsing" : "time_delta_type"};
	case LogicalTypeId::UUID:
		return is_text
		           ? std::make_pair(WithReason("Input should be a valid UUID", UuidReason(text)),
		                            string("uuid_parsing"))
		           : std::make_pair(string("UUID input should be a string, bytes or UUID object"), string("uuid_type"));
	case LogicalTypeId::BLOB:
		return {"Input should be a valid bytes", "bytes_type"};
	case LogicalTypeId::LIST:
	case LogicalTypeId::ARRAY:
		return {"Input should be a valid list", "list_type"};
	case LogicalTypeId::MAP:
		return {"Input should be a valid dictionary", "dict_type"};
	case LogicalTypeId::STRUCT:
		return {"Input should be a valid dictionary or object to extract fields from", "model_attributes_type"};
	// Pydantic has no such types, so these are the general type of a value that a rule refuses.
	case LogicalTypeId::BIT:
		return {"Input should be a string of the digits 0 and 1", "value_error"};
	case LogicalTypeId::GEOMETRY:
		return {"Input should be a valid geometry", "value_error"};
	default:
		return {"Input should be a valid value for this field", "value_error"};
	}
}

} // namespace

QuackapiInputKind QuackapiJsonKind(const string &json) {
	const auto first = json.find_first_not_of(" \t\r\n");
	if (first == string::npos || json[first] == '"') {
		return QuackapiInputKind::TEXT;
	}
	return json[first] == '-' || StringUtil::CharacterIsDigit(json[first]) ? QuackapiInputKind::NUMBER
	                                                                       : QuackapiInputKind::OTHER;
}

QuackapiValidationIssue QuackapiTypeIssue(const string &loc_json, const LogicalType &type, QuackapiInputKind kind,
                                          const string &text) {
	auto problem = TypeProblem(type, kind, text);
	return {loc_json, std::move(problem.first), std::move(problem.second)};
}

QuackapiValidationIssue QuackapiUnicodeIssue(const string &loc_json) {
	return {loc_json, "Input should be a valid string, unable to parse raw data as a unicode string", "string_unicode"};
}

QuackapiValidationIssue QuackapiItemCountIssue(const string &loc_json, bool too_short, idx_t limit, idx_t count) {
	return {loc_json,
	        "List should have at " + string(too_short ? "least " : "most ") + std::to_string(limit) + " item" +
	            (limit == 1 ? "" : "s") + " after validation, not " + std::to_string(count),
	        too_short ? "too_short" : "too_long"};
}

} // namespace duckdb
