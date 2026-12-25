# HTTPS

quackapi speaks plain HTTP. To serve HTTPS, run a proxy on the same machine. It holds the certificate and passes
requests on to quackapi, which stays on `127.0.0.1` where nothing outside can reach it.

```
browser  ──https──►  proxy (:443)  ──http──►  quackapi (127.0.0.1:8000)
```

Tell quackapi which proxy to believe about where a request came from:

```sql
FROM quackapi_serve(8000, block := true, trusted_proxies := '127.0.0.1');
```

Without `trusted_proxies`, every request seems to come from the proxy: `RATE LIMIT ... BY ip` gives all your
visitors one shared limit, and the access log shows `127.0.0.1` for everyone.

## Caddy

[Caddy](https://caddyserver.com/docs/install) is the shortest way. It gets a certificate for your domain, renews it, and
sends `http://` visitors to `https://`. The domain must already point at this machine, with ports 80 and 443 open. Put
this in a file named `Caddyfile` and start it with `caddy run`:

```caddyfile
api.example.com {
	reverse_proxy 127.0.0.1:8000 {
		transport http {
			keepalive 5s
		}
	}
}
```

`keepalive 5s` makes Caddy drop an idle connection before quackapi does (`keep_alive_timeout_sec`, 10 by default), so
it never sends a request down a connection that is closing.

## nginx

Use this if you already run nginx or have your own certificate files:

```nginx
map $http_upgrade $connection_upgrade {
    default upgrade;
    ''      '';
}

upstream quackapi {
    server 127.0.0.1:8000;
    keepalive 32;
    keepalive_timeout 5s;
}

server {
    listen 443 ssl http2;
    server_name api.example.com;

    ssl_certificate     /etc/ssl/api.example.com/fullchain.pem;
    ssl_certificate_key /etc/ssl/api.example.com/privkey.pem;
    ssl_protocols       TLSv1.2 TLSv1.3;

    client_max_body_size 8m;

    location / {
        proxy_pass http://quackapi;
        proxy_http_version 1.1;
        proxy_set_header Host $http_host;
        proxy_set_header Upgrade $http_upgrade;
        proxy_set_header Connection $connection_upgrade;
        proxy_set_header X-Forwarded-For $proxy_add_x_forwarded_for;
        proxy_set_header X-Forwarded-Proto $scheme;
        proxy_set_header X-Forwarded-Host $http_host;
    }
}
```

- `client_max_body_size` is nginx's own limit, 1 MB unless you set it. Keep it equal to `max_request_bytes`.
- `Host`, `Upgrade` and `Connection` are needed for [WebSockets](stream.md#websocket).
- `X-Forwarded-Proto` is what `https_redirect` reads, and a [mount](from-fastapi.md) passes it on with
  `X-Forwarded-Host`. Without these two lines nginx lets through whatever the visitor put in them.
- nginx closes a stream that sends nothing for 60 seconds. If yours can be quiet for longer, raise
  `proxy_read_timeout`.

Both configurations are run in CI by `test/python/test_https_proxy.py`: ordinary requests, event streams, WebSockets
and client addresses, over HTTPS.

## What `trusted_proxies` accepts

A comma-separated list of IP addresses, for example `'127.0.0.1, 10.0.0.5'`. Ranges and host names are an error.

A proxy writes the visitor's address in the `X-Forwarded-For` header, and so can anyone else. quackapi reads the header
only when the connection itself comes from an address in the list. It then takes the last address in the header that is
not in the list, because that is the one your proxy wrote. A visitor who sends the header changes nothing.

If the proxy runs on another machine or in another container, list the address it connects from. The part between it and
quackapi is then unencrypted, so keep it on a private network.

## Why HTTPS is not built in

It was looked at in December 2026. DuckDB bundles a cryptography library, but without the parts that do TLS, so
quackapi would have to carry its own. That is about 0.6 MB for Mbed TLS or 5 MB for OpenSSL, plus a new quackapi release,
installed by everyone, each time that library has a security fix. A proxy is updated by your system, renews
certificates, and adds HTTP/2.
