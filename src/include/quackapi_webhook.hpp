//===----------------------------------------------------------------------===//
// quackapi_webhook.hpp
//
// Webhooks in both directions.
//   In:  CREATE AUTH <name> AS HMAC (...) checks the signature that the sender put on the request body.
//   Out: CREATE WEBHOOK <name> (...) and quackapi_send_webhook(): a message is a job of a queue, signed the way
//        Standard Webhooks (https://www.standardwebhooks.com) describes, and sent again until it is accepted.
//===----------------------------------------------------------------------===//
#pragma once

#include "duckdb/common/case_insensitive_map.hpp"
#include "duckdb/common/string.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/parser_extension.hpp"

#include "quackapi_auth.hpp"
#include "quackapi_state.hpp"

namespace duckdb {

class Connection;
class QuackapiJobLease;
struct QuackapiDelivery;

//===--------------------------------------------------------------------===//
// Incoming
//===--------------------------------------------------------------------===//

//! The options of CREATE AUTH ... AS HMAC, from '(' on. Returns an error message, or an empty string.
string QuackapiParseHmacAuth(string &rest, QuackapiAuth &auth);
//! Why the secrets of an HMAC scheme cannot be used, or "".
string QuackapiCheckHmacSecrets(const QuackapiAuth &auth);
//! "standard", "stripe", "github" or "slack".
const char *QuackapiSignatureStyleName(QuackapiSignatureStyle style);
//! Checks the signature of `body`. The claims of a valid one are sub (the scheme's name), and webhook_id and
//! webhook_timestamp where the style signs them.
QuackapiAuthResult QuackapiVerifySignature(const QuackapiAuth &auth, const case_insensitive_map_t<string> &headers,
                                           const string &body);

//===--------------------------------------------------------------------===//
// Outgoing
//===--------------------------------------------------------------------===//

//! Which jobs of a queue are messages: SQL over quackapi_jobs. A worker leaves other jobs of the queue alone.
static constexpr const char *QUACKAPI_IS_WEBHOOK_MESSAGE = "starts_with(payload, '{\"webhook\":')";

struct QuackapiWebhookOutcome {
	bool delivered = false;
	bool retry = true;
	string error;
	//! What quackapi_webhook_attempts tells about it. Status 0: there was no answer.
	string webhook;
	string url;
	int status = 0;
	double duration_ms = 0;
	string answer;
};

//! Whether an address that a stranger names may be fetched: https, and every address of its host is public. That a name
//! can point elsewhere a moment later does no harm over https, where the server must have a certificate for the name.
bool QuackapiIsPublicHttps(const string &url);

ParserExtension WebhookDdlParserExtension();
//! quackapi_send_webhook, quackapi_webhook_secret and quackapi_webhooks.
void RegisterQuackapiWebhookFunctions(ExtensionLoader &loader);
//! One attempt at sending the message of a claimed job.
QuackapiWebhookOutcome QuackapiDeliverWebhook(DatabaseInstance &db, QuackapiJobLease &lease);
//! Adds a row to quackapi_webhook_attempts.
void QuackapiLogWebhookAttempt(DatabaseInstance &db, const QuackapiDelivery &delivery,
                               const QuackapiWebhookOutcome &outcome);
//! Deletes at most `limit` attempts of messages that are gone, and tells how many.
idx_t QuackapiPurgeWebhookAttempts(Connection &con, idx_t limit);
//! Deletes the messages of these webhooks' queues that ended a week ago.
static constexpr int64_t QUACKAPI_KEEP_MESSAGES_SEC = 7 * 86400;

} // namespace duckdb
