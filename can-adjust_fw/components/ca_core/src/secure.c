#include "ca/secure.h"

#include "mbedtls/ecdh.h"
#include "mbedtls/ecp.h"
#include "mbedtls/gcm.h"
#include "mbedtls/md.h"
#include "mbedtls/pk.h"
#include "mbedtls/sha256.h"

static int rng(void *ctx, unsigned char *buf, size_t n) {
    (void)ctx;
    ca_random(buf, n);
    return 0;
}

int sec_sha256(const uint8_t *d, size_t n, uint8_t out[32]) { return mbedtls_sha256(d, n, out, 0) ? CA_ERR : CA_OK; }

int sec_hmac_sha256(const uint8_t *key, size_t klen, const uint8_t *msg, size_t mlen, uint8_t out[32]) {
    const mbedtls_md_info_t *md = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    return mbedtls_md_hmac(md, key, klen, msg, mlen, out) ? CA_ERR : CA_OK;
}

int sec_hkdf_sha256(const uint8_t *salt, size_t slen, const uint8_t *ikm, size_t ilen, const uint8_t *info, size_t nlen,
                    uint8_t *out, size_t olen) {
    uint8_t prk[32], t[32], buf[32 + 128 + 1];
    static const uint8_t zero[32] = {0};
    if (olen > 255 * 32 || nlen > 128) return CA_ERR_INVALID;
    if (sec_hmac_sha256(slen ? salt : zero, slen ? slen : 32, ikm, ilen, prk)) return CA_ERR;
    size_t done = 0, tlen = 0;
    for (uint8_t i = 1; done < olen; i++) {
        memcpy(buf, t, tlen);
        memcpy(buf + tlen, info, nlen);
        buf[tlen + nlen] = i;
        if (sec_hmac_sha256(prk, 32, buf, tlen + nlen + 1, t)) return CA_ERR;
        tlen = 32;
        size_t k = CA_MIN((size_t)32, olen - done);
        memcpy(out + done, t, k);
        done += k;
    }
    return CA_OK;
}

int sec_x25519_shared(const uint8_t priv[32], const uint8_t peer[32], uint8_t out[32]);

int sec_x25519_keypair(uint8_t priv[32], uint8_t pub[32]) {
    /* RFC 7748: random clamped scalar, public = X25519(priv, 9) */
    static const uint8_t base[32] = {9};
    ca_random(priv, 32);
    priv[0] &= 248;
    priv[31] &= 127;
    priv[31] |= 64;
    return sec_x25519_shared(priv, base, pub);
}

int sec_x25519_shared(const uint8_t priv[32], const uint8_t peer[32], uint8_t out[32]) {
    mbedtls_ecp_group g;
    mbedtls_mpi d, z;
    mbedtls_ecp_point q;
    mbedtls_ecp_group_init(&g);
    mbedtls_mpi_init(&d);
    mbedtls_mpi_init(&z);
    mbedtls_ecp_point_init(&q);
    uint8_t k[32];
    memcpy(k, priv, 32);
    k[0] &= 248; /* RFC 7748 clamping (mbedTLS requires a canonical scalar) */
    k[31] &= 127;
    k[31] |= 64;
    int r = mbedtls_ecp_group_load(&g, MBEDTLS_ECP_DP_CURVE25519);
    if (!r) r = mbedtls_mpi_read_binary_le(&d, k, 32);
    memset(k, 0, sizeof k);
    if (!r) r = mbedtls_ecp_point_read_binary(&g, &q, peer, 32);
    if (!r) r = mbedtls_ecdh_compute_shared(&g, &z, &q, &d, rng, NULL);
    if (!r) r = mbedtls_mpi_write_binary_le(&z, out, 32);
    mbedtls_ecp_point_free(&q);
    mbedtls_mpi_free(&z);
    mbedtls_mpi_free(&d);
    mbedtls_ecp_group_free(&g);
    return r ? CA_ERR_AUTH : CA_OK;
}

