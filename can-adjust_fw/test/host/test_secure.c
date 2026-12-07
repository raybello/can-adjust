/* Crypto primitives against RFC vectors + pairing/auth/sealing round trips. */
#include "ca/secure.h"
#include <stdio.h>
#include <string.h>
#include "support.h"

void setUp(void) {}
void tearDown(void) {}

static void hex(const char *s, uint8_t *out) {
    for (size_t i = 0; s[2 * i]; i++) {
        unsigned v;
        sscanf(s + 2 * i, "%2x", &v);
        out[i] = (uint8_t)v;
    }
}

static void test_x25519_rfc7748(void) {
    uint8_t a[32], bpub[32], z[32], want[32];
    hex("77076d0a7318a57d3c16c17251b26645df4c2f87ebc0992ab177fba51db92c2a", a);
    hex("de9edb7d7b7dc1b4d35b61c2ece435373f8343c85b78674dadfc7e146f882b4f", bpub);
    hex("4a5d9d5ba4ce2de1728e3bf480350f25e07e21c947d19e3376f09b3c1e161742", want);
    TEST_ASSERT_EQUAL(CA_OK, sec_x25519_shared(a, bpub, z));
    TEST_ASSERT_EQUAL_HEX8_ARRAY(want, z, 32);
}

static void test_hkdf_rfc5869(void) {
    uint8_t ikm[22], salt[13], info[10], okm[42], want[42];
    memset(ikm, 0x0b, 22);
    hex("000102030405060708090a0b0c", salt);
    hex("f0f1f2f3f4f5f6f7f8f9", info);
    hex("3cb25f25faacd57a90434f64d0362f2a2d2d0a90cf1a5a4c5db02d56ecc4c5bf34007208d5b887185865", want);
    TEST_ASSERT_EQUAL(CA_OK, sec_hkdf_sha256(salt, 13, ikm, 22, info, 10, okm, 42));
    TEST_ASSERT_EQUAL_HEX8_ARRAY(want, okm, 42);
}

static void test_hmac_rfc4231(void) {
    uint8_t key[20], out[32], want[32];
    memset(key, 0x0b, 20);
    hex("b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7", want);
    TEST_ASSERT_EQUAL(CA_OK, sec_hmac_sha256(key, 20, (const uint8_t *)"Hi There", 8, out));
    TEST_ASSERT_EQUAL_HEX8_ARRAY(want, out, 32);
}

static void test_pair_auth_seal(void) {
    uint8_t cid[16], cpriv[32], cpub[32], dpub[32], confirm[16], ltk_d[32], ltk_c[32];
    ca_random(cid, 16);
    TEST_ASSERT_EQUAL(CA_OK, sec_x25519_keypair(cpriv, cpub));
    TEST_ASSERT_EQUAL(CA_OK, sec_pair_device(cid, cpub, dpub, confirm, ltk_d));
    TEST_ASSERT_EQUAL(CA_OK, sec_pair_client(cid, cpriv, cpub, dpub, confirm, ltk_c));
    TEST_ASSERT_EQUAL_HEX8_ARRAY(ltk_d, ltk_c, 32);
    confirm[0] ^= 1;
    TEST_ASSERT_EQUAL(CA_ERR_AUTH, sec_pair_client(cid, cpriv, cpub, dpub, confirm, ltk_c));

    sec_session_t dev, cli;
    uint8_t cn[16], dn[16], proof[32], ok[32];
    ca_random(cn, 16);
    sec_auth_challenge(&dev, 0, cn, dn);
    TEST_ASSERT_EQUAL(CA_OK, sec_auth_client(&cli, ltk_d, cn, dn, proof));
    TEST_ASSERT_EQUAL(CA_OK, sec_auth_verify(&dev, ltk_d, proof, 32, ok));
    TEST_ASSERT_EQUAL(CA_OK, sec_auth_client_check(&cli, ltk_d, ok, 32));

    uint8_t rec[200], *pt;
    const char *msg = "set wifi: ssid=home psk=secret";
    int n = sec_seal(&cli, (const uint8_t *)msg, strlen(msg), rec, sizeof rec);
    TEST_ASSERT_EQUAL((int)strlen(msg) + SEC_OVERHEAD, n);
    TEST_ASSERT_NULL(memmem(rec, (size_t)n, "secret", 6)); /* ciphertext */
    uint8_t copy[200];
    memcpy(copy, rec, (size_t)n);
    int m = sec_open(&dev, rec, (size_t)n, &pt);
    TEST_ASSERT_EQUAL((int)strlen(msg), m);
    TEST_ASSERT_EQUAL_MEMORY(msg, pt, strlen(msg));
    TEST_ASSERT_EQUAL(CA_ERR_AUTH, sec_open(&dev, copy, (size_t)n, &pt)); /* replay */
    /* device -> client direction */
    n = sec_seal(&dev, (const uint8_t *)"pong", 4, rec, sizeof rec);
    TEST_ASSERT_EQUAL(4, sec_open(&cli, rec, (size_t)n, &pt));
    /* tamper */
    n = sec_seal(&dev, (const uint8_t *)"pong", 4, rec, sizeof rec);
    rec[10] ^= 1;
    TEST_ASSERT_EQUAL(CA_ERR_AUTH, sec_open(&cli, rec, (size_t)n, &pt));
}

static void test_wrong_proof(void) {
    sec_session_t dev;
    uint8_t ltk[32] = {1}, cn[16] = {2}, dn[16], bad[32] = {0}, ok[32];
    sec_auth_challenge(&dev, 0, cn, dn);
    TEST_ASSERT_EQUAL(CA_ERR_AUTH, sec_auth_verify(&dev, ltk, bad, 32, ok));
    TEST_ASSERT_EQUAL(SEC_NONE, dev.state);
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_x25519_rfc7748);
    RUN_TEST(test_hkdf_rfc5869);
    RUN_TEST(test_hmac_rfc4231);
    RUN_TEST(test_pair_auth_seal);
    RUN_TEST(test_wrong_proof);
    return UNITY_END();
}
