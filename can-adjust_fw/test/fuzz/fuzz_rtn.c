/* libFuzzer: RTN1 validator must never crash or read out of bounds. */
#include "ca/rtn.h"
int LLVMFuzzerTestOneInput(const uint8_t *d, size_t n) {
    static uint8_t buf[RTN_MAX_IMAGE];
    if (n < RTN_HDR_SIZE || n > sizeof buf) return 0;
    memcpy(buf, d, n);
    rtn_seal(buf, (uint32_t)n); /* get past the CRC to reach the structural checks */
    rtn_info_t info;
    (void)rtn_validate(buf, (uint32_t)n, &info);
    return 0;
}
