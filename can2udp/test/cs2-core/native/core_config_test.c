#define CS2_CORE_NO_MAIN
#include "cs2-core.c"
#include "write-cs2-config.h"

static int test_tcp_send(void *arg, int socket, unsigned char *data, int length) {
    (void)arg;
    return net_to_net(socket, NULL, data, length);
}

int test_config_send_stream(char *filename, char *dir, uint32_t canid, int *sockets,
			    int count, int flags, uint8_t fill) {
    uint32_t length;
    uint8_t *data = cs2_config_read_file(filename, dir, &length);
    int result;
    if (!data)
	return -1;
    result = cs2_config_send_stream_data(data, length, canid, sockets, count, flags, fill,
					 MAX_PACKETS, test_tcp_send, NULL);
    free(data);
    return result;
}

int test_config_reassemble(struct cs2_config_data_t *config_data, unsigned char *frame) {
    return cs2_config_reassemble(config_data, frame, CS2_CONFIG_ENCODING_ZLIB, test_tcp_send, NULL,
				 cs2_core_config_copy_next);
}

int test_config_reassemble_raw(struct cs2_config_data_t *config_data, unsigned char *frame) {
    return cs2_config_reassemble(config_data, frame, CS2_CONFIG_ENCODING_RAW, test_tcp_send, NULL,
				 cs2_core_config_copy_next);
}

int test_config_reassemble_encoding(struct cs2_config_data_t *config_data, unsigned char *frame,
				    int encoding) {
    return cs2_config_reassemble(config_data, frame, (enum cs2_config_encoding)encoding,
				 test_tcp_send, NULL, cs2_core_config_copy_next);
}

struct test_ack_routes {
    int failures;
    int calls;
};

static int test_ack_udp(void *arg, unsigned char *frame, int length) {
    struct test_ack_routes *routes = arg;
    (void)frame;
    (void)length;
    routes->calls |= CS2_RESPONSE_UDP_SENT;
    return routes->failures & CS2_RESPONSE_UDP_SENT ? -1 : 0;
}

static int test_ack_tcp(void *arg, int socket, unsigned char *frame, int length) {
    struct test_ack_routes *routes = arg;
    (void)socket;
    (void)frame;
    (void)length;
    routes->calls |= CS2_RESPONSE_TCP_SENT;
    return routes->failures & CS2_RESPONSE_TCP_SENT ? -1 : 0;
}

int test_config_ack_routes(int tcp_request, int failures, int *calls) {
    struct test_ack_routes routes = { failures, 0 };
    struct cs2_core_t core = { 0 };
    unsigned char frame[CAN_ENCAP_SIZE] = { 0 };
    int sent;
    core.io.arg = &routes;
    core.io.udp_send = test_ack_udp;
    core.io.tcp_send = test_ack_tcp;
    sent = cs2_response_config_ack(&core, tcp_request ? CS2_SRC_TCP : CS2_SRC_UDP, 1, frame);
    *calls = routes.calls;
    return sent;
}

struct test_start_fds {
    int can;
    int udp;
    int tcp;
};

static int test_start_can(void *arg, unsigned char *frame) {
    struct test_start_fds *fds = arg;
    return net_to_net(fds->can, NULL, frame, CAN_ENCAP_SIZE);
}

static int test_start_udp(void *arg, unsigned char *frame, int length) {
    struct test_start_fds *fds = arg;
    return net_to_net(fds->udp, NULL, frame, length);
}

static int test_start_tcp(void *arg, unsigned char *frame, int length) {
    struct test_start_fds *fds = arg;
    return net_to_net(fds->tcp, NULL, frame, length);
}

int test_core_send_start_frames(int can, int udp, int tcp, uint8_t protocols) {
    struct test_start_fds fds = { can, udp, tcp };
    struct cs2_core_t core = { 0 };
    cs2_core_init_identity(&core, CS2_EMU_DEVICE_UID);
    core.track_protocols = protocols;
    core.io.arg = &fds;
    core.io.can_enqueue = test_start_can;
    core.io.udp_send = test_start_udp;
    core.io.tcp_send_all = test_start_tcp;
    return cs2_core_send_start_frames(&core);
}

