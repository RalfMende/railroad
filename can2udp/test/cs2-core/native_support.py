"""Shared native build fixtures and socket helpers."""

import contextlib
import ctypes
import os
import platform
import random
import re
import select
import shutil
import signal
import socket
import struct
import subprocess
import tempfile
import time
import unittest
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
# CAN2LAN_SRC may select another source tree with the same cs2-core layout.
SRC = os.environ.get("CAN2LAN_SRC", os.path.join(ROOT, "src"))
CONFIG_DIR = os.path.join(ROOT, "files", "maerklin", "config")
from wire_model import (CAN_EFF_FLAG, CAN_ENCAP_SIZE, crc_ccitt,  # noqa: E402
                          frame_to_can, frame_to_net)
from wire_model import send_tcp_config_data as model_config_stream  # noqa: E402

# values from src/cs2-core/gateway.h
MAX_TCP_CONN = 64
CAN_TX_QUEUE_LEN = 256
CAN_TX_RETRY_US = 5000
TCP_TX_QUEUE_MAX = 96 * 1024
MAX_CONFIG_STREAM_SIZE = 4 * 1024 * 1024  # implementation limit in cs2-core.c
CRC, COMPRESSED, BCCHANGE = 0x01, 0x02, 0x04

CAN_FRAME = struct.Struct("=IB3x8s")  # struct can_frame: 16 bytes
M_GLEISBOX_ALL_PROTO_ENABLE = bytes.fromhex("00000301060000000008070000")
# command 0x18 "Softwarestand Anfrage / Teilnehmer Ping", DLC 0
M_SOFTWARE_VERSION_REQUEST_MEMBER_PING = bytes.fromhex("00304b0f000000000000000000")
M_MASTER_PING_ANSWER = bytes.fromhex("00314b0f0803cc8ac30206ffff")
# ping answer of the slave mode (M_CAN_PING_CS2_3 in src/cs2-core/cs2-core.c):
# response bit set, DLC 8, SW version 0x0402, device id 0xFFFF (CS2-GUI)
M_CAN_PING_ANSWER = bytes([0x00, 0x31, 0x03, 0x00, 0x08, 0x00, 0x00, 0x00, 0x00, 0x04, 0x02, 0xFF, 0xFF])
# command 0x1B "Bootloader CAN gebunden" (service), sent with every periodic
# ping in master mode (M_BOOTLOADER_CAN_BOUND in src/cs2-core/cs2-core.c)
M_BOOTLOADER_CAN_BOUND = bytes.fromhex("00364b0f000000000000000000")
PING_TIME = 10  # master mode ping interval in seconds (src/cs2-core/cs2-core.c)

BUILD = None
LIB = None


class CanFrame(ctypes.Structure):
    _fields_ = [("can_id", ctypes.c_uint32), ("can_dlc", ctypes.c_uint8),
                ("pad", ctypes.c_uint8 * 3), ("data", ctypes.c_uint8 * 8)]


class Filter(ctypes.Structure):
    _fields_ = [("mask", ctypes.c_uint32), ("id", ctypes.c_uint32), ("use", ctypes.c_int)]


class ConfigData(ctypes.Structure):
    _fields_ = [
        ("deflated_stream_size", ctypes.c_int), ("deflated_size", ctypes.c_int),
        ("deflated_size_counter", ctypes.c_int), ("inflated_size", ctypes.c_int),
        ("crc", ctypes.c_uint16), ("guihash", ctypes.c_uint16),
        ("dir", ctypes.c_char_p), ("name", ctypes.c_char_p),
        ("next", ctypes.c_int), ("verbose", ctypes.c_int), ("track_index", ctypes.c_int),
        ("state", ctypes.c_uint), ("start", ctypes.c_int), ("stream", ctypes.c_int),
        ("cs2_tcp_socket", ctypes.c_int), ("cs2_config_copy", ctypes.c_int),
        ("ddi", ctypes.c_uint), ("deflated_data", ctypes.c_void_p),
        ("inflated_data", ctypes.c_void_p), ("page_name", ctypes.c_void_p),
        ("stream_hash", ctypes.c_uint16),
    ]


def _gcc(args):
    result = subprocess.run(["gcc", "-g", "-O1", "-std=gnu99"] + args,
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, universal_newlines=True)
    if result.returncode:
        raise RuntimeError("gcc failed:\n" + result.stdout)




def native_available():
    return (platform.system() == "Linux" and shutil.which("gcc")
            and os.path.exists("/usr/include/zlib.h")
            and os.path.exists("/usr/include/linux/can.h"))


