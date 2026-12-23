p256-m verifies ECDSA signatures on curve P-256 (JWT algorithm ES256). DuckDB's bundled Mbed TLS is the same release but
is built without elliptic curves.

Source: Mbed TLS 3.6.7, `3rdparty/p256-m/p256-m/p256-m.c` and `.h`, from `mbedtls_3.6.7.orig.tar.bz2`
(SHA-256 `a7e8bcbec0e6f761b4af24f25677626b35f762f68eef79c08677a363212d11f6`). Licence: Apache-2.0 (`LICENSE`).

Changes, all deletions or renames:

- Everything that handles a private key is removed: random numbers, key generation, ECDH and signing, with the helpers only they used. quackapi only
  verifies, so the file has no secret data and needs no random number source.
- The Mbed TLS build guard and its two includes are removed.
- The two public functions are renamed `quackapi_p256_ecdsa_verify` and `quackapi_p256_validate_pubkey`, so they cannot
  clash with another copy of p256-m in the same process.
