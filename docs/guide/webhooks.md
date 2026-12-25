# Webhooks: receiving and sending

A webhook is a `POST` from one service to another when something happens. quackapi checks the signature on the ones
you receive, and signs and retries the ones you send.

## Receiving

```sql
CREATE AUTH stripe AS HMAC (STYLE stripe, SECRET getenv('STRIPE_SECRET'));   -- 'whsec_…' from your dashboard
CREATE TABLE payments (event VARCHAR PRIMARY KEY, kind VARCHAR);

CREATE ROUTE stripe_hook POST '/hooks/stripe' REQUIRE stripe
AS INSERT OR IGNORE INTO payments VALUES ($id, $type) RETURNING event;
```

A request without a valid signature gets a 401 and never reaches the handler.

| `STYLE` | Used by | Signs the time |
|---|---|---|
| `standard` | Senders that follow [Standard Webhooks](https://www.standardwebhooks.com/), and quackapi itself | yes |
| `stripe` | Stripe | yes |
| `github` | GitHub, and others that send `sha256=…`. `HEADER '…'` names another header than `X-Hub-Signature-256` | **no** |
| `slack` | Slack | yes |

| Option | Meaning |
|---|---|
| `SECRET` | What the sender shows you. For `standard`, `whsec_` and base64. `getenv('NAME')` reads an [environment variable](auth.md#keep-the-secret-out-of-your-sql); a quoted string works too |
| `PREVIOUS_SECRET` | Also accepted, so that you can change a secret without losing messages |
| `TOLERANCE` | How far the signed time may be from this server's clock. Default `'5m'`, from 1 second to 1 hour |

The handler can use `$claims_sub` (the scheme's name), and `$claims_webhook_id` and `$claims_webhook_timestamp` where
the style has them. The signature covers the body, not the path or the query. So a field of the body wins over a query
value of the same name, unlike on other routes. A field that the body leaves out can still come from the query: don't
let one decide anything important. Multipart bodies are refused.

### The same message twice

Every sender repeats a message when your answer does not arrive, and an attacker who copied a message can repeat it
within `TOLERANCE`. Handle each message once. Either store the sender's event id under a key, as above, or let
[`IDEMPOTENT`](idempotency.md) do it:

```sql
CREATE ROUTE partner_hook POST '/hooks/partner' REQUIRE partner
  IDEMPOTENT (header = 'webhook-id', required = true, keep = '168h') AS …
```

**GitHub signs no time**, so a copied message stays valid for as long as the secret does. Its delivery id is not
signed either, and someone who repeats the message can change it. Use the signature as the key:
`IDEMPOTENT (header = 'X-Hub-Signature-256', required = true, keep = '720h')`. For the signature header of the route's
scheme, `IDEMPOTENT` compares what was signed and not how the header is written, so a repeat with other upper and lower
case is still a repeat. If you store the signature yourself, store `lower(…)` of it.

If the work is slow, add [`ASYNC`](background-jobs.md): senders give up after a few seconds.

## Sending

```sql
CREATE WEBHOOK order_events
  URL 'https://partner.example.com/hooks'
  SECRET getenv('ORDER_EVENTS_SECRET');   -- 'whsec_' and the output of: openssl rand -base64 32

SELECT quackapi_send_webhook('order_events', '{"type": "order.created", "id": 7}');
-- the id of the job
```

The message is stored, and a running server sends it. Give the receiver the secret: any
[Standard Webhooks](https://www.standardwebhooks.com/) library can check the signature.

| Header | |
|---|---|
| `webhook-id` | `msg_…`, the same on every attempt. The receiver uses it to recognise a repeat |
| `webhook-timestamp` | When this attempt was signed |
| `webhook-signature` | `v1,` and the signature of id, timestamp and body |

https needs the `httpfs` or `curl_httpfs` extension. The receiver's certificate is always checked.

### Delivery is at least once

A receiver **can get the same message twice**: when its answer is lost, or when this process dies after sending and
before noting it. Messages can also arrive out of order. Tell receivers to check `webhook-id`.

| The receiver | What happens |
|---|---|
| Answers 2xx | Delivered |
| Answers anything else, or nothing within `timeout` | Tried again after 4 s, 16 s, 64 s, 4 min, 17 min, and then about every hour. After 10 attempts, a little over 4 hours, the message is `dead` |
| Redirects | Not followed. Counts as a failure |
| Answers 410 | Not tried again |

Messages are jobs in the queue `webhooks`, so they survive a crash or a restart of a database file. To see and repeat
the ones that failed:

```sql
SELECT id, attempts, last_error, payload FROM quackapi_jobs WHERE queue = 'webhooks' AND status = 'dead';

UPDATE quackapi_jobs SET status = 'pending', attempts = 0, visible_at = make_timestamp(epoch_us(now()))
WHERE queue = 'webhooks' AND status = 'dead';
```

Finished and dead messages are deleted after 7 days, or after the `keep` of their [queue](queue.md).

Every attempt is a row of the table `quackapi_webhook_attempts`, for as long as its message is kept:

```sql
SELECT sent_at, attempt, status, duration_ms, error, answer FROM quackapi_webhook_attempts WHERE job_id = 7;
```

`status` is `NULL` when there was no answer, and `answer` has its first 500 bytes. `sent_at` is UTC.

### In the same transaction as your data

`quackapi_send_webhook` stores the message at once, even if the statement around it fails later. To send a message
only if your own change is committed, insert it into the queue yourself:

```sql
BEGIN;
INSERT INTO orders VALUES (7, 'tea');
INSERT INTO quackapi_jobs (id, queue, payload, max_attempts, visible_at, created_at, updated_at)
SELECT nextval('quackapi_job_seq'), 'webhooks',
       '{"webhook": "order_events", "payload": {"type": "order.created", "id": 7}}', 10, t, t, t
FROM (SELECT make_timestamp(epoch_us(now())) AS t);
COMMIT;
```

For a webhook without `URL`, the address goes into the same object: `{"webhook": "customer_events", "url":
"https://…", "endpoint": "ep_7", "payload": …}`. `endpoint` is the ID explained below; leave it out if you use none.

The times in this table are UTC. `now()::TIMESTAMP` would be in the session's time zone, and the message late or early.

### Addresses that your customers choose

Leave out `URL`, and pass an address and an ID of your own for each message. The secret is made from the webhook's
secret, the address and the ID:

```sql
CREATE WEBHOOK customer_events SECRET getenv('CUSTOMER_EVENTS_SECRET');

-- 'ep_7' is the ID of this customer's endpoint in your own table. Show the secret to the customer.
SELECT quackapi_webhook_secret('customer_events', 'https://customer.example.com/in', 'ep_7');
SELECT quackapi_send_webhook('customer_events', '{"type": "ping"}', 'https://customer.example.com/in', 'ep_7');
```

**Always pass the ID when customers enter addresses themselves**, and never let a customer choose it. Without it the
secret depends on the address alone: a customer who enters another customer's address is shown the same secret, and can
sign messages for them. A new ID gives one endpoint a new secret.

### Internal addresses are refused

A customer could enter an address inside your network to make your server call it. quackapi looks the host up before
each attempt and refuses every address that is not public: your own machine, private networks, link-local addresses
such as the cloud metadata service, and IPv6 forms of all of these. If a host has several addresses, one that is not
public is enough. Such a message is `dead` at once.

- Over `http` the connection goes to the address that was checked.
- Over `https` the HTTP extension looks the host up a second time. If the answer changed in between to an internal
  address, the certificate check fails before the message is sent, but a connection was made. Where that matters,
  block internal addresses for the server at the firewall too.

### Options

`WITH (timeout='10s', queue=webhooks, allow_http=true, allow_private_addresses=true)`

| Option | Default | Meaning |
|---|---|---|
| `timeout` | `'10s'` | How long one attempt may take, up to 5 minutes |
| `queue` | `webhooks` | Another queue has its own attempts and delays |
| `allow_http` | `false` | Allow `http://` addresses |
| `allow_private_addresses` | `false` | Allow internal addresses, for tests and for services of your own. Don't use it together with addresses that customers choose |

`FROM quackapi_webhooks()` lists webhooks without their secrets. `CREATE OR REPLACE WEBHOOK` changes one, and
`DROP WEBHOOK` removes one. Messages for a webhook that no longer exists are not sent, and become `dead` once their
attempts run out.

## After a restart

[Saved definitions](after-a-restart.md#secrets) read secrets from `getenv('NAME')` again, and need nothing more. They leave
out the ones written in the statement unless you ask for them. Until you create them
again, an `HMAC` scheme refuses every request. A webhook's messages are not sent; each try counts as an attempt, so create it
again before the server starts.
