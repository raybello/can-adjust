/*
 * Virtual CAN bus: event-driven, bit-time-aware model of a CAN (FD) segment.
 * Nodes offer frames; the bus arbitrates by identifier, delivers frames after
 * their on-wire duration, models ACK, and reports bit-rate mismatches as
 * receive errors (this is what auto-baud detection observes).
 */
#pragma once
#include "ca/common.h"

struct vbus_node;

enum { VBUS_TX_OK = 0, VBUS_TX_NO_ACK = 1, VBUS_TX_ERROR = 2 };

typedef struct {
    bool (*peek_tx)(struct vbus_node *n, ca_frame_t *out);   /* out->ts_us = time it became ready */
    void (*tx_done)(struct vbus_node *n, const ca_frame_t *f, uint64_t t_end, int result); /* VBUS_TX_* */
    void (*rx)(struct vbus_node *n, const ca_frame_t *f, uint64_t t_end);
    void (*rx_error)(struct vbus_node *n, uint64_t t);
} vbus_node_ops_t;

typedef struct vbus_node {
    const char *name;
    const vbus_node_ops_t *ops;
    void *ctx;
    /* current line configuration, maintained by the node */
    uint32_t nominal_bps, data_bps;
    bool fd_capable;   /* accepts FD frames */
    bool listen_only;  /* receives, never ACKs or transmits */
    bool online;       /* attached and powered */
    bool peers_ack;    /* stands for several ECUs: its frames are acknowledged by its own peers */
    struct vbus_node *next;
} vbus_node_t;

typedef struct {
    vbus_node_t *nodes;
    bool busy;
    uint64_t busy_until, idle_since;
    ca_frame_t in_flight;
    vbus_node_t *tx_node;
    uint32_t tx_nominal, tx_data;
    /* statistics */
    uint64_t busy_us_total;
    uint32_t frames, errors, no_acks;
    /* faults */
    bool fault_no_ack;      /* nobody acknowledges */
    uint32_t fault_error_permille; /* random frame corruption */
    uint32_t rng;
} vbus_t;

void vbus_init(vbus_t *b);
void vbus_attach(vbus_t *b, vbus_node_t *n);
void vbus_detach(vbus_t *b, vbus_node_t *n);
/* Process every bus event up to and including `now`. */
void vbus_advance(vbus_t *b, uint64_t now);