int sec_ecdsa_p256_verify(const char *pem, const uint8_t hash[32], const uint8_t *sig, size_t sig_len) {
    mbedtls_pk_context pk;
    mbedtls_pk_init(&pk);
    int r = mbedtls_pk_parse_public_key(&pk, (const unsigned char *)pem, strlen(pem) + 1);
    if (!r && !mbedtls_pk_can_do(&pk, MBEDTLS_PK_ECDSA)) r = -1;
    if (!r) r = mbedtls_pk_verify(&pk, MBEDTLS_MD_SHA256, hash, 32, sig, sig_len);
    mbedtls_pk_free(&pk);
    return r ? CA_ERR_AUTH : CA_OK;
}

static int derive_ltk(const uint8_t z[32], const uint8_t cid[16], const uint8_t cpub[32], const uint8_t dpub[32],
                      uint8_t ltk[32], uint8_t confirm[16]) {
    static const char salt[] = "canadjust-pair-v1";
    uint8_t info[80], mac[32];
    memcpy(info, cid, 16);
    memcpy(info + 16, cpub, 32);
    memcpy(info + 48, dpub, 32);
    if (sec_hkdf_sha256((const uint8_t *)salt, sizeof salt - 1, z, 32, info, sizeof info, ltk, 32)) return CA_ERR;
    if (sec_hmac_sha256(ltk, 32, (const uint8_t *)"confirm", 7, mac)) return CA_ERR;
    memcpy(confirm, mac, 16);
    return CA_OK;
}

int sec_pair_device(const uint8_t cid[16], const uint8_t cpub[32], uint8_t dpub[32], uint8_t confirm[16],
                    uint8_t ltk[32]) {
    uint8_t dpriv[32], z[32];
    int r = sec_x25519_keypair(dpriv, dpub);
    if (!r) r = sec_x25519_shared(dpriv, cpub, z);
    if (!r) r = derive_ltk(z, cid, cpub, dpub, ltk, confirm);
    memset(dpriv, 0, sizeof dpriv);
    memset(z, 0, sizeof z);
    return r;
}

int sec_pair_client(const uint8_t cid[16], const uint8_t cpriv[32], const uint8_t cpub[32], const uint8_t dpub[32],
                    const uint8_t confirm[16], uint8_t ltk[32]) {
    uint8_t z[32], c[16];
    int r = sec_x25519_shared(cpriv, dpub, z);
    if (!r) r = derive_ltk(z, cid, cpub, dpub, ltk, c);
    if (!r && memcmp(c, confirm, 16)) r = CA_ERR_AUTH;
    memset(z, 0, sizeof z);
    return r;
}

static int mac3(const uint8_t ltk[32], const char *label, const uint8_t cn[16], const uint8_t dn[16], uint8_t out[32]) {
    uint8_t m[6 + 32];
    memcpy(m, label, 6);
    memcpy(m + 6, cn, 16);
    memcpy(m + 22, dn, 16);
    return sec_hmac_sha256(ltk, 32, m, sizeof m, out);
}

static int session_keys(sec_session_t *s, const uint8_t ltk[32], bool device) {
    static const char info[] = "canadjust-session-v1";
    uint8_t salt[32], okm[32];
    memcpy(salt, s->cn, 16);
    memcpy(salt + 16, s->dn, 16);
    if (sec_hkdf_sha256(salt, 32, ltk, 32, (const uint8_t *)info, sizeof info - 1, okm, 32)) return CA_ERR;
    memcpy(device ? s->k_rx : s->k_tx, okm, 16);      /* c2d */
    memcpy(device ? s->k_tx : s->k_rx, okm + 16, 16); /* d2c */
    s->rx_ctr = s->tx_ctr = 0;
    s->device_side = device;
    s->state = SEC_OK;
    return CA_OK;
}

void sec_auth_challenge(sec_session_t *s, int client, const uint8_t cn[16], uint8_t dn[16]) {
    memset(s, 0, sizeof *s);
    s->client = client;
    memcpy(s->cn, cn, 16);
    ca_random(s->dn, 16);
    memcpy(dn, s->dn, 16);
    s->state = SEC_CHALLENGED;
}