def setUpModule():
    global BUILD, LIB
    LIB = None
    if not native_available():
        return
    BUILD = tempfile.mkdtemp(prefix="can2lan-test-")
    s = lambda name: os.path.join(SRC, name)  # noqa: E731
    _gcc(["-I", s("cs2-core"), "-I", SRC, "-o", os.path.join(BUILD, "can2lan"),
          s("cs2-core/gateway.c"), s("cs2-core/cs2-core.c"), s("cs2-core/mfx.c"), s("cs2-core/gio.c"), s("cs2-core/ascii-frame.c"),
          s("crc-ccitt.c"), s("cs2-core/read-cs2-config.c"), "-lz"])
    _gcc(["-shared", "-fPIC", "-o", os.path.join(BUILD, "can_shim.so"),
          os.path.join(HERE, "native", "can_shim.c"), "-ldl"])


def load_lib():
    """Build the gateway helpers and core as a shared library for native tests."""
    global LIB
    if LIB:
        return
    s = lambda name: os.path.join(SRC, name)  # noqa: E731
    _gcc(["-shared", "-fPIC", "-I", s("cs2-core"), "-I", SRC, "-o", os.path.join(BUILD, "libgio.so"),
          s("cs2-core/gio.c"), s("cs2-core/mfx.c"), s("crc-ccitt.c"), s("cs2-core/ascii-frame.c"), s("cs2-core/read-cs2-config.c"),
          os.path.join(HERE, "native", "core_config_test.c"),
          os.path.join(HERE, "native", "gio_stubs.c"), "-lz"])
    LIB = ctypes.CDLL(os.path.join(BUILD, "libgio.so"))
    c_int, c_void_p, c_char_p = ctypes.c_int, ctypes.c_void_p, ctypes.c_char_p
    for name, argtypes, restype in [
        ("tcp_tx_register", [c_int], c_int),
        ("tcp_tx_unregister", [c_int], None),
        ("tcp_tx_flush_all", [], None),
        ("tcp_tx_flush_fd", [c_int], None),
        ("tcp_tx_fill_wfds", [c_void_p], c_int),
        ("tcp_tx_dead", [c_int], c_int),
        ("tcp_tx_pending", [c_int], ctypes.c_size_t),
        ("net_to_net", [c_int, c_void_p, c_char_p, c_int], c_int),
        ("frame_to_net", [c_int, c_void_p, ctypes.POINTER(CanFrame)], c_int),
        ("can_tx_enqueue", [c_char_p], c_int),
        ("can_tx_free", [], c_int),
        ("can_tx_service", [c_int], ctypes.c_long),
        ("test_config_send_stream", [c_char_p, c_char_p, ctypes.c_uint32, ctypes.POINTER(c_int),
                                     c_int, c_int, ctypes.c_uint8], c_int),
        ("test_config_reassemble", [ctypes.POINTER(ConfigData), c_char_p], c_int),
        ("test_core_send_start_frames", [c_int, c_int, c_int], c_int),
        ("test_loco_create", [c_char_p, c_int], c_void_p),
        ("test_loco_destroy", [c_void_p], None),
        ("test_loco_count", [c_void_p], ctypes.c_size_t),
        ("test_loco_name", [c_void_p, ctypes.c_size_t], c_char_p),
        ("test_loco_uid", [c_void_p, ctypes.c_size_t], ctypes.c_uint),
        ("test_loco_config_matches", [c_void_p, ctypes.c_size_t, ctypes.c_uint, c_char_p,
                                      ctypes.c_uint, ctypes.c_uint], c_int),
        ("test_loco_standard_fields", [c_void_p, ctypes.c_size_t, ctypes.POINTER(ctypes.c_uint)], None),
        ("test_loco_print", [c_void_p, ctypes.c_size_t, c_char_p], c_int),
        ("test_loco_velocity", [c_void_p, ctypes.c_size_t], ctypes.c_uint),
        ("test_loco_direction", [c_void_p, ctypes.c_size_t], ctypes.c_uint),
        ("test_loco_handle_can", [c_void_p, c_char_p], None),
    ]:
        func = getattr(LIB, name)
        func.argtypes = argtypes
        func.restype = restype


