#pragma once

#include <algorithm>
#include <mutex>
#include <typeinfo>

#include "duckdb/common/exception.hpp"
#include "duckdb/common/shared_ptr.hpp"
#include "duckdb/common/string.hpp"
#include "duckdb/common/vector.hpp"

#include "quackapi_staging.hpp"

namespace duckdb {

//! What a kind of definition is called. The struct of each kind has one, as KIND.
struct QuackapiKind {
	//! In a file, and in what is listed from it.
	const char *name;
	//! At the start of a message.
	const char *title;
	//! As in CREATE OR REPLACE <noun>.
	const char *noun;
	//! Another noun that CREATE and DROP accept.
	const char *other_noun = nullptr;
};

//! While one lives, this thread takes names that differ only in case for two names. Only for restoring: older versions
//! told such names apart, so a file can hold both.
class QuackapiExactNames {
public:
	QuackapiExactNames();
	~QuackapiExactNames();
	QuackapiExactNames(const QuackapiExactNames &) = delete;
	QuackapiExactNames &operator=(const QuackapiExactNames &) = delete;
};
//! Whether two definitions have the same name. Case does not count, as in SQL.
bool QuackapiSameName(const string &left, const string &right);

//! The exact name first: a restored file can hold names that differ only in case.
template <class ENTRIES>
auto QuackapiFindNamed(ENTRIES &entries, const string &name) {
	auto exact = std::find_if(entries.begin(), entries.end(), [&](const auto &entry) { return entry.name == name; });
	return exact != entries.end() ? exact : std::find_if(entries.begin(), entries.end(), [&](const auto &entry) {
		return QuackapiSameName(entry.name, name);
	});
}

//! Adds a definition, or replaces the one with its name, which keeps its spelling: jobs, bindings and usage go by it.
template <class T>
T &QuackapiPutNamed(vector<T> &entries, const T &entry, bool or_replace) {
	auto existing = QuackapiFindNamed(entries, entry.name);
	or_replace = QuackapiMayReplace(typeid(T), entry.name, existing != entries.end(), or_replace);
	if (existing == entries.end()) {
		entries.push_back(entry);
		return entries.back();
	}
	if (!or_replace) {
		throw InvalidInputException("%s \"%s\" already exists — use CREATE OR REPLACE %s", T::KIND.title, entry.name,
		                            T::KIND.noun);
	}
	auto name = existing->name;
	*existing = entry;
	existing->name = std::move(name);
	return *existing;
}

//! Puts the definitions of a kind in its order. Most stay in the order in which they were created.
template <class T>
void QuackapiArrange(vector<T> &) {
}

//! The definitions of one kind. A change makes another list, so that whoever reads holds no lock while it looks at one,
//! and sees all of the change or nothing.
template <class T>
class QuackapiRegistry {
public:
	using Definition = T;

	shared_ptr<const vector<T>> Now() {
		std::lock_guard<std::mutex> lock(mutex);
		return entries;
	}
	vector<T> Snapshot() {
		return *Now();
	}
	void Set(shared_ptr<const vector<T>> changed) {
		std::lock_guard<std::mutex> lock(mutex);
		entries.swap(changed);
	}
	void Set(vector<T> changed) {
		QuackapiArrange(changed);
		Set(make_shared_ptr<const vector<T>>(std::move(changed)));
	}
	//! `edit` gets a copy and returns whether it changed it.
	template <class EDIT>
	void Edit(EDIT edit) {
		auto changed = Snapshot();
		if (edit(changed)) {
			Set(std::move(changed));
		}
	}

private:
	std::mutex mutex;
	shared_ptr<const vector<T>> entries = make_shared_ptr<const vector<T>>();
};

} // namespace duckdb