static bool ct_eq(const uint8_t *a, const uint8_t *b, size_t n) {
    uint8_t d = 0;
    for (size_t i = 0; i < n; i++) d |= a[i] ^ b[i];
    return d == 0;
}

int sec_auth_verify(sec_session_t *s, const uint8_t ltk[32], const uint8_t *proof, size_t plen, uint8_t ok[32]) {
    uint8_t want[32];
    if (s->state != SEC_CHALLENGED || plen != 32) return CA_ERR_AUTH;
    if (mac3(ltk, "auth-c", s->cn, s->dn, want) || !ct_eq(want, proof, 32)) {
        s->state = SEC_NONE;
        return CA_ERR_AUTH;
    }
    if (mac3(ltk, "auth-d", s->cn, s->dn, ok)) return CA_ERR;
    return session_keys(s, ltk, true);
}

int sec_auth_client(sec_session_t *s, const uint8_t ltk[32], const uint8_t cn[16], const uint8_t dn[16], uint8_t proof[32]) {
    memset(s, 0, sizeof *s);
    memcpy(s->cn, cn, 16);
    memcpy(s->dn, dn, 16);
    s->state = SEC_CHALLENGED;
    return mac3(ltk, "auth-c", cn, dn, proof);
}

int sec_auth_client_check(sec_session_t *s, const uint8_t ltk[32], const uint8_t *ok, size_t len) {
    uint8_t want[32];
    if (len != 32 || mac3(ltk, "auth-d", s->cn, s->dn, want) || !ct_eq(want, ok, 32)) return CA_ERR_AUTH;
    return session_keys(s, ltk, false);
}

static void nonce(uint8_t n[12], bool c2d, uint64_t ctr) {
    n[0] = n[1] = n[2] = 0;
    n[3] = c2d ? 1 : 2;
    ca_wr_u64le(n + 4, ctr);
}

int sec_seal(sec_session_t *s, const uint8_t *pt, size_t len, uint8_t *out, size_t cap) {
    if (s->state != SEC_OK || cap < len + SEC_OVERHEAD) return CA_ERR_STATE;
    uint64_t ctr = ++s->tx_ctr;
    out[0] = SEC_REC_SEALED;
    ca_wr_u64le(out + 1, ctr);
    uint8_t iv[12];
    nonce(iv, !s->device_side, ctr);
    mbedtls_gcm_context g;
    mbedtls_gcm_init(&g);
    int r = mbedtls_gcm_setkey(&g, MBEDTLS_CIPHER_ID_AES, s->k_tx, 128);
    if (!r) r = mbedtls_gcm_crypt_and_tag(&g, MBEDTLS_GCM_ENCRYPT, len, iv, 12, out, 9, pt, out + 9, 16, out + 9 + len);
    mbedtls_gcm_free(&g);
    return r ? CA_ERR : (int)(len + SEC_OVERHEAD);
}

int sec_open(sec_session_t *s, uint8_t *rec, size_t len, uint8_t **pt) {
    if (s->state != SEC_OK || len < SEC_OVERHEAD || rec[0] != SEC_REC_SEALED) return CA_ERR_AUTH;
    uint64_t ctr = ca_rd_u64le(rec + 1);
    if (ctr <= s->rx_ctr) return CA_ERR_AUTH; /* replay */
    size_t n = len - SEC_OVERHEAD;
    uint8_t iv[12];
    nonce(iv, s->device_side, ctr);
    mbedtls_gcm_context g;
    mbedtls_gcm_init(&g);
    int r = mbedtls_gcm_setkey(&g, MBEDTLS_CIPHER_ID_AES, s->k_rx, 128);
    if (!r) r = mbedtls_gcm_auth_decrypt(&g, n, iv, 12, rec, 9, rec + 9 + n, 16, rec + 9, rec + 9);
    mbedtls_gcm_free(&g);
    if (r) return CA_ERR_AUTH;
    s->rx_ctr = ctr;
    *pt = rec + 9;
    return (int)n;
}