int test_core_identity_frames(uint32_t uid, int can, int udp, int tcp) {
    struct test_start_fds fds = { can, udp, tcp };
    struct cs2_core_t core = { 0 };
    unsigned char ping[CAN_ENCAP_SIZE] = { 0x00, 0x30, 0x03, 0x00, 0x00 };
    unsigned char discovery[CAN_ENCAP_SIZE] = {
	0x00, 0x03, 0x03, 0x00, 0x05, 0x87, 0x65, 0x43, 0x21, 0x20
    };

    core.io.arg = &fds;
    core.io.can_enqueue = test_start_can;
    core.io.udp_send = test_start_udp;
    core.io.tcp_send_all = test_start_tcp;
    cs2_core_init_identity(&core, uid);
    if (cs2_core_send_ping(&core) < 0)
	return -1;
    cs2_core_handle_frame(&core, CS2_SRC_CAN, -1, ping);
    mfx_initialize(&core);
    if (!core.mfx)
	return -1;
    cs2_core_handle_frame(&core, CS2_SRC_CAN, -1, discovery);
    mfx_close(&core);
    if (cs2_core_answer_ping(&core) < 0)
	return -1;
    return 0;
}

struct test_loco_core {
    struct cs2_core_t core;
    char dir[MAXLINE];
};

static int test_loco_can(void *arg, unsigned char *frame) {
    (void)arg;
    (void)frame;
    return 0;
}

static int test_loco_net(void *arg, unsigned char *frame, int length) {
    (void)arg;
    (void)frame;
    (void)length;
    return 0;
}

struct test_loco_core *test_loco_create(const char *dir, int slave) {
    struct test_loco_core *test = calloc(1, sizeof(*test));
    struct cs2_core_io io = { 0 };
    if (!test)
	return NULL;
    if (snprintf(test->dir, sizeof(test->dir), "%s", dir) >= (int)sizeof(test->dir)) {
	free(test);
	return NULL;
    }
    test->core.slave = slave;
    io.can_enqueue = test_loco_can;
    io.udp_send = test_loco_net;
    io.tcp_send_all = test_loco_net;
    if (cs2_core_init(&test->core, &io, test->dir) < 0) {
	cs2_core_close(&test->core);
	free(test->core.cfg.page_name);
	free(test);
	return NULL;
    }
    return test;
}

void test_loco_destroy(struct test_loco_core *test) {
    cs2_core_close(&test->core);
    free(test->core.cfg.page_name);
    if (page_name)
	free_track_file(page_name);
    free(page_name);
    page_name = NULL;
    delete_all_loco_data();
    free(test);
}

size_t test_loco_count(struct test_loco_core *test) {
    return test->core.loco_count;
}

const char *test_loco_name(struct test_loco_core *test, size_t index) {
    return test->core.locos[index].config.name;
}

unsigned int test_loco_uid(struct test_loco_core *test, size_t index) {
    return test->core.locos[index].config.uid;
}

int test_loco_config_matches(struct test_loco_core *test, size_t index,
			     unsigned int dv, const char *icon,
			     unsigned int function_type, unsigned int mfx_target) {
    struct loco_data_t *config = &test->core.locos[index].config;
    return config->dv == dv && config->icon && strcmp(config->icon, icon) == 0 &&
	config->function[0].type == function_type && config->mfxAdr &&
	config->mfxAdr->target == mfx_target;
}

void test_loco_standard_fields(struct test_loco_core *test, size_t index,
			       unsigned int *fields) {
    const struct loco_data_t *config = &test->core.locos[index].config;
    fields[0] = config->address;
    fields[1] = config->sid;
    fields[2] = config->mfxuid;
    fields[3] = config->symbol;
    fields[4] = config->function[0].type;
    fields[5] = config->function[0].duration;
    fields[6] = config->function[15].type;
    fields[7] = config->function[15].duration;
    fields[8] = config->function[15].value;
}

int test_loco_print(struct test_loco_core *test, size_t index, const char *path) {
    FILE *file = fopen(path, "w");
    if (!file)
	return -1;
    print_loco(file, &test->core.locos[index].config, 0);
    return fclose(file);
}

unsigned int test_loco_velocity(struct test_loco_core *test, size_t index) {
    return test->core.locos[index].velocity;
}

unsigned int test_loco_direction(struct test_loco_core *test, size_t index) {
    return test->core.locos[index].direction;
}

unsigned int test_loco_session(struct test_loco_core *test) {
    return test->core.mfx_session;
}

void test_loco_handle_can(struct test_loco_core *test, unsigned char *frame) {
    cs2_core_handle_frame(&test->core, CS2_SRC_CAN, -1, frame);
}

void test_loco_handle_udp(struct test_loco_core *test, unsigned char *frame) {
    cs2_core_handle_frame(&test->core, CS2_SRC_UDP, -1, frame);
}
