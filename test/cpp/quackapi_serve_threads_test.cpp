// quackapi_serve(threads := N) resizes DuckDB's scheduler. Resizing joins every worker, so doing it from the task that
// runs the table function made a worker join itself: std::system_error "Resource deadlock avoided", then
// std::terminate. Which thread picks the task up is a race, so this repeats the first serve of a fresh database.
#include "duckdb.h"
#include <atomic>
#include <chrono>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>
static std::string Ask(duckdb_connection con, const std::string &sql) {
	duckdb_result result;
	auto state = duckdb_query(con, sql.c_str(), &result);
	if (state == DuckDBError) {
		std::string error = duckdb_result_error(&result);
		duckdb_destroy_result(&result);
		throw std::runtime_error(sql + ": " + error);
	}
	std::string answer;
	if (duckdb_row_count(&result) > 0 && duckdb_column_count(&result) > 0) {
		auto text = duckdb_value_varchar(&result, 0, 0);
		answer = text ? text : "";
		duckdb_free(text);
	}
	duckdb_destroy_result(&result);
	return answer;
}
static void Expect(duckdb_connection con, const std::string &sql, const std::string &wanted) {
	auto answer = Ask(con, sql);
	if (answer != wanted) {
		throw std::runtime_error(sql + ": expected " + wanted + ", got " + answer);
	}
}
static void ServeOnce(const std::string &load, int port, bool block) {
	duckdb_config config;
	duckdb_create_config(&config);
	duckdb_set_config(config, "allow_unsigned_extensions", "true");
	duckdb_set_config(config, "threads", "4");
	duckdb_database db;
	char *open_error = nullptr;
	auto opened = duckdb_open_ext(nullptr, &db, config, &open_error);
	duckdb_destroy_config(&config);
	if (opened == DuckDBError) {
		std::string error = open_error ? open_error : "open failed";
		duckdb_free(open_error);
		throw std::runtime_error(error);
	}
	duckdb_connection control;
	duckdb_connect(db, &control);
	Ask(control, load);
	auto listen = std::to_string(port);
	auto serve = "FROM quackapi_serve(" + listen + ", threads := 2, http_client := 'httplib', access_log := false";
	if (!block) {
		Expect(control, serve + ")", "http://127.0.0.1:" + listen);
	} else {
		// The blocking call keeps one worker for as long as it serves, so the resize has to be over before it starts.
		std::string failure;
		std::atomic<bool> returned {false};
		std::thread serving([&] {
			duckdb_connection held;
			duckdb_connect(db, &held);
			try {
				Ask(held, serve + ", block := true)");
			} catch (const std::exception &error) {
				failure = error.what();
			}
			duckdb_disconnect(&held);
			returned = true;
		});
		while (!returned && Ask(control, "SELECT count(*) FROM quackapi_servers()") != "1") {
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		}
		std::string wrong;
		try {
			Expect(control, "SELECT current_setting('threads')", "2");
			Expect(control, "SELECT sum(range) FROM range(1000000)", "499999500000");
		} catch (const std::exception &error) {
			wrong = error.what();
		}
		Ask(control, "FROM quackapi_stop()");
		serving.join();
		if (!failure.empty() || !wrong.empty()) {
			throw std::runtime_error(failure + wrong);
		}
	}
	Expect(control, "SELECT current_setting('threads')", "2");
	Expect(control, "SELECT sum(range) FROM range(1000000)", "499999500000");
	Ask(control, "FROM quackapi_stop()");
	duckdb_disconnect(&control);
	duckdb_close(&db);
}
int main(int argc, char **argv) {
	if (argc != 2) {
		return 2;
	}
	std::string path;
	for (char ch : std::string(argv[1])) {
		path += ch;
		if (ch == '\'') {
			path += ch;
		}
	}
	const int starts = 60;
	try {
		for (int start = 0; start < starts; start++) {
			ServeOnce("LOAD '" + path + "'", 9500 + start % 20, start % 6 == 5);
		}
	} catch (const std::exception &error) {
		std::cerr << error.what() << std::endl;
		return 1;
	}
	std::cout << "PASS: quackapi_serve(threads := 2) started " << starts << " times" << std::endl;
	return 0;
}
