/* libFuzzer: protobuf HostMsg / DeviceMsg decoder + round-trip encoder. */
#include <stdint.h>
#include <string.h>

#include "canadjust.pb.h"
#include "pb_decode.h"
#include "pb_encode.h"

int LLVMFuzzerTestOneInput(const uint8_t *d, size_t n) {
    static canadjust_v1_HostMsg host_msg;
    static canadjust_v1_DeviceMsg dev_msg;
    static uint8_t enc_buf[8192];

    memset(&host_msg, 0, sizeof host_msg);
    pb_istream_t is = pb_istream_from_buffer(d, n);
    if (pb_decode(&is, canadjust_v1_HostMsg_fields, &host_msg)) {
        pb_ostream_t os = pb_ostream_from_buffer(enc_buf, sizeof enc_buf);
        (void)pb_encode(&os, canadjust_v1_HostMsg_fields, &host_msg);
    }

    memset(&dev_msg, 0, sizeof dev_msg);
    pb_istream_t is2 = pb_istream_from_buffer(d, n);
    if (pb_decode(&is2, canadjust_v1_DeviceMsg_fields, &dev_msg)) {
        pb_ostream_t os = pb_ostream_from_buffer(enc_buf, sizeof enc_buf);
        (void)pb_encode(&os, canadjust_v1_DeviceMsg_fields, &dev_msg);
    }
    return 0;
}
