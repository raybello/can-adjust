/*
 * Pairing, authentication and record sealing (mbedTLS; identical on device and host).
 *
 * Pairing (only while the pairing window is open, any transport, normally BLE):
 *   client -> PairStart{client_id[16], client_pub[32] (X25519)}
 *   device -> PairRsp{device_pub[32], device_id, confirm[16]}
 *   z   = X25519(device_priv, client_pub)
 *   ltk = HKDF-SHA256(salt="canadjust-pair-v1", ikm=z, info=client_id|client_pub|device_pub, 32)
 *   confirm = HMAC-SHA256(ltk, "confirm")[0..16)
 * Authentication (every connection):
 *   client -> AuthBegin{client_id, cn[16]}; device -> AuthChallenge{dn[16]}
 *   client -> AuthProof{HMAC(ltk, "auth-c"|cn|dn)}; device -> AuthOk{HMAC(ltk, "auth-d"|cn|dn)}
 *   okm = HKDF-SHA256(salt=cn|dn, ikm=ltk, info="canadjust-session-v1", 32)
 *   k_c2d = okm[0..16), k_d2c = okm[16..32)
 * Sealed record: 0x02 | ctr u64 LE | AES-128-GCM(k, nonce = dir u32 BE | ctr u64 LE, aad = first 9 bytes) | tag16
 *   dir = 1 client->device, 2 device->client; counters strictly increase (replay protection).
 */
#pragma once
#include "ca/common.h"

#define SEC_REC_PLAIN 0x01
#define SEC_REC_SEALED 0x02
#define SEC_OVERHEAD (1 + 8 + 16)
#define SEC_MAX_CLIENTS 8

typedef struct {
    bool used;
    uint8_t client_id[16];
    char name[33];
    uint8_t ltk[32];
} sec_client_t;

typedef enum { SEC_NONE = 0, SEC_CHALLENGED, SEC_OK } sec_state_t;

typedef struct {
    sec_state_t state;
    int client;
    uint8_t cn[16], dn[16];
    uint8_t k_rx[16], k_tx[16];
    uint64_t rx_ctr, tx_ctr;
    bool device_side;
} sec_session_t;

/* primitives */
int sec_hmac_sha256(const uint8_t *key, size_t klen, const uint8_t *msg, size_t mlen, uint8_t out[32]);
int sec_hkdf_sha256(const uint8_t *salt, size_t slen, const uint8_t *ikm, size_t ilen, const uint8_t *info, size_t nlen,
                    uint8_t *out, size_t olen);
int sec_sha256(const uint8_t *d, size_t n, uint8_t out[32]);
int sec_x25519_keypair(uint8_t priv[32], uint8_t pub[32]);
int sec_x25519_shared(const uint8_t priv[32], const uint8_t peer_pub[32], uint8_t out[32]);
/* ECDSA P-256 over a SHA-256 digest; signature DER; public key PEM. */
int sec_ecdsa_p256_verify(const char *pubkey_pem, const uint8_t hash[32], const uint8_t *sig, size_t sig_len);

/* protocol steps (device side) */
int sec_pair_device(const uint8_t client_id[16], const uint8_t client_pub[32], uint8_t device_pub[32],
                    uint8_t confirm[16], uint8_t ltk_out[32]);
void sec_auth_challenge(sec_session_t *s, int client, const uint8_t cn[16], uint8_t dn_out[16]);
int sec_auth_verify(sec_session_t *s, const uint8_t ltk[32], const uint8_t *proof, size_t plen, uint8_t ok_mac[32]);

/* protocol steps (client side: used by tests and the host CLI) */
int sec_pair_client(const uint8_t client_id[16], const uint8_t client_priv[32], const uint8_t client_pub[32],
                    const uint8_t device_pub[32], const uint8_t confirm[16], uint8_t ltk_out[32]);
int sec_auth_client(sec_session_t *s, const uint8_t ltk[32], const uint8_t cn[16], const uint8_t dn[16], uint8_t proof[32]);
int sec_auth_client_check(sec_session_t *s, const uint8_t ltk[32], const uint8_t *ok_mac, size_t len);

/* records: out must hold len + SEC_OVERHEAD */
int sec_seal(sec_session_t *s, const uint8_t *pt, size_t len, uint8_t *out, size_t cap);
/* in place: returns plaintext length; *pt points into rec */
int sec_open(sec_session_t *s, uint8_t *rec, size_t len, uint8_t **pt);
