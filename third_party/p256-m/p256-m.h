/*
 * Interface of curve P-256 (ECDSA verification only; see VENDORED.md)
 *
 * Copyright The Mbed TLS Contributors
 * Author: Manuel Pégourié-Gonnard.
 * SPDX-License-Identifier: Apache-2.0 OR GPL-2.0-or-later
 */
#ifndef P256_M_H
#define P256_M_H

#include <stdint.h>
#include <stddef.h>

/* Status codes */
#define P256_SUCCESS            0
#define P256_INVALID_PUBKEY     -2
#define P256_INVALID_SIGNATURE  -4

#ifdef __cplusplus
extern "C" {
#endif

/*
 * ECDSA verify
 *
 * [in] sig: the signature to be verified, as two big-endian integers
 * [in] pub: the associated public key, as two big-endian integers
 * [in] hash: the hash of the message that was signed
 * [in] hlen: the size of hash in bytes
 *
 * return:  P256_SUCCESS on success - the signature was verified as valid
 *          P256_INVALID_PUBKEY if pub is invalid
 *          P256_INVALID_SIGNATURE if the signature was found to be invalid
 */
int quackapi_p256_ecdsa_verify(const uint8_t sig[64], const uint8_t pub[64],
                      const uint8_t *hash, size_t hlen);

/*
 * Public key validation
 *
 * Note: you never need to call this function, as all other functions always
 * validate their input; however it's availabe if you want to validate the key
 * without performing an operation.
 *
 * [in] pub: the public key, as two big-endian integers
 *
 * return:  P256_SUCCESS if the key is valid
 *          P256_INVALID_PUBKEY if pub is invalid
 */
int quackapi_p256_validate_pubkey(const uint8_t pub[64]);

#ifdef __cplusplus
}
#endif

#endif /* P256_M_H */