class LibTestCase(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        load_lib()






def tearDownModule():
    if BUILD:
        shutil.rmtree(BUILD, ignore_errors=True)


# ---------------------------------------------------------------- helpers

@contextlib.contextmanager
def quiet_stderr():
    """can2lan error macros print to stderr; keep the test output readable."""
    saved = os.dup(2)
    with open(os.devnull, "wb") as null:
        os.dup2(null.fileno(), 2)
        try:
            yield
        finally:
            os.dup2(saved, 2)
            os.close(saved)


def recv_exact(sock, count, timeout=5.0):
    sock.settimeout(timeout)
    data = b""
    while len(data) < count:
        chunk = sock.recv(count - len(data))
        if not chunk:
            raise EOFError("connection closed after %d of %d bytes" % (len(data), count))
        data += chunk
    return data


def split_frames(data):
    assert len(data) % CAN_ENCAP_SIZE == 0
    return [data[i:i + CAN_ENCAP_SIZE] for i in range(0, len(data), CAN_ENCAP_SIZE)]


def seq_frame(i):
    """Network frame with a sequence number, for order and loss checks."""
    return frame_to_net(0x00080300 | CAN_EFF_FLAG, struct.pack(">H", i), 2)


def seq_can(i):
    """The same as a SocketCAN frame as the CAN bus would deliver it."""
    return CAN_FRAME.pack(0x00080300 | CAN_EFF_FLAG, 2, struct.pack(">H", i).ljust(8, b"\0"))


def seq_of(netframe):
    return struct.unpack(">H", netframe[5:7])[0]


def fd_in_wfds(fd):
    buf = ctypes.create_string_buffer(128)  # fd_set
    LIB.tcp_tx_fill_wfds(buf)
    return bool(buf.raw[fd // 8] & (1 << (fd % 8)))


class Client:
    """A TCP client of the gateway as seen by gio.c: (server end, peer end)."""

    def __init__(self, test, sndbuf=None):
        self.srv, self.peer = socket.socketpair(socket.AF_UNIX, socket.SOCK_STREAM)
        if sndbuf:
            self.srv.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, sndbuf)
        self.fd = self.srv.fileno()
        self.received = bytearray()
        self.peer.setblocking(False)
        self.registered = LIB.tcp_tx_register(self.fd) == 0
        test.addCleanup(self.close)

    def close(self):
        LIB.tcp_tx_unregister(self.fd)
        self.srv.close()
        self.peer.close()

    def read_available(self):
        try:
            while True:
                chunk = self.peer.recv(65536)
                if not chunk:
                    return
                self.received += chunk
        except BlockingIOError:
            pass


def pump(clients, wanted, timeout=10.0):
    """Drive the real flush code like the main loop does until every client
    has received `wanted` bytes (or the timeout hits)."""
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        LIB.tcp_tx_flush_all()
        for client in clients:
            client.read_available()
        if all(len(c.received) >= wanted for c in clients):
            return
        time.sleep(0.001)


# ----------------------------------------------- gio.c: TCP client queues





# ---------------------------------------------- gio.c: CAN transmit queue



# ---------------------------------------------- core: config data streams





# ------------------------------------------------ the complete gateway

class Gateway:
    """The real can2lan binary, with the test acting as CAN bus, UDP peer and TCP client."""

    def __init__(self, test, args=(), sndbuf=4096, config_dir=CONFIG_DIR, ports=None):
        self.test = test
        self.ports = dict(ports) if ports is not None else {}
        if ports is None:
            for name, kind in (("udp_in", socket.SOCK_DGRAM), ("udp_out", socket.SOCK_DGRAM),
                               ("tcp", socket.SOCK_STREAM), ("tcp2", socket.SOCK_STREAM)):
                probe = socket.socket(socket.AF_INET, kind)
                probe.bind(("127.0.0.1", 0))
                self.ports[name] = probe.getsockname()[1]
                probe.close()
        self.bus, child = socket.socketpair(socket.AF_UNIX, socket.SOCK_DGRAM)
        self.udp_rx = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.udp_rx.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1 << 20)
        self.udp_rx.bind(("127.0.0.1", self.ports["udp_out"]))
        self.udp_tx = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.clients = []
        self.log = tempfile.TemporaryFile()
        env = dict(os.environ, LD_PRELOAD=os.path.join(BUILD, "can_shim.so"), CAN_SHIM_FD=str(child.fileno()),
                   CAN_SHIM_SNDBUF=str(sndbuf),
                   CAN_SHIM_UDP_IN=str(self.ports["udp_in"]), CAN_SHIM_UDP_OUT=str(self.ports["udp_out"]),
                   CAN_SHIM_TCP=str(self.ports["tcp"]), CAN_SHIM_TCP2=str(self.ports["tcp2"]))
        self.proc = subprocess.Popen(
            [os.path.join(BUILD, "can2lan"), "-f", "-c", config_dir,
             "-b", "127.0.0.1", "-i", "vcan0"] + list(args),
            env=env, pass_fds=(child.fileno(),), stdout=self.log, stderr=self.log)
        child.close()
        test.addCleanup(self.stop)
        self._wait_until_listening()
        if "-S" not in args:
            test.assertEqual(self.udp_recv(), M_GLEISBOX_ALL_PROTO_ENABLE)

    def _wait_until_listening(self):
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline:
            if self.proc.poll() is not None:
                self.test.fail("can2lan exited: " + self.output())
            probe = socket.socket()
            try:
                probe.connect(("127.0.0.1", self.ports["tcp"]))
                probe.close()
                break
            except OSError:
                probe.close()
                time.sleep(0.02)
        else:
            self.test.fail("can2lan does not listen: " + self.output())
        # the probe connection is closed again, the gateway handles that
        time.sleep(0.1)

    def output(self):
        self.log.seek(0)
        return self.log.read().decode(errors="replace")[-2000:]

    def alive(self):
        return self.proc.poll() is None

    def stop(self):
        if self.alive():
            self.proc.send_signal(signal.SIGTERM)
            try:
                self.proc.wait(3)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait()
        for sock in [self.bus, self.udp_rx, self.udp_tx] + self.clients:
            sock.close()
        self.log.close()

    # --- CAN bus side
    def bus_recv(self, timeout=3.0):
        self.bus.settimeout(timeout)
        try:
            return CAN_FRAME.unpack(self.bus.recv(100))
        except socket.timeout:
            return None

    def bus_drain(self):
        frames = []
        self.bus.setblocking(False)
        try:
            while True:
                frames.append(CAN_FRAME.unpack(self.bus.recv(100)))
        except BlockingIOError:
            return frames

    def bus_send(self, can_id, data, dlc=None):
        dlc = len(data) if dlc is None else dlc
        self.bus.settimeout(10)   # a gateway which stopped reading must fail the test, not hang it
        self.bus.send(CAN_FRAME.pack(can_id | CAN_EFF_FLAG, dlc, data.ljust(8, b"\0")))

    # --- UDP / TCP side
    def udp_send(self, packet):
        self.udp_tx.sendto(packet, ("127.0.0.1", self.ports["udp_in"]))

    def udp_recv(self, timeout=3.0):
        self.udp_rx.settimeout(timeout)
        try:
            return self.udp_rx.recv(100)
        except socket.timeout:
            return None

    def connect(self, rcvbuf=None):
        sock = socket.socket()
        if rcvbuf:
            sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, rcvbuf)
        sock.connect(("127.0.0.1", self.ports["tcp"]))
        sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        self.clients.append(sock)
        # Connection setup no longer sends an embedded ping to synchronize
        # the test with the gateway's accept loop.
        time.sleep(0.05)
        return sock

    def connect_ascii(self):
        sock = socket.socket()
        sock.connect(("127.0.0.1", self.ports["tcp2"]))
        self.clients.append(sock)
        return sock


def receive_udp_config_content(test, gateway, header=None, ignored=()):
    if header is None:
        header = gateway.udp_recv()
    test.assertIsNotNone(header, "config stream header is missing")
    test.assertEqual(header[:2], b"\x00\x42")
    test.assertEqual(header[4], 6)
    stream_length = int.from_bytes(header[5:9], "big")
    padded_length = (stream_length + 7) & ~7
    stream = bytearray()
    while len(stream) < padded_length:
        frame = gateway.udp_recv()
        test.assertIsNotNone(frame, "config stream data is incomplete")
        if frame in ignored:
            continue
        test.assertEqual(frame[4], 8)
        stream.extend(frame[5:13])
    test.assertGreaterEqual(stream_length, 4)
    return zlib.decompress(stream[4:stream_length])


def request_udp_config_content(test, gateway, name):
    request = bytes([0x00, 0x40, 0x12, 0x34, 0x08]) + name.encode().ljust(8, b"\0")
    test.assertEqual(len(request), 13)
    gateway.udp_send(request)
    test.assertEqual(gateway.udp_recv(), bytes([0x00, 0x41]) + request[2:])
    test.assertEqual(gateway.bus_recv(), frame_to_can(request))
    return receive_udp_config_content(test, gateway)




















