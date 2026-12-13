/* ----------------------------------------------------------------------------
 * "THE BEER-WARE LICENSE" (Revision 42):
 * <info@gerhard-bertelsmann.de> wrote this file. As long as you retain this
 * notice you can do whatever you want with this stuff. If we meet some day,
 * and you think this stuff is worth it, you can buy me a beer in return
 * Gerhard Bertelsmann
 * ----------------------------------------------------------------------------
 */

/* CS2 protocol emulation core: CAN member ping handling, master-mode MFX
 * locomotive registration, MS2 config data requests/streams and the config
 * clone state machine.
 *
 * The core contains the CS2 protocol logic: it answers requests (config
 * data streams, CAN member pings). The gateway (gateway.c) owns the
 * transport: it forwards every received frame between CAN, UDP and TCP and
 * additionally passes it to the core for logical processing. All frame I/O
 * is delegated to the gateway through struct cs2_core_io.
 * In master mode cs2_core_init() sends the 60113 start
 * sequence and arms the periodic CAN member ping timer.
 */

#ifndef _CS2_CORE_H_
#define _CS2_CORE_H_

#include "gateway.h"

#define CS2_EMU_DEVICE_UID 0x03CC8AC3U
/* Software version used for compatibility, not specified by the protocol. */
#define CS2_EMU_SW_VERSION 0x0206

void print_usage(char *prg);

/* I/O callbacks implemented by the gateway (gateway.c) */
struct cs2_core_io {
    void *arg;
    /* send a 13-byte CAN frame to the UDP broadcast destination */
    int (*udp_send)(void *arg, unsigned char *frame, int len);
    /* send a 13-byte CAN frame to a single TCP client */
    int (*tcp_send)(void *arg, int tcp_socket, unsigned char *frame, int len);
    /* number of bytes waiting in a TCP client's send queue */
    size_t (*tcp_pending)(void *arg, int tcp_socket);
    /* send a 13-byte CAN frame to all connected TCP clients */
    int (*tcp_send_all)(void *arg, unsigned char *frame, int len);
    /* send a 13-byte CAN frame to the CAN bus (blocking, paced) */
    int (*can_send)(void *arg, unsigned char *frame);
    /* queue a 13-byte CAN frame for the CAN bus (non-blocking, paced by the gateway's main loop) */
    int (*can_enqueue)(void *arg, unsigned char *frame);
    /* number of free slots in the CAN send queue */
    int (*can_free)(void *arg);
    /* provide connected primary TCP client descriptors */
    int (*tcp_clients)(void *arg, int **clients);
};

/* where a frame was received from / where replies are routed to */
enum cs2_core_source {
    CS2_SRC_UDP,	/* frame from UDP, replies go to the UDP broadcast destination */
    CS2_SRC_TCP,	/* frame from a TCP client, replies go to that client */
    CS2_SRC_CAN		/* frame from the CAN bus */
};

enum cs2_mfx_symbol_set {
    CS2_MFX_SYMBOLS_CS3,
    CS2_MFX_SYMBOLS_CS2
};

struct cs2_core_loco;
struct cs2_core_status_value;
struct cs2_core_gbs_mapping;
struct cs2_loknamen_request;
struct cs2_config_stream;
struct cs2_mfx_state;
struct cs2_config_document;

struct cs2_core_t {
    struct cs2_config_data_t cfg;	/* config clone/stream state */
    struct cs2_core_io io;
    char *config_dir;
    struct cs2_core_loco *locos;
    size_t loco_count;
    struct cs2_core_status_value *magnet_status;
    size_t magnet_status_count;
    struct cs2_core_status_value *gbs_status;
    size_t gbs_status_count;
    struct cs2_core_status_value *fahrstrassen_status;
    size_t fahrstrassen_status_count;
    struct cs2_core_gbs_mapping *gbs_mappings;
    size_t gbs_mapping_count;
    struct cs2_config_document *loco_document;
    struct cs2_config_document *magnet_document;
    struct cs2_loknamen_request *loknamen_requests;
    struct cs2_config_stream *config_streams;
    struct cs2_mfx_state *mfx;
    uint32_t device_uid;
    uint16_t device_hash;
    uint16_t mfx_session;		/* master session.id; not sent to GFP at startup */
    unsigned char bootloader_can_bound[CAN_ENCAP_SIZE];
    unsigned char member_ping[CAN_ENCAP_SIZE];
    unsigned char master_ping_answer[CAN_ENCAP_SIZE];
    enum cs2_mfx_symbol_set mfx_symbol_set; /* -x: CS3 by default */
    uint8_t track_protocols;		/* -p: zero selects the default (all protocols) */
    int slave;				/* -s: slave mode - answer CAN member pings, don't send them */
    int ms1_workaround;			/* -m: fake cyclic MS1 slave monitoring response */
    int event_fd;			/* core event descriptor, -1 if none */
};

/* initialize the core context and local CS2 config data; call after parsing options and preparing gateway I/O.
   config_dir is normalized in place. The context must be zero-initialized by the caller. In master mode the
   60113 start sequence is sent first and the periodic CAN member ping timer is armed. Returns -1 on path or
   config-read, start-frame or timer errors. */
int cs2_core_init(struct cs2_core_t *core, const struct cs2_core_io *io, char *config_dir);
/* dispatch a ready core event descriptor */
int cs2_core_handle_event(struct cs2_core_t *core);
/* enqueue pending config stream frames when transport queue space is available */
void cs2_core_service(struct cs2_core_t *core);
/* discard requests and streams belonging to a disconnected TCP client */
void cs2_core_tcp_disconnected(struct cs2_core_t *core, int tcp_socket);
/* release core state and event resources */
void cs2_core_close(struct cs2_core_t *core);
/* Parse a comma-separated protocol list; an empty list selects the default. */
int cs2_core_parse_track_protocols(const char *text, uint8_t *protocols);
int cs2_core_send_start_frames(struct cs2_core_t *core);
int cs2_core_send_ping(struct cs2_core_t *core);
/* answer a CAN member ping in slave mode: queued for CAN, sent to UDP and all TCP clients */
int cs2_core_answer_ping(struct cs2_core_t *core);
int cs2_core_copy_config(struct cs2_core_t *core);
/* logically process a received 13-byte frame: answer requests (config data, pings).
   Forwarding the frame is the gateway's job. */
void cs2_core_handle_frame(struct cs2_core_t *core, enum cs2_core_source src, int tcp_socket, unsigned char *netframe);
/* logically process a frame received from the CAN bus (converted to the 13-byte network format) */
void cs2_core_handle_can_frame(struct cs2_core_t *core, struct can_frame *frame);
#endif /* _CS2_CORE_H_ */
