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
M_GLEISBOX_ALL_PROTO_ENABLE = bytes.fromhex("00004b0f060000000008070000")
# command 0x18 "Softwarestand Anfrage / Teilnehmer Ping", DLC 0
M_SOFTWARE_VERSION_REQUEST_MEMBER_PING = bytes.fromhex("00304b0f000000000000000000")
M_MASTER_PING_ANSWER = bytes.fromhex("00314b0f0803cc8ac30206ffff")
# command 0x1B "Bootloader CAN gebunden" (service), sent with every periodic
# ping in master mode
M_BOOTLOADER_CAN_BOUND = bytes.fromhex("00364b0f000000000000000000")
PING_TIME = 10  # master mode ping interval in seconds (src/cs2-core/cs2-core.c)

BUILD = None
LIB = None

CONFIG_SEND_CALLBACK = ctypes.CFUNCTYPE(
    ctypes.c_int, ctypes.c_void_p, ctypes.c_int, ctypes.POINTER(ctypes.c_ubyte), ctypes.c_int)


class CanFrame(ctypes.Structure):
    _fields_ = [("can_id", ctypes.c_uint32), ("can_dlc", ctypes.c_uint8),
                ("pad", ctypes.c_uint8 * 3), ("data", ctypes.c_uint8 * 8)]


class ConfigData(ctypes.Structure):
    _fields_ = [
        ("stream_padded_size", ctypes.c_int), ("stream_size", ctypes.c_int),
        ("stream_remaining", ctypes.c_int), ("decoded_size", ctypes.c_int),
        ("crc", ctypes.c_uint16), ("guihash", ctypes.c_uint16),
        ("dir", ctypes.c_char_p), ("name", ctypes.c_char_p),
        ("next", ctypes.c_int), ("verbose", ctypes.c_int), ("track_index", ctypes.c_int),
        ("state", ctypes.c_uint), ("start", ctypes.c_int), ("stream", ctypes.c_int),
        ("cs2_tcp_socket", ctypes.c_int), ("cs2_config_copy", ctypes.c_int),
        ("stream_offset", ctypes.c_uint), ("stream_data", ctypes.c_void_p),
        ("decoded_data", ctypes.c_void_p), ("page_name", ctypes.c_void_p),
        ("stream_hash", ctypes.c_uint16),
        ("stream_encoding", ctypes.c_int),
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
          s("cs2-core/gateway.c"), s("cs2-core/cs2-core.c"), s("cs2-core/cs2-config-stream.c"),
          s("cs2-core/cs2-config-request.c"),
          s("cs2-core/mfx.c"), s("cs2-core/gio.c"),
          s("crc-ccitt.c"), s("cs2-core/read-cs2-config.c"), s("cs2-core/write-cs2-config.c"), "-lz"])
    _gcc(["-shared", "-fPIC", "-o", os.path.join(BUILD, "can_shim.so"),
          os.path.join(HERE, "native", "can_shim.c"), "-ldl"])


def load_lib():
    """Build the gateway helpers and core as a shared library for native tests."""
    global LIB
    if LIB:
        return
    s = lambda name: os.path.join(SRC, name)  # noqa: E731
    _gcc(["-shared", "-fPIC", "-I", s("cs2-core"), "-I", SRC, "-o", os.path.join(BUILD, "libgio.so"),
          s("cs2-core/gio.c"), s("cs2-core/mfx.c"), s("cs2-core/cs2-config-stream.c"),
          s("cs2-core/cs2-config-request.c"),
          s("crc-ccitt.c"), s("cs2-core/read-cs2-config.c"),
          s("cs2-core/write-cs2-config.c"),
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
        ("generateHash", [ctypes.c_uint32], ctypes.c_uint16),
        ("test_config_send_stream", [c_char_p, c_char_p, ctypes.c_uint32, ctypes.POINTER(c_int),
                                     c_int, c_int, ctypes.c_uint8], c_int),
        ("cs2_config_send_stream_data",
         [c_void_p, ctypes.c_size_t, ctypes.c_uint32, ctypes.POINTER(c_int), c_int,
          c_int, ctypes.c_uint8, c_int, CONFIG_SEND_CALLBACK, c_void_p], c_int),
        ("test_config_reassemble", [ctypes.POINTER(ConfigData), c_char_p], c_int),
        ("test_config_reassemble_raw", [ctypes.POINTER(ConfigData), c_char_p], c_int),
        ("test_config_reassemble_encoding", [ctypes.POINTER(ConfigData), c_char_p, c_int], c_int),
        ("test_core_handle_config_frame", [ctypes.POINTER(ConfigData), c_char_p], None),
        ("test_core_send_start_frames", [c_int, ctypes.c_uint8], c_int),
        ("test_core_identity_frames", [ctypes.c_uint32, c_int], c_int),
        ("test_loco_create", [c_char_p, c_int], c_void_p),
        ("test_loco_destroy", [c_void_p], None),
        ("test_loco_count", [c_void_p], ctypes.c_size_t),
        ("test_magnet_count", [c_void_p], ctypes.c_size_t),
        ("test_loco_name", [c_void_p, ctypes.c_size_t], c_char_p),
        ("test_loco_uid", [c_void_p, ctypes.c_size_t], ctypes.c_uint),
        ("test_loco_config_matches", [c_void_p, ctypes.c_size_t, ctypes.c_uint, c_char_p,
                                      ctypes.c_uint, ctypes.c_uint], c_int),
        ("test_loco_standard_fields", [c_void_p, ctypes.c_size_t, ctypes.POINTER(ctypes.c_uint)], None),
        ("test_loco_print", [c_void_p, ctypes.c_size_t, c_char_p], c_int),
        ("test_loco_velocity", [c_void_p, ctypes.c_size_t], ctypes.c_uint),
        ("test_loco_direction", [c_void_p, ctypes.c_size_t], ctypes.c_uint),
        ("test_loco_function_value", [c_void_p, ctypes.c_size_t, ctypes.c_size_t], ctypes.c_uint),
        ("test_loco_mfx_block_count", [c_void_p, ctypes.c_size_t], ctypes.c_size_t),
        ("test_loco_function_type", [c_void_p, ctypes.c_size_t, ctypes.c_size_t], ctypes.c_uint),
        ("test_loco_mfx_name_address", [c_void_p, ctypes.c_size_t], ctypes.c_uint),
        ("test_loco_mfx_block", [c_void_p, ctypes.c_size_t, ctypes.c_size_t], ctypes.c_uint),
        ("test_core_track_page_name", [ctypes.c_size_t], c_char_p),
        ("test_loco_session", [c_void_p], ctypes.c_uint),
        ("test_loco_handle_can", [c_void_p, c_char_p], None),
        ("test_loco_handle_udp", [c_void_p, c_char_p], None),
        ("test_loco_service", [c_void_p], None),
        ("test_loco_config_requests", [c_void_p], ctypes.c_uint),
        ("test_loco_expire_capture", [c_void_p], c_int),
        ("test_loco_expire_ms2", [c_void_p], c_int),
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

    def __init__(self, test, args=(), sndbuf=4096, config_dir=CONFIG_DIR, ports=None,
                 start_frame=M_GLEISBOX_ALL_PROTO_ENABLE, consume_slave_ping=True):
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
        if "-s" not in args:
            test.assertEqual(self.udp_recv(), start_frame)
        elif consume_slave_ping:
            test.assertEqual(self.bus_recv_packet(), M_SOFTWARE_VERSION_REQUEST_MEMBER_PING)
            test.assertEqual(self.udp_recv(), M_SOFTWARE_VERSION_REQUEST_MEMBER_PING)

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

    def bus_recv_packet(self, timeout=3.0):
        frame = self.bus_recv(timeout)
        if frame is None:
            return None
        can_id, dlc, data = frame
        return frame_to_net(can_id, data, dlc)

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


def request_udp_config_content(test, gateway, name, tcp_clients=(), canid=0x00401234):
    request = canid.to_bytes(4, "big") + bytes([8]) + name.encode().ljust(8, b"\0")
    test.assertEqual(len(request), 13)
    gateway.udp_send(request)
    ack = bytes([0x00, 0x41]) + request[2:]
    test.assertEqual(gateway.udp_recv(), ack)
    test.assertEqual(gateway.bus_recv(), frame_to_can(request))
    test.assertEqual(gateway.bus_recv_packet(), ack)
    header = gateway.udp_recv()
    test.assertIsNotNone(header, "config stream header is missing")
    test.assertEqual(header[:2], b"\x00\x42")
    stream_frames = [header]
    stream_length = int.from_bytes(header[5:9], "big")
    padded_length = (stream_length + 7) & ~7
    stream = bytearray()
    test.assertEqual(gateway.bus_recv_packet(), header)
    while len(stream) < padded_length:
        frame = gateway.udp_recv()
        test.assertIsNotNone(frame, "config stream data is incomplete")
        test.assertEqual(frame[4], 8)
        test.assertEqual(gateway.bus_recv_packet(), frame)
        stream_frames.append(frame)
        stream.extend(frame[5:13])
    for client in tcp_clients:
        test.assertEqual(recv_exact(client, (len(stream_frames) + 1) * CAN_ENCAP_SIZE),
                         ack + b"".join(stream_frames))
    test.assertGreaterEqual(stream_length, 4)
    return zlib.decompress(stream[4:stream_length])


def assert_core_config_response(test, gateway, ack, stream_frames, tcp_clients=()):
    expected = [ack] + list(stream_frames)
    test.assertEqual([gateway.udp_recv() for _ in expected], expected)
    test.assertEqual([gateway.bus_recv_packet() for _ in expected], expected)
    for client in tcp_clients:
        test.assertEqual(recv_exact(client, len(expected) * CAN_ENCAP_SIZE), b"".join(expected))






















class LocoStateFixture:
    def setUp(self):
        self.dir = tempfile.mkdtemp(prefix="can2lan-locos-")
        self.addCleanup(shutil.rmtree, self.dir, True)
        with open(os.path.join(self.dir, "gleisbild.cs2"), "w") as fp:
            fp.write("[gleisbild]\n")
        with open(os.path.join(self.dir, "fahrstrassen.cs2"), "w") as fp:
            fp.write("[fahrstrassen]\n")
        with open(os.path.join(self.dir, "magnetartikel.cs2"), "w") as fp:
            fp.write("[magnetartikel]\n")
        with open(os.path.join(self.dir, "lokomotive.cs2"), "w") as fp:
            fp.write("[lokomotive]\nlokomotive\n .name=Zug B\n .uid=0x4001\n"
                     " .velocity=999\n .richtung=2\n"
                     "lokomotive\n .name=Zug A\n .uid=0x4002\n"
                     " .velocity=100\n .richtung=2\n")


class StreamReceptionFixture:
    """Exercise the core stream receiver against an isolated file."""

    CONTENT = b"[lokomotive]\nname\n .name=BR 140\n"
    ORIGINAL = b"existing configuration\n"

    def setUp(self):
        self.dir = tempfile.mkdtemp(prefix="can2lan-rx-")
        self.addCleanup(shutil.rmtree, self.dir, True)
        self.path = os.path.join(self.dir, "lokomotive.cs2")
        with open(self.path, "wb") as fp:
            fp.write(self.ORIGINAL)
        self.cfg = ConfigData(dir=os.fsencode(self.dir + "/"), name=b"lokomotive.cs2", guihash=0x4B0F)
        self.addCleanup(self.free_buffers)

    def free_buffers(self):
        libc = ctypes.CDLL(None)
        libc.free.argtypes = [ctypes.c_void_p]
        for field in ("stream_data", "decoded_data"):
            libc.free(getattr(self.cfg, field))
            setattr(self.cfg, field, None)

    def feed(self, frames):
        with quiet_stderr():
            return [LIB.test_config_reassemble(ctypes.byref(self.cfg), frame) for frame in frames]

    def content(self):
        with open(self.path, "rb") as fp:
            return fp.read()

    def frames(self):
        return model_config_stream(self.CONTENT, 0x00424B0F)

    def compressed_frames(self, compressed, decoded_size):
        payload = decoded_size.to_bytes(4, "big") + compressed
        padded = payload.ljust((len(payload) + 7) // 8 * 8, b"\0")
        header = (bytes.fromhex("00424b0f") + b"\x06" + len(payload).to_bytes(4, "big")
                  + crc_ccitt(padded).to_bytes(2, "big") + b"\0\0")
        return [header] + [bytes.fromhex("00424b0f08") + padded[i:i + 8]
                           for i in range(0, len(padded), 8)]

    def start_copy(self):
        sender, peer = socket.socketpair()
        self.addCleanup(sender.close)
        self.addCleanup(peer.close)
        self.cfg.state = 1  # CS2_STATE_NORMAL_CONFIG
        self.cfg.next = 1  # loks is already being copied; mags is next
        self.cfg.cs2_tcp_socket = sender.fileno()
        return peer

    def assert_copy_skipped(self, peer, frames):
        self.assertEqual(self.feed(frames)[-1], 0)
        self.assertEqual(self.cfg.state, 1)
        self.assertEqual(self.cfg.next, 2)
        self.assertFalse(self.cfg.start or self.cfg.stream)
        self.assertFalse(self.cfg.stream_data or self.cfg.decoded_data)
        self.assertEqual(recv_exact(peer, 13),
                         bytes.fromhex("00404b0f08") + b"mags\0\0\0\0")



class MfxRegistrationFixture:
    def setUp(self):
        self.dir = tempfile.mkdtemp(prefix="can2lan-mfx-")
        self.addCleanup(shutil.rmtree, self.dir, True)
        shutil.copytree(CONFIG_DIR, self.dir, dirs_exist_ok=True)
        with open(os.path.join(self.dir, "lokomotive.cs2"), "w") as fp:
            fp.write("[lokomotive]\nsession\n .id=1\nlokomotive\n .name=Existing\n .uid=0x4001\n"
                     " .typ=mfx\n .adresse=1\n .sid=1\n .mfxuid=0xabcdef01\n"
                     " .dv=46481\n .blocks=0 0 12 16 24\n .futureField=retained\n"
                     " .prg\n ..unknown=retained\n")

    @staticmethod
    def net_frame(canid, dlc, data):
        return canid.to_bytes(4, "big") + bytes([dlc]) + data.ljust(8, b"\0")

    def start_gateway(self, slave=False, args=()):
        self.gw = Gateway(self, args=(("-s",) if slave else ()) + args, config_dir=self.dir)
        if not slave:
            self.assertEqual(self.gw.bus_recv(), frame_to_can(M_GLEISBOX_ALL_PROTO_ENABLE))

    def inject_can_frame(self, frame, expected_command=None):
        canid = int.from_bytes(frame[:4], "big")
        self.gw.bus_send(canid, frame[5:], frame[4])
        if expected_command is not None:
            self.assertEqual(self.gw.bus_recv(5), frame_to_can(expected_command))
            self.assertEqual(self.gw.udp_recv(5), expected_command)
        self.assertEqual(self.gw.udp_recv(5), frame)

    def read_request(self, cv, index):
        loc_id = 0x4002
        cv_index = (index << 10) | cv
        data = loc_id.to_bytes(4, "big") + cv_index.to_bytes(2, "big") + b"\x04"
        return self.net_frame(0x000E4B0F, 7, data)

    def send_cv_batch(self, cv, index, values, next_request=None):
        for offset, value in enumerate(values):
            current_index = index + offset
            cv_index = (current_index << 10) | cv
            data = (0x4002).to_bytes(4, "big") + cv_index.to_bytes(2, "big") + bytes([value])
            response = self.net_frame(0x000F434D, 7, data)
            expected = next_request if offset == len(values) - 1 else None
            self.inject_can_frame(response, expected)

    def import_decoder(self, before_finish=None, full_blocks=False, last_block_type=8,
                       function_symbol=(0x87, 0x25, 0x00), function_symbols=None):
        if function_symbols is None:
            function_symbols = [function_symbol]
        uid = 0x12345678
        sid = 2
        uid_bytes = uid.to_bytes(4, "big")
        sid_bytes = sid.to_bytes(2, "big")
        loc_id = (0x4000 + sid).to_bytes(4, "big")

        discovery = self.net_frame(0x00030300, 5, uid_bytes + b"\x20")
        bind = self.net_frame(0x00044B0F, 6, uid_bytes + sid_bytes)
        self.inject_can_frame(discovery, bind)

        bind_response = self.net_frame(0x0005434D, 6, uid_bytes + sid_bytes)
        verify = self.net_frame(0x00064B0F, 6, uid_bytes + sid_bytes)
        self.inject_can_frame(bind_response, verify)

        verify_response = self.net_frame(0x0007434D, 7, uid_bytes + sid_bytes + b"\xd1")
        write = self.net_frame(0x00104B0F, 8, loc_id + b"\0\0\x03\x80")
        self.inject_can_frame(verify_response, write)

        unrelated_write = self.net_frame(0x0011434D, 8, b"\0\0\x40\x01\0\0\x03\x80")
        self.inject_can_frame(unrelated_write)
        self.assertIsNone(self.gw.bus_recv(0.2))
        write_response = self.net_frame(0x0011434D, 8, loc_id + b"\0\0\x03\x80")
        self.inject_can_frame(write_response)
        initial_read = self.read_request(0, 0)
        self.assertEqual(self.gw.bus_recv(3), frame_to_can(initial_read))
        self.assertEqual(self.gw.udp_recv(3), initial_read)

        unrelated_read = self.net_frame(0x000F434D, 7, loc_id + b"\0\x01\x01")
        self.inject_can_frame(unrelated_read)
        self.assertIsNone(self.gw.bus_recv(0.2))
        self.send_cv_batch(0, 0, [1, 1, 1, 0], self.read_request(0, 4))
        self.send_cv_batch(0, 4, [1, 2, 0, 0], self.read_request(1, 0))
        if full_blocks:
            self.send_cv_batch(1, 0, [0x17, 16, 44, 78], self.read_request(1, 4))
            self.send_cv_batch(1, 4, [75, 0, 0, 0], self.read_request(2, 0))
        else:
            self.send_cv_batch(1, 0, [0x17, 1, 0, 0], self.read_request(2, 0))
        self.send_cv_batch(2, 0, [0x18, ord("E"), ord("n"), ord("g")],
                           self.read_request(2, 4))
        function_block = 64 if full_blocks else 4
        self.send_cv_batch(2, 4, [ord("i"), ord("n"), ord("e"), 0],
                           self.read_request(function_block, 0))
        self.send_cv_batch(function_block, 0, [1, 4, 2, 0],
                           self.read_request(function_block, 4))
        self.send_cv_batch(function_block, 4, [len(function_symbols), 1, 0, 0],
                           self.read_request(function_block + 1, 0))
        if before_finish:
            before_finish()
        for i, symbol in enumerate(function_symbols):
            if i + 1 < len(function_symbols):
                next_request = self.read_request(function_block + 2 + i, 0)
            else:
                next_request = self.read_request(176, 0) if full_blocks else None
            self.send_cv_batch(function_block + 1 + i, 0, [0x10, *symbol], next_request)
        if full_blocks:
            for cv, block_type, next_cv in ((176, 5, 312), (312, 7, 300),
                                            (300, last_block_type, None)):
                self.send_cv_batch(cv, 0, [1, block_type, 1, 0], self.read_request(cv, 4))
                self.send_cv_batch(cv, 4, [1, 1, 0, 0],
                                   self.read_request(next_cv, 0) if next_cv is not None else None)
        return discovery, verify, verify_response

