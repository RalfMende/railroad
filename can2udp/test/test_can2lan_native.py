#!/usr/bin/env python3
"""
Tests of the REAL cs2-core gateway C code (no Python models of the C logic).

test_can2lan.py models the wire format in Python. This file builds the real
sources with the system gcc and tests them:

1. gio.c and cs2-core.c are built as a shared library and tested
   through ctypes: transmit queues use socketpair() sockets for TCP and CAN,
   config stream reception uses an isolated temporary file. The expected wire
   bytes come from the specification models in test_can2lan.py.

2. TestNativeGateway: the complete can2lan binary runs against real UDP and
   TCP sockets. The PF_CAN socket is replaced via LD_PRELOAD
   (native/can_shim.c) by an AF_UNIX datagram socket, so the test is the CAN
   bus: it sees the frames can2lan writes and injects frames can2lan reads.
   This exercises the main loop: pacing, back pressure, slow clients, ...

Needs Linux, gcc, zlib and the SocketCAN headers. On macOS use
test/run_native_tests.sh, which runs everything in the omega-sdk container.

Run: python3 -m unittest -v test/test_can2lan_native.py   (from can2udp/)
"""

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
import sys
import tempfile
import time
import unittest
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
# CAN2LAN_SRC may select another source tree with the same cs2-core layout.
SRC = os.environ.get("CAN2LAN_SRC", os.path.join(ROOT, "src"))
CONFIG_DIR = os.path.join(ROOT, "files", "maerklin", "config")
sys.path.insert(0, HERE)

from test_can2lan import (CAN_EFF_FLAG, CAN_ENCAP_SIZE, crc_ccitt,  # noqa: E402
                          frame_to_can, frame_to_net)
from test_can2lan import send_tcp_config_data as model_config_stream  # noqa: E402

# values from src/can2lan.h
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
# ping answer of the slave mode (M_CAN_PING_CS2_3 in src/cs2-core.c):
# response bit set, DLC 8, SW version 0x0402, device id 0xFFFF (CS2-GUI)
M_CAN_PING_ANSWER = bytes([0x00, 0x31, 0x03, 0x00, 0x08, 0x00, 0x00, 0x00, 0x00, 0x04, 0x02, 0xFF, 0xFF])
# command 0x1B "Bootloader CAN gebunden" (service), sent with every periodic
# ping in master mode (M_BOOTLOADER_CAN_BOUND in src/cs2-core.c)
M_BOOTLOADER_CAN_BOUND = bytes.fromhex("00364b0f000000000000000000")
PING_TIME = 10  # master mode ping interval in seconds (src/cs2-core.c)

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


class TestServiceBuilds(unittest.TestCase):
    def test_can2lan_and_cs2_core_build_separately(self):
        if not shutil.which("make"):
            self.skipTest("make is required to test the service builds")
        src = os.path.join(BUILD, "build-src")
        shutil.copytree(SRC, src, ignore=shutil.ignore_patterns("*.o", "can2lan"))
        subprocess.run(["make", "-C", src, "-j2", "can2lan", "cs2-core"],
                       check=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        legacy = subprocess.run([os.path.join(src, "can2lan"), "-h"],
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT).stdout
        core = subprocess.run([os.path.join(src, "cs2-core", "cs2-core"), "-h"],
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT).stdout
        self.assertNotIn(b"slave mode", legacy)
        self.assertIn(b"slave mode", core)


def setUpModule():
    global BUILD
    if (platform.system() != "Linux" or not shutil.which("gcc")
            or not os.path.exists("/usr/include/zlib.h")
            or not os.path.exists("/usr/include/linux/can.h")):
        raise unittest.SkipTest("native tests need Linux, gcc, zlib and the SocketCAN headers "
                                "(on macOS run test/run_native_tests.sh)")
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


class TestNativeCoreStart(LibTestCase):
    def test_start_frame_sent_to_all_transports(self):
        pairs = [socket.socketpair() for _ in range(3)]
        for pair in pairs:
            for sock in pair:
                self.addCleanup(sock.close)
        self.assertEqual(LIB.test_core_send_start_frames(*[pair[0].fileno() for pair in pairs]), 0)
        for _, peer in pairs:
            self.assertEqual(recv_exact(peer, 13), M_GLEISBOX_ALL_PROTO_ENABLE)

    def test_start_frame_reports_udp_failure_and_still_sends_tcp(self):
        can, can_peer = socket.socketpair()
        tcp, tcp_peer = socket.socketpair()
        for sock in (can, can_peer, tcp, tcp_peer):
            self.addCleanup(sock.close)
        with quiet_stderr():
            self.assertEqual(LIB.test_core_send_start_frames(can.fileno(), -1, tcp.fileno()), -1)
        self.assertEqual(recv_exact(can_peer, 13), M_GLEISBOX_ALL_PROTO_ENABLE)
        self.assertEqual(recv_exact(tcp_peer, 13), M_GLEISBOX_ALL_PROTO_ENABLE)


class TestNativeLocoState(LibTestCase):
    def setUp(self):
        self.dir = tempfile.mkdtemp(prefix="can2lan-locos-")
        self.addCleanup(shutil.rmtree, self.dir, True)
        with open(os.path.join(self.dir, "gleisbild.cs2"), "w") as fp:
            fp.write("[gleisbild]\n")
        with open(os.path.join(self.dir, "magnetartikel.cs2"), "w") as fp:
            fp.write("[magnetartikel]\n")
        with open(os.path.join(self.dir, "lokomotive.cs2"), "w") as fp:
            fp.write("[lokomotive]\nlokomotive\n .name=Zug B\n .uid=0x4001\n"
                     " .velocity=999\n .richtung=2\n"
                     "lokomotive\n .name=Zug A\n .uid=0x4002\n"
                     " .velocity=100\n .richtung=2\n")

    def test_initial_state_and_confirmed_can_updates(self):
        for slave in (0, 1):
            with self.subTest(slave=slave):
                core = LIB.test_loco_create(os.fsencode(self.dir), slave)
                self.assertTrue(core)
                try:
                    self.assertEqual(LIB.test_loco_count(core), 2)
                    self.assertEqual([LIB.test_loco_name(core, i) for i in range(2)], [b"Zug B", b"Zug A"])
                    self.assertEqual([LIB.test_loco_velocity(core, i) for i in range(2)], [0, 0])
                    self.assertEqual([LIB.test_loco_direction(core, i) for i in range(2)], [1, 1])
                    # Requests do not update state; only the confirmed response does.
                    LIB.test_loco_handle_can(core, bytes.fromhex("00080300060000400103200000"))
                    self.assertEqual(LIB.test_loco_velocity(core, 0), 0)
                    LIB.test_loco_handle_can(core, bytes.fromhex("00090300060000400103200000"))
                    self.assertEqual(LIB.test_loco_velocity(core, 0), 800)
                    for invalid in ("00090300050000400101000000",
                                    "00090300060000409901000000",
                                    "00090300060000400104000000",
                                    "000b0300050000400104000000"):
                        LIB.test_loco_handle_can(core, bytes.fromhex(invalid))
                    self.assertEqual(LIB.test_loco_velocity(core, 0), 800)
                    self.assertEqual(LIB.test_loco_direction(core, 0), 1)
                    LIB.test_loco_handle_can(core, bytes.fromhex("000b0300050000400102000000"))
                    self.assertEqual(LIB.test_loco_direction(core, 0), 2)
                    self.assertEqual(LIB.test_loco_velocity(core, 0), 0)
                    self.assertEqual(LIB.test_loco_velocity(core, 1), 0)
                    self.assertEqual(LIB.test_loco_direction(core, 1), 1)
                    LIB.test_loco_handle_can(core, bytes.fromhex("00090300060000400103200000"))
                    LIB.test_loco_handle_can(core, bytes.fromhex("000b0300050000400100000000"))
                    self.assertEqual(LIB.test_loco_velocity(core, 0), 800)
                    self.assertEqual(LIB.test_loco_direction(core, 0), 2)
                    LIB.test_loco_handle_can(core, bytes.fromhex("000b0300050000400103000000"))
                    self.assertEqual(LIB.test_loco_velocity(core, 0), 0)
                    self.assertEqual(LIB.test_loco_direction(core, 0), 1)
                finally:
                    LIB.test_loco_destroy(core)

    def test_duplicate_names_and_independent_core_lifetimes(self):
        with open(os.path.join(self.dir, "lokomotive.cs2"), "a") as fp:
            fp.write("lokomotive\n .name=Zug B\n .uid=0x4003\n")
        first = LIB.test_loco_create(os.fsencode(self.dir), 1)
        self.assertTrue(first)
        try:
            second = LIB.test_loco_create(os.fsencode(self.dir), 1)
            self.assertTrue(second)
            try:
                self.assertEqual(LIB.test_loco_count(first), 3)
                self.assertEqual([LIB.test_loco_name(first, i) for i in range(3)],
                                 [b"Zug B", b"Zug A", b"Zug B"])
                LIB.test_loco_handle_can(first, bytes.fromhex("00090300060000400303200000"))
                self.assertEqual(LIB.test_loco_velocity(first, 0), 0)
                self.assertEqual(LIB.test_loco_velocity(first, 2), 800)
            finally:
                LIB.test_loco_destroy(second)
            self.assertEqual(LIB.test_loco_name(first, 2), b"Zug B")
        finally:
            LIB.test_loco_destroy(first)

    def test_missing_loco_name_fails_initialization(self):
        with open(os.path.join(self.dir, "lokomotive.cs2"), "w") as fp:
            fp.write("[lokomotive]\nlokomotive\n .uid=0x4001\n")
        with quiet_stderr():
            self.assertFalse(LIB.test_loco_create(os.fsencode(self.dir), 1))

    def test_complete_known_config_survives_parser_and_reallocation(self):
        with open(os.path.join(self.dir, "lokomotive.cs2"), "w") as fp:
            fp.write("[lokomotive]\nlokomotive\n .name=Existing\n .uid=0x4005\n"
                     " .typ=mfx\n .dv=46481\n .icon=mSD3_Logo\n"
                     " .funktionen\n ..nr=0\n ..typ=43\n"
                     " .mfxAdr\n ..target=12\n"
                     "lokomotive\n .name=Other\n .uid=0x4006\n")
        core = LIB.test_loco_create(os.fsencode(self.dir), 0)
        self.assertTrue(core)
        try:
            self.assertEqual(LIB.test_loco_count(core), 2)
            self.assertTrue(LIB.test_loco_config_matches(core, 0, 46481, b"mSD3_Logo", 43, 12))
        finally:
            LIB.test_loco_destroy(core)

    def test_blank_lines_and_final_line_without_newline(self):
        prefix = ("\n \t\n[lokomotive]\n\nlokomotive\n .name=Zug B\n \t\n"
                  " .uid=0x4001\n\nlokomotive\n .name=Zug A\n .uid=0x4002")
        for slave in (0, 1):
            for suffix in ("", "\n", "\n ", "\n" * 128 + " \t\n \n"):
                with self.subTest(slave=slave, suffix=repr(suffix)):
                    with open(os.path.join(self.dir, "lokomotive.cs2"), "wb") as fp:
                        fp.write((prefix + suffix).encode())
                    libc = ctypes.CDLL(None)
                    libc.fflush(None)
                    saved_stdout = os.dup(1)
                    with tempfile.TemporaryFile() as output:
                        try:
                            os.dup2(output.fileno(), 1)
                            core = LIB.test_loco_create(os.fsencode(self.dir), slave)
                            libc.fflush(None)
                        finally:
                            os.dup2(saved_stdout, 1)
                            os.close(saved_stdout)
                        output.seek(0)
                        captured = output.read()
                    self.assertTrue(core)
                    try:
                        self.assertEqual(captured, b"")
                        self.assertEqual(LIB.test_loco_count(core), 2)
                        self.assertEqual([LIB.test_loco_name(core, i) for i in range(2)],
                                         [b"Zug B", b"Zug A"])
                        self.assertEqual([LIB.test_loco_uid(core, i) for i in range(2)],
                                         [0x4001, 0x4002])
                    finally:
                        LIB.test_loco_destroy(core)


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

class TestNativeTcpSendQueue(LibTestCase):
    """Per client send queue in gio.c (net_to_net, tcp_tx_*)."""

    def test_frame_is_queued_until_flush(self):
        c = Client(self)
        frame = bytes(range(13))
        self.assertEqual(LIB.net_to_net(c.fd, None, frame, 13), 0)
        self.assertEqual(LIB.tcp_tx_pending(c.fd), 13)
        c.read_available()
        self.assertEqual(bytes(c.received), b"")
        LIB.tcp_tx_flush_all()
        c.read_available()
        self.assertEqual(bytes(c.received), frame)
        self.assertEqual(LIB.tcp_tx_pending(c.fd), 0)

    def test_many_frames_keep_order(self):
        c = Client(self)
        frames = [seq_frame(i) for i in range(500)]
        for frame in frames:
            self.assertEqual(LIB.net_to_net(c.fd, None, frame, 13), 0)
        pump([c], 500 * 13)
        self.assertEqual(split_frames(bytes(c.received)), frames)

    def test_slow_client_never_blocks_and_loses_nothing(self):
        c = Client(self, sndbuf=4096)
        frames = [seq_frame(i) for i in range(3000)]  # 39 KB, far more than the socket takes
        start = time.monotonic()
        for frame in frames:
            self.assertEqual(LIB.net_to_net(c.fd, None, frame, 13), 0)
        LIB.tcp_tx_flush_all()
        self.assertLess(time.monotonic() - start, 1.0, "queueing must not block")
        self.assertGreater(LIB.tcp_tx_pending(c.fd), 0)
        self.assertTrue(fd_in_wfds(c.fd), "pending data must be reported to select()")
        pump([c], 3000 * 13)
        self.assertEqual(split_frames(bytes(c.received)), frames)
        self.assertEqual(LIB.tcp_tx_pending(c.fd), 0)
        self.assertFalse(fd_in_wfds(c.fd))

    def test_stuck_client_is_dropped_without_affecting_others(self):
        stuck = Client(self, sndbuf=4096)
        good = Client(self)
        frames = [seq_frame(i & 0xFFFF) for i in range(20000)]
        start = time.monotonic()
        failed_at = None
        max_pending = 0
        for n, frame in enumerate(frames):
            LIB.net_to_net(good.fd, None, frame, 13)
            if LIB.net_to_net(stuck.fd, None, frame, 13) != 0:
                failed_at = n
                break
            max_pending = max(max_pending, LIB.tcp_tx_pending(stuck.fd))
            if n % 100 == 0:
                LIB.tcp_tx_flush_all()
                good.read_available()
        self.assertIsNotNone(failed_at, "queue growth must be bounded")
        self.assertLess(time.monotonic() - start, 5.0)
        self.assertLessEqual(max_pending, TCP_TX_QUEUE_MAX, "memory per client is bounded")
        self.assertGreater(max_pending, TCP_TX_QUEUE_MAX - 13, "the whole queue was used before giving up")
        self.assertTrue(LIB.tcp_tx_dead(stuck.fd))
        self.assertEqual(LIB.tcp_tx_pending(stuck.fd), 0, "memory of a dead client is released")
        self.assertEqual(LIB.net_to_net(stuck.fd, None, frames[0], 13), -1)
        self.assertFalse(LIB.tcp_tx_dead(good.fd))
        pump([good], (failed_at + 1) * 13)
        self.assertEqual(split_frames(bytes(good.received)), frames[:failed_at + 1])

    def test_disconnected_client_is_marked_dead_without_sigpipe(self):
        c = Client(self)
        c.peer.close()
        old = signal.signal(signal.SIGPIPE, signal.SIG_DFL)  # would kill the test run on a plain write()
        try:
            LIB.net_to_net(c.fd, None, bytes(13), 13)
            LIB.tcp_tx_flush_all()
        finally:
            signal.signal(signal.SIGPIPE, old)
        self.assertTrue(LIB.tcp_tx_dead(c.fd))

    def test_client_table_is_bounded_and_slots_are_reused(self):
        clients = [Client(self) for _ in range(MAX_TCP_CONN)]
        self.assertTrue(all(c.registered for c in clients))
        with quiet_stderr():
            extra = Client(self)
        self.assertFalse(extra.registered, "table is full")
        # an unregistered TCP socket still gets its data, sent directly
        frame = bytes(range(13))
        self.assertEqual(LIB.net_to_net(extra.fd, None, frame, 13), 0)
        extra.read_available()
        self.assertEqual(bytes(extra.received), frame)
        LIB.tcp_tx_unregister(clients[0].fd)
        self.assertEqual(LIB.tcp_tx_register(extra.fd), 0)

    def test_datagram_sender_does_not_block_on_full_socket(self):
        # UDP broadcast and the CAN side use unregistered sockets: never block
        a, b = socket.socketpair(socket.AF_UNIX, socket.SOCK_DGRAM)
        self.addCleanup(a.close)
        self.addCleanup(b.close)
        results = []
        start = time.monotonic()
        with quiet_stderr():
            for i in range(20000):                # until the socket is full
                results.append(LIB.net_to_net(a.fileno(), None, seq_frame(i & 0xFFFF), 13))
                if results[-1] != 0:
                    break
        self.assertLess(time.monotonic() - start, 2.0, "a full socket must not block the sender")
        self.assertEqual(results[-1], -1, "a full socket drops the datagram instead of blocking")
        self.assertEqual(results[0], 0)


class TestNativeFrameToNet(LibTestCase):
    """frame_to_net() of gio.c against the specification model."""

    def setUp(self):
        self.a, self.b = socket.socketpair(socket.AF_UNIX, socket.SOCK_DGRAM)
        self.addCleanup(self.a.close)
        self.addCleanup(self.b.close)

    def _send(self, can_id, data, dlc):
        frame = CanFrame(can_id=can_id | CAN_EFF_FLAG, can_dlc=dlc)
        frame.data[:len(data)] = list(data)
        return LIB.frame_to_net(self.a.fileno(), None, ctypes.byref(frame))

    def test_matches_model(self):
        cases = [(0x00473211, b"\x43\x53\x32\x08\x0b", 5), (0x1FFFFFFF, bytes(range(8)), 8),
                 (0x00000001, b"", 0), (0x00230000, b"\xaa", 1), (0x00420300, bytes(range(8, 16)), 8)]
        for can_id, data, dlc in cases:
            self.assertEqual(self._send(can_id, data, dlc), 0)
            self.assertEqual(self.b.recv(100), frame_to_net(can_id | CAN_EFF_FLAG, data, dlc))

    def test_filter(self):
        flt = (Filter * 2).in_dll(LIB, "filter")
        flt[0].mask, flt[0].id, flt[0].use = 0x00FF0000, 0x00170000, 1
        try:
            self.assertEqual(self._send(0x00171234, b"", 0), 0)
            self.b.setblocking(False)
            with self.assertRaises(BlockingIOError):
                self.b.recv(100)
            self.assertEqual(self._send(0x00181234, b"", 0), 0)
            self.assertEqual(self.b.recv(100)[0:4], bytes([0x00, 0x18, 0x12, 0x34]))
        finally:
            flt[0].use = 0

    def test_tcp_client_gets_frame_through_its_queue(self):
        c = Client(self)
        frame = CanFrame(can_id=0x00473211 | CAN_EFF_FLAG, can_dlc=1)
        frame.data[0] = 0x42
        self.assertEqual(LIB.frame_to_net(c.fd, None, ctypes.byref(frame)), 0)
        self.assertEqual(LIB.tcp_tx_pending(c.fd), 13)
        pump([c], 13)
        self.assertEqual(bytes(c.received), frame_to_net(0x00473211 | CAN_EFF_FLAG, b"\x42", 1))


# ---------------------------------------------- gio.c: CAN transmit queue

class TestNativeCanQueue(LibTestCase):
    """CAN transmit queue with pacing (can_tx_*)."""

    def setUp(self):
        self.can, self.bus = socket.socketpair(socket.AF_UNIX, socket.SOCK_DGRAM)
        self.can.setblocking(False)
        self.bus.setblocking(False)
        self.addCleanup(self.can.close)
        self.addCleanup(self.bus.close)
        self.fd = self.can.fileno()
        self.drain()

    def drain(self):
        """Service until the queue is empty (leftovers of an earlier failed test)."""
        sink = socket.socketpair(socket.AF_UNIX, socket.SOCK_DGRAM)
        try:
            while True:
                wait = LIB.can_tx_service(sink[0].fileno())
                if wait < 0:
                    return
                sink[1].setblocking(False)
                try:
                    sink[1].recv(100)
                except BlockingIOError:
                    pass
                time.sleep(wait / 1e6)
        finally:
            sink[0].close()
            sink[1].close()

    def read_bus(self):
        frames = []
        try:
            while True:
                frames.append(CAN_FRAME.unpack(self.bus.recv(100)))
        except BlockingIOError:
            return frames

    def run_until_empty(self, timeout=10.0):
        """Run the service like the main loop does, return the frames seen on the bus."""
        seen = []
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            wait = LIB.can_tx_service(self.fd)
            seen += self.read_bus()
            if wait < 0:
                return seen
            time.sleep(wait / 1e6)
        self.fail("CAN queue did not drain")

    def test_conversion_matches_model(self):
        packets = [frame_to_net(0x00473211 | CAN_EFF_FLAG, b"\x43\x53\x32\x08\x0b", 5),
                   frame_to_net(0x1FFFFFFF, bytes(range(8)), 8), frame_to_net(0x1, b"", 0)]
        for packet in packets:
            self.assertEqual(LIB.can_tx_enqueue(packet), 0)
        for packet, frame in zip(packets, self.run_until_empty()):
            can_id, dlc, data = frame_to_can(packet)
            self.assertEqual(frame, (can_id, dlc, data))

    def test_empty_queue_reports_nothing_to_do(self):
        self.assertEqual(LIB.can_tx_service(self.fd), -1)
        self.assertEqual(LIB.can_tx_free(), CAN_TX_QUEUE_LEN)

    def test_pacing_without_blocking(self):
        normal = [seq_frame(i) for i in range(5)]
        update = [frame_to_net(0x00420300 | CAN_EFF_FLAG, b"", 0)] * 4  # command 0x42: shorter break
        for packet in normal + update:
            self.assertEqual(LIB.can_tx_enqueue(packet), 0)
        sent_at = []
        free = LIB.can_tx_free()
        while LIB.can_tx_free() < CAN_TX_QUEUE_LEN:
            start = time.monotonic()
            wait = LIB.can_tx_service(self.fd)
            now = time.monotonic()
            self.assertLess(now - start, 0.005, "can_tx_service must never sleep")
            if LIB.can_tx_free() > free:
                sent_at.append(now)
                free = LIB.can_tx_free()
            self.read_bus()
            if wait > 0:
                time.sleep(wait / 1e6)
        self.assertEqual(len(sent_at), 9)
        gaps = [b - a for a, b in zip(sent_at, sent_at[1:])]
        for gap in gaps[:4]:                  # between normal frames: 10 ms
            self.assertGreaterEqual(gap, 0.0095)
        for gap in gaps[5:]:                  # between 0x42 frames: 2 ms
            self.assertGreaterEqual(gap, 0.0019)
            self.assertLess(gap, 0.0095)

    def test_queue_is_bounded_and_keeps_order(self):
        for i in range(CAN_TX_QUEUE_LEN):
            self.assertEqual(LIB.can_tx_enqueue(frame_to_net(0x00420300 | CAN_EFF_FLAG, struct.pack(">H", i), 2)), 0)
        self.assertEqual(LIB.can_tx_free(), 0)
        self.assertEqual(LIB.can_tx_enqueue(seq_frame(0)), -1, "full queue must refuse, not overwrite")
        seen = self.run_until_empty()
        self.assertEqual([struct.unpack(">H", f[2][:2])[0] for f in seen], list(range(CAN_TX_QUEUE_LEN)))

    def test_full_interface_queue_keeps_the_frame_and_retries(self):
        filler = 0
        try:
            while True:
                self.can.send(bytes(16))
                filler += 1
        except BlockingIOError:
            pass
        self.assertGreater(filler, 0)
        self.assertEqual(LIB.can_tx_enqueue(seq_frame(7)), 0)
        wait = LIB.can_tx_service(self.fd)
        while wait != CAN_TX_RETRY_US:       # first the pacing time, then the failed write
            self.assertGreater(wait, 0)
            time.sleep(wait / 1e6)
            wait = LIB.can_tx_service(self.fd)
        self.assertEqual(LIB.can_tx_free(), CAN_TX_QUEUE_LEN - 1, "frame must stay queued")
        self.assertEqual(len(self.read_bus()), filler, "bus got only the filler")
        time.sleep(CAN_TX_RETRY_US / 1e6)
        self.assertEqual(LIB.can_tx_service(self.fd), -1)
        self.assertEqual(LIB.can_tx_free(), CAN_TX_QUEUE_LEN)
        frames = self.read_bus()
        self.assertEqual(len(frames), 1, "frame is sent exactly once")
        self.assertEqual(frames[0][2][:2], struct.pack(">H", 7))

    def test_hard_error_drops_the_frame_instead_of_blocking(self):
        self.assertEqual(LIB.can_tx_enqueue(seq_frame(1)), 0)
        self.assertEqual(LIB.can_tx_enqueue(seq_frame(2)), 0)
        wait = LIB.can_tx_service(-1)
        while wait > 0 and LIB.can_tx_free() < CAN_TX_QUEUE_LEN - 1:
            time.sleep(wait / 1e6)
            wait = LIB.can_tx_service(-1)
        self.assertEqual(LIB.can_tx_free(), CAN_TX_QUEUE_LEN - 1, "bad frame dropped, next one still queued")
        # the next frame is delivered normally
        frames = self.run_until_empty()
        self.assertEqual([f[2][:2] for f in frames], [struct.pack(">H", 2)])


# ---------------------------------------------- core: config data streams

class TestNativeConfigStream(LibTestCase):
    """Core config stream sender against the specification model."""

    REQ_ID = 0x00401234

    def setUp(self):
        self.dir = tempfile.mkdtemp(prefix="can2lan-cfg-")
        self.addCleanup(shutil.rmtree, self.dir, True)

    def write(self, name, content):
        with open(os.path.join(self.dir, name), "wb") as fp:
            fp.write(content)

    def send(self, clients, name=b"lokomotive.cs2", flags=CRC | COMPRESSED, fill=0, canid=None):
        fds = (ctypes.c_int * len(clients))(*[c.fd for c in clients])
        return LIB.test_config_send_stream(name, self.dir.encode() + b"/", canid or self.REQ_ID, fds,
                                           len(clients), flags, fill)

    def test_stream_matches_model(self):
        content = b"[lokomotive]\nname\n .name=BR 140\n" * 20
        self.write("lokomotive.cs2", content)
        c = Client(self)
        self.assertEqual(self.send([c]), 0)
        expected = model_config_stream(content, self.REQ_ID)
        pump([c], len(expected) * 13)
        self.assertEqual(split_frames(bytes(c.received)), expected)

    def test_broadcast_change_stream_matches_model(self):
        content = b"[lokomotive]\n" * 50
        self.write("lokomotive.cs2", content)
        c = Client(self)
        self.assertEqual(self.send([c], flags=CRC | COMPRESSED | BCCHANGE, fill=0x11, canid=0x00434711), 0)
        expected = model_config_stream(content, 0x00434711, broadcast=True, fill=0x11)
        pump([c], len(expected) * 13)
        self.assertEqual(split_frames(bytes(c.received)), expected)

    def test_large_stream_to_slow_client_does_not_block(self):
        rng = random.Random(1)
        content = bytes(rng.randrange(256) for _ in range(30000))  # incompressible, ~49 KB on the wire
        self.write("lokomotive.cs2", content)
        c = Client(self, sndbuf=4096)
        start = time.monotonic()
        self.assertEqual(self.send([c]), 0)
        LIB.tcp_tx_flush_all()
        self.assertLess(time.monotonic() - start, 1.0, "queueing a stream must not block the gateway")
        expected = model_config_stream(content, self.REQ_ID)
        self.assertGreater(LIB.tcp_tx_pending(c.fd), 0)
        pump([c], len(expected) * 13)
        frames = split_frames(bytes(c.received))
        self.assertEqual(frames, expected)
        # independent of the model: CRC and content from the wire
        stream_len = int.from_bytes(frames[0][5:9], "big")
        payload = b"".join(f[5:13] for f in frames[1:])
        self.assertEqual(crc_ccitt(payload), int.from_bytes(frames[0][9:11], "big"))
        self.assertEqual(zlib.decompress(payload[4:stream_len]), content)

    def test_one_stuck_client_does_not_stop_the_broadcast(self):
        rng = random.Random(2)
        content = bytes(rng.randrange(256) for _ in range(30000))
        self.write("lokomotive.cs2", content)
        first, stuck, last = Client(self), Client(self, sndbuf=4096), Client(self)
        expected = model_config_stream(content, self.REQ_ID)
        results = []
        for n in range(3):                    # 3 streams: more than a stuck client's queue can take
            results.append(self.send([first, stuck, last]))
            pump([first, last], (n + 1) * len(expected) * 13)
        self.assertTrue(LIB.tcp_tx_dead(stuck.fd))
        self.assertIn(-1, results)
        self.assertFalse(LIB.tcp_tx_dead(first.fd))
        self.assertFalse(LIB.tcp_tx_dead(last.fd))
        for client in (first, last):
            frames = split_frames(bytes(client.received))
            self.assertEqual(frames, expected * 3)


class TestNativeStreamReception(LibTestCase):
    """Exercise the core stream receiver against an isolated file."""

    CONTENT = b"[lokomotive]\nname\n .name=BR 140\n"
    ORIGINAL = b"existing configuration\n"

    def setUp(self):
        self.dir = tempfile.mkdtemp(prefix="can2lan-rx-")
        self.addCleanup(shutil.rmtree, self.dir, True)
        self.path = os.path.join(self.dir, "lokomotive.cs2")
        with open(self.path, "wb") as fp:
            fp.write(self.ORIGINAL)
        self.cfg = ConfigData(dir=os.fsencode(self.dir + "/"), name=b"lokomotive.cs2")
        self.addCleanup(self.free_buffers)

    def free_buffers(self):
        libc = ctypes.CDLL(None)
        libc.free.argtypes = [ctypes.c_void_p]
        for field in ("deflated_data", "inflated_data"):
            libc.free(getattr(self.cfg, field))
            setattr(self.cfg, field, None)

    def feed(self, frames):
        with quiet_stderr():
            return [LIB.test_config_reassemble(ctypes.byref(self.cfg), frame) for frame in frames]

    def content(self):
        with open(self.path, "rb") as fp:
            return fp.read()

    def frames(self):
        return model_config_stream(self.CONTENT, 0x00420300)

    def compressed_frames(self, compressed, inflated_size):
        payload = inflated_size.to_bytes(4, "big") + compressed
        padded = payload.ljust((len(payload) + 7) // 8 * 8, b"\0")
        header = (bytes.fromhex("00420300") + b"\x06" + len(payload).to_bytes(4, "big")
                  + crc_ccitt(padded).to_bytes(2, "big") + b"\0\0")
        return [header] + [bytes.fromhex("0042030008") + padded[i:i + 8]
                           for i in range(0, len(padded), 8)]

    def start_copy(self):
        sender, peer = socket.socketpair()
        self.addCleanup(sender.close)
        self.addCleanup(peer.close)
        self.cfg.state = 1  # CS2_STATE_NORMAL_CONFIG
        self.cfg.next = 1  # loks is already being copied; mags is next
        self.cfg.cs2_tcp_socket = sender.fileno()
        return peer

    def assert_copy_aborted(self, peer, frames):
        self.assertEqual(self.feed(frames)[-1], 0)
        self.assertEqual(self.cfg.state, 0)
        self.assertEqual(self.cfg.next, 1)
        self.assertFalse(self.cfg.start or self.cfg.stream)
        self.assertFalse(self.cfg.deflated_data or self.cfg.inflated_data)
        peer.settimeout(0.2)
        with self.assertRaises(socket.timeout):
            peer.recv(1)

    def test_valid_stream_writes_config(self):
        self.feed(self.frames())
        self.assertEqual(self.content(), self.CONTENT)
        self.assertFalse(self.cfg.start or self.cfg.stream)

    def test_broadcast_uses_sender_hash_for_every_frame(self):
        for canid in (0x00424711, 0x0042634A):
            with self.subTest(canid=canid):
                frames = model_config_stream(self.CONTENT, canid, broadcast=True)
                self.feed(frames)
                self.assertEqual(self.content(), self.CONTENT)
                self.assertFalse(self.cfg.start or self.cfg.stream)
                with open(self.path, "wb") as fp:
                    fp.write(self.ORIGINAL)

    def test_other_sender_frames_do_not_interrupt_active_broadcast(self):
        frames = model_config_stream(self.CONTENT, 0x00424711, broadcast=True)
        other = model_config_stream(b"other sender", 0x0042634A, broadcast=True)
        bad = bytearray(other[1])
        bad[4] = 5
        self.feed([frames[0], other[0], other[1], bytes(bad)])
        self.assertTrue(self.cfg.start)
        self.assertEqual(self.content(), self.ORIGINAL)
        self.feed(frames[1:])
        self.assertEqual(self.content(), self.CONTENT)

    def test_non_matching_response_hash_is_not_accepted(self):
        frames = model_config_stream(self.CONTENT, 0x00424711)
        self.feed(frames)
        self.assertFalse(self.cfg.start or self.cfg.stream)
        self.assertEqual(self.content(), self.ORIGINAL)

    def test_empty_config_stream_writes_empty_file(self):
        self.feed(model_config_stream(b"", 0x00420300))
        self.assertEqual(self.content(), b"")
        self.assertFalse(self.cfg.start or self.cfg.stream)

    def test_valid_streams_with_varied_lengths_and_padding(self):
        for size in (1, 7, 8, 9, 256, 4096):
            with self.subTest(size=size):
                content = bytes(i % 251 for i in range(size))
                self.feed(model_config_stream(content, 0x00420300))
                self.assertEqual(self.content(), content)

    def test_crc_error_does_not_replace_config_and_receiver_recovers(self):
        frames = self.frames()
        bad = bytearray(frames[-1])
        bad[-1] ^= 1
        self.feed(frames[:-1] + [bytes(bad)])
        self.assertEqual(self.content(), self.ORIGINAL)
        self.feed(frames)
        self.assertEqual(self.content(), self.CONTENT)

    def test_copy_stops_after_crc_error(self):
        peer = self.start_copy()
        frames = self.frames()
        bad = bytearray(frames[-1])
        bad[-1] ^= 1
        self.assert_copy_aborted(peer, frames[:-1] + [bytes(bad)])
        self.assertEqual(self.content(), self.ORIGINAL)

    def test_copy_stops_after_decompression_error(self):
        peer = self.start_copy()
        frames = [bytearray(frame) for frame in self.frames()]
        frames[1][9] = 0xFF
        crc = crc_ccitt(b"".join(frame[5:13] for frame in frames[1:]))
        frames[0][9:11] = crc.to_bytes(2, "big")
        self.assert_copy_aborted(peer, [bytes(frame) for frame in frames])
        self.assertEqual(self.content(), self.ORIGINAL)

    def test_copy_rejects_incomplete_or_wrong_length_zlib_streams(self):
        compressed = zlib.compress(self.CONTENT)
        cases = (("truncated", compressed[:-1], len(self.CONTENT)),
                 ("length_too_large", compressed, len(self.CONTENT) + 1),
                 ("length_too_small", compressed, len(self.CONTENT) - 1),
                 ("zero_length", compressed, 0),
                 ("trailing_bytes", compressed + b"\x01", len(self.CONTENT)))
        for label, data, inflated_size in cases:
            with self.subTest(case=label):
                with open(self.path, "wb") as fp:
                    fp.write(self.ORIGINAL)
                peer = self.start_copy()
                self.assert_copy_aborted(peer, self.compressed_frames(data, inflated_size))
                self.assertEqual(self.content(), self.ORIGINAL)

    def test_copy_stops_when_config_file_cannot_be_opened(self):
        peer = self.start_copy()
        self.cfg.name = b"missing/lokomotive.cs2"
        self.assert_copy_aborted(peer, self.frames())
        self.assertEqual(self.content(), self.ORIGINAL)

    def test_copy_stops_when_config_name_is_missing(self):
        peer = self.start_copy()
        self.cfg.name = None
        self.assert_copy_aborted(peer, self.frames())
        self.assertEqual(self.content(), self.ORIGINAL)

    def test_copy_stops_when_file_write_or_close_fails(self):
        peer = self.start_copy()
        os.unlink(self.path)
        os.symlink("/dev/full", self.path)
        self.assert_copy_aborted(peer, self.frames())

    def test_successful_copy_requests_next_config(self):
        peer = self.start_copy()
        self.assertEqual(self.feed(self.frames())[-1], 1)
        self.assertEqual(self.content(), self.CONTENT)
        self.assertEqual(recv_exact(peer, 13),
                         bytes([0x00, 0x40, 0xAF, 0x7E, 0x08]) + b"mags\0\0\0\0")
        self.assertEqual(self.cfg.state, 1)
        self.assertEqual(self.cfg.next, 2)

    def test_copy_stops_if_next_request_cannot_be_sent(self):
        peer = self.start_copy()
        peer.close()
        self.assertEqual(self.feed(self.frames())[-1], 0)
        self.assertEqual(self.content(), self.CONTENT)
        self.assertEqual(self.cfg.state, 0)
        self.assertEqual(self.cfg.next, 1)

    def test_invalid_dlc_aborts_and_ignores_remaining_frames(self):
        frames = self.frames()
        for prefix in (frames[:1], frames[:2]):
            with self.subTest(received=len(prefix)):
                self.feed(prefix)
                bad = bytearray(frames[1])
                bad[4] = 5
                self.assertEqual(self.feed([bytes(bad)]), [0])
                self.assertFalse(self.cfg.start or self.cfg.stream)
                self.feed(frames[len(prefix):])
                self.assertEqual(self.content(), self.ORIGINAL)
        self.feed(frames)
        self.assertEqual(self.content(), self.CONTENT)

    def test_incomplete_stream_does_not_write_and_new_stream_replaces_it(self):
        frames = self.frames()
        self.feed(frames[:-1])
        self.assertTrue(self.cfg.start or self.cfg.stream)
        self.assertEqual(self.content(), self.ORIGINAL)
        self.feed(frames)
        self.assertEqual(self.content(), self.CONTENT)

    def test_stream_size_limit_and_oversized_values(self):
        header = bytearray(self.frames()[0])
        header[5:9] = MAX_CONFIG_STREAM_SIZE.to_bytes(4, "big")
        self.assertEqual(self.feed([bytes(header)]), [1])
        self.assertTrue(self.cfg.start)
        bad = bytearray(self.frames()[1])
        bad[4] = 5
        self.feed([bytes(bad)])

        for size in (MAX_CONFIG_STREAM_SIZE + 1, 0x80000000, 0xFFFFFFFF):
            with self.subTest(deflated_size=size):
                header[5:9] = size.to_bytes(4, "big")
                self.assertEqual(self.feed([bytes(header)]), [0])
                self.assertFalse(self.cfg.start or self.cfg.stream)
        header = self.frames()[0]
        data = bytearray(self.frames()[1])
        data[5:9] = MAX_CONFIG_STREAM_SIZE.to_bytes(4, "big")
        self.feed([header, bytes(data)])
        self.assertTrue(self.cfg.stream)
        bad = bytearray(data)
        bad[4] = 5
        self.feed([bytes(bad)])
        for size in (MAX_CONFIG_STREAM_SIZE + 1, 0x80000000, 0xFFFFFFFF):
            with self.subTest(inflated_size=size):
                header = self.frames()[0]
                data = bytearray(self.frames()[1])
                data[5:9] = size.to_bytes(4, "big")
                self.feed([header])
                self.assertEqual(self.feed([bytes(data)]), [0])
                self.assertFalse(self.cfg.start or self.cfg.stream)
        self.assertEqual(self.content(), self.ORIGINAL)
        self.feed(self.frames())
        self.assertEqual(self.content(), self.CONTENT)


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
                   CAN_SHIM_SNDBUF=str(sndbuf))
        self.proc = subprocess.Popen(
            [os.path.join(BUILD, "can2lan"), "-f", "-c", config_dir, "-u", str(self.ports["udp_in"]),
             "-t", str(self.ports["tcp"]), "-s", str(self.ports["tcp2"]), "-d", str(self.ports["udp_out"]),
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


class TestNativeStatusStreams(unittest.TestCase):
    def setUp(self):
        self.temp_dir = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp_dir.cleanup)
        self.config_dir = os.path.join(self.temp_dir.name, "config")
        shutil.copytree(CONFIG_DIR, self.config_dir)

        with open(os.path.join(self.config_dir, "lokomotive.cs2"), encoding="utf-8") as file:
            loco_config = file.read()
        uid_match = re.search(r"(?m)^\s*\.uid=(\S+)", loco_config)
        name_match = re.search(r"(?m)^\s*\.name=(.*)$", loco_config)
        self.assertIsNotNone(uid_match)
        self.assertIsNotNone(name_match)
        self.loco_uid = int(uid_match.group(1), 0)
        self.loco_name = name_match.group(1)

        self._write_status("lokomotive.sr2", (
            "[lokstatus]\nversion\n .minor=1\n"
            f"lokomotive\n .name={self.loco_name}\n .velocity=321\n .richtung=2\n"
            "funktionen\n ..nr=0\n ..wert=1\n"
        ))
        self._write_status("magnetartikel.sr2", (
            "[magnetartikel]\nversion\n .minor=1\nartikel\n .id=2\n .stellung=2\n"
        ))
        self._write_status("gleisbild.sr2", (
            "[gleisbild]\nversion\n .minor=1\nelement\n .id=0x105\n .zustand=1\n"
            "element\n .id=0x107\n"
        ))
        self._write_status("fahrstrassen.sr2", (
            "[fahrstrassen]\nversion\n .minor=1\nfahrstrasse\n .id=5\n .on=1\n"
        ))

        self.gw = Gateway(self, config_dir=self.config_dir)
        start = self.gw.bus_recv()
        self.assertEqual(start[0] & 0x1FFFFFFF if start else None, 0x00000301)

    def _write_status(self, filename, content):
        with open(os.path.join(self.config_dir, filename), "w", encoding="utf-8") as file:
            file.write(content)

    def _send_can_response(self, canid, data, dlc):
        self.gw.bus_send(canid, data, dlc)
        self.assertEqual(
            self.gw.udp_recv(),
            frame_to_net(canid | CAN_EFF_FLAG, data, dlc),
        )

    def test_status_streams_load_sr2_and_follow_can_updates(self):
        loco_status = request_udp_config_content(self, self.gw, "lokstat")
        self.assertIn(
            f" .name={self.loco_name}\n .velocity=321\n .richtung=2\n"
            "funktionen\n ..nr=0\n ..wert=1\n".encode(),
            loco_status,
        )
        self.assertIn(
            b"artikel\n .id=2\n .stellung=2\n",
            request_udp_config_content(self, self.gw, "magstat"),
        )
        self.assertIn(
            b"element\n .id=261\n .zustand=1\n",
            request_udp_config_content(self, self.gw, "gbsstat"),
        )
        self.assertIn(
            b"fahrstrasse\n .id=5\n .on=1\n",
            request_udp_config_content(self, self.gw, "fsstat"),
        )

        self._send_can_response(
            0x000B0000, self.loco_uid.to_bytes(4, "big") + b"\x01", 5)
        self._send_can_response(
            0x00090000, self.loco_uid.to_bytes(4, "big") + (768).to_bytes(2, "big"), 6)
        self._send_can_response(
            0x000D0000, self.loco_uid.to_bytes(4, "big") + b"\x00\x01", 6)
        self._send_can_response(
            0x00170000, (2).to_bytes(4, "big") + b"\x03\x01", 6)
        self._send_can_response(
            0x003B0000,
            (0x01000065).to_bytes(4, "big") + b"\x00\x01\x00\x00",
            8,
        )

        updated_loco = request_udp_config_content(self, self.gw, "lokstat")
        self.assertIn(b" .velocity=768\n .richtung=1\n", updated_loco)
        self.assertIn(b"funktionen\n ..nr=0\n ..wert=1\n", updated_loco)
        self.assertIn(
            b"artikel\n .id=2\n .stellung=3\n",
            request_udp_config_content(self, self.gw, "magstat"),
        )
        self.assertIn(
            b"element\n .id=261\n .zustand=3\n",
            request_udp_config_content(self, self.gw, "gbsstat"),
        )

    def test_can_status_request_replies_over_can_udp_and_tcp(self):
        client = self.gw.connect()
        request = bytes([0x00, 0x40, 0x12, 0x34, 0x08]) + b"lokstat\0"
        request_can_id = 0x00401234
        self.gw.bus_send(request_can_id, request[5:], 8)
        ack = bytes([0x00, 0x41, 0x12, 0x34, 0x08]) + request[5:]
        udp_prefix = []
        while True:
            frame = self.gw.udp_recv()
            if frame[1] == 0x42:
                udp_header = frame
                break
            udp_prefix.append(frame)
            self.assertIn(frame, (request, ack))
        tcp_prefix = []
        while True:
            frame = recv_exact(client, 13)
            if frame[1] == 0x42:
                tcp_header = frame
                break
            tcp_prefix.append(frame)
            self.assertIn(frame, (request, ack))
        self.assertIn(ack, udp_prefix)
        self.assertIn(ack, tcp_prefix)
        self.assertEqual(self.gw.bus_recv(), frame_to_can(ack))

        content = receive_udp_config_content(
            self, self.gw, udp_header, ignored=(request, ack))
        stream_frames = model_config_stream(content, request_can_id)
        tcp_stream = [tcp_header]
        while len(tcp_stream) < len(stream_frames):
            frame = recv_exact(client, 13)
            if frame[1] == 0x42 and frame[4] == 8:
                tcp_stream.append(frame)
            else:
                self.assertIn(frame, (request, ack))
        self.assertEqual(tcp_stream, stream_frames)

        can_header = self.gw.bus_recv()
        self.assertEqual(can_header[0] & 0x1FFFFFFF, 0x00421234)
        self.assertEqual(can_header[1], 6)
        stream_length = int.from_bytes(can_header[2][:4], "big")
        can_stream = [can_header]
        for _ in range((stream_length + 7) // 8):
            can_frame = self.gw.bus_recv()
            self.assertEqual(can_frame[0] & 0x1FFFFFFF, 0x00421234)
            self.assertEqual(can_frame[1], 8)
            can_stream.append(can_frame)
        self.assertEqual(
            [frame[2] for frame in can_stream],
            [frame[5:13] for frame in stream_frames],
        )


class TestNativeEmptyStatusStreams(unittest.TestCase):
    def test_missing_status_file_does_not_discard_other_status_files(self):
        temp_dir = tempfile.TemporaryDirectory()
        self.addCleanup(temp_dir.cleanup)
        config_dir = os.path.join(temp_dir.name, "config")
        shutil.copytree(CONFIG_DIR, config_dir)
        os.unlink(os.path.join(config_dir, "gleisbild.sr2"))
        with open(os.path.join(config_dir, "magnetartikel.sr2"), "w", encoding="utf-8") as file:
            file.write("[magnetartikel]\nartikel\n .id=2\n .stellung=3\n")

        gw = Gateway(self, config_dir=config_dir)
        start = gw.bus_recv()
        self.assertEqual(start[0] & 0x1FFFFFFF if start else None, 0x00000301)
        self.assertIn(b"artikel\n .id=2\n .stellung=3\n",
                      request_udp_config_content(self, gw, "magstat"))
        self.assertEqual(request_udp_config_content(self, gw, "gbsstat"),
                         b"[gleisbild]\nversion\n .major=0\n .minor=1\n")

    def test_missing_and_empty_files_initialize_state_and_accept_can_updates(self):
        for missing in (True, False):
            with self.subTest(missing=missing):
                temp_dir = tempfile.TemporaryDirectory()
                self.addCleanup(temp_dir.cleanup)
                config_dir = os.path.join(temp_dir.name, "config")
                shutil.copytree(CONFIG_DIR, config_dir)
                for filename in ("lokomotive.sr2", "magnetartikel.sr2",
                                 "gleisbild.sr2", "fahrstrassen.sr2"):
                    path = os.path.join(config_dir, filename)
                    if missing:
                        os.unlink(path)
                    else:
                        with open(path, "w", encoding="utf-8"):
                            pass

                with open(os.path.join(config_dir, "lokomotive.cs2"), encoding="utf-8") as file:
                    loco_config = file.read()
                uid = int(re.search(r"(?m)^\s*\.uid=(\S+)", loco_config).group(1), 0)
                name = re.search(r"(?m)^\s*\.name=(.*)$", loco_config).group(1)

                gw = Gateway(self, config_dir=config_dir)
                start = gw.bus_recv()
                self.assertEqual(start[0] & 0x1FFFFFFF if start else None, 0x00000301)
                self.assertIn(f"lokomotive\n .name={name}\n".encode(),
                              request_udp_config_content(self, gw, "lokstat"))
                for request, section in (("magstat", "magnetartikel"),
                                         ("gbsstat", "gleisbild"),
                                         ("fsstat", "fahrstrassen")):
                    self.assertEqual(
                        request_udp_config_content(self, gw, request),
                        f"[{section}]\nversion\n .major=0\n .minor=1\n".encode(),
                    )

                for canid, data, dlc in (
                    (0x00090000, uid.to_bytes(4, "big") + (768).to_bytes(2, "big"), 6),
                    (0x00170000, (2).to_bytes(4, "big") + b"\x03\x01", 6),
                    (0x003B0000, (0x01000065).to_bytes(4, "big") + b"\x00\x01\x00\x00", 8),
                ):
                    gw.bus_send(canid, data, dlc)
                    self.assertEqual(gw.udp_recv(), frame_to_net(canid | CAN_EFF_FLAG, data, dlc))

                self.assertIn(b" .velocity=768\n",
                              request_udp_config_content(self, gw, "lokstat"))
                self.assertIn(b"artikel\n .id=2\n .stellung=3\n",
                              request_udp_config_content(self, gw, "magstat"))
                track_status = request_udp_config_content(self, gw, "gbsstat")
                self.assertIn(b"element\n .id=261\n .zustand=3\n", track_status)
                self.assertIn(b"element\n .id=263\n .zustand=1\n", track_status)


class TestNativeLargeStatusStream(unittest.TestCase):
    def test_status_stream_larger_than_legacy_compression_buffer(self):
        temp_dir = tempfile.TemporaryDirectory()
        self.addCleanup(temp_dir.cleanup)
        config_dir = os.path.join(temp_dir.name, "config")
        shutil.copytree(CONFIG_DIR, config_dir)

        status = (
            "[magnetartikel]\nversion\n .minor=1\n"
            + "".join(
                f"artikel\n .id={i}\n .stellung={i % 4}\n"
                for i in range(16000)
            )
        )
        with open(os.path.join(config_dir, "magnetartikel.sr2"), "w", encoding="utf-8") as file:
            file.write(status)

        gw = Gateway(self, config_dir=config_dir)
        start = gw.bus_recv()
        self.assertEqual(start[0] & 0x1FFFFFFF if start else None, 0x00000301)

        client = gw.connect()
        request = bytes([0x00, 0x40, 0x12, 0x34, 0x08]) + b"magstat\0"
        client.sendall(request)
        ack = recv_exact(client, 13)
        self.assertEqual(ack, bytes([0x00, 0x41]) + request[2:])
        self.assertEqual(gw.bus_recv(), frame_to_can(request))
        header = recv_exact(client, 13)
        self.assertEqual(header[:2], b"\x00\x42")
        stream_length = int.from_bytes(header[5:9], "big")
        self.assertGreater(stream_length, 0x8000)
        padded_length = (stream_length + 7) & ~7
        stream = bytearray()
        while len(stream) < padded_length:
            frame = recv_exact(client, 13)
            self.assertEqual(frame[4], 8)
            stream.extend(frame[5:13])
        content = zlib.decompress(stream[4:stream_length])
        self.assertEqual(content.count(b"artikel\n"), 16000)


class TestNativeGateway(unittest.TestCase):
    """The complete can2lan binary: UDP/TCP <-> (simulated) CAN bus."""

    def setUp(self):
        self.gw = Gateway(self)
        # master mode: the gateway starts the 60113 box (enable all loco protocols)
        start = self.gw.bus_recv()
        self.assertEqual(start[0] & 0x1FFFFFFF if start else None, 0x00000301)

    # ---- UDP -> CAN
    def test_udp_frame_reaches_the_bus(self):
        client = self.gw.connect()
        packet = frame_to_net(0x00473211 | CAN_EFF_FLAG, b"\x43\x53\x32\x08\x0b", 5)
        self.gw.udp_send(packet)
        self.assertEqual(self.gw.bus_recv(), frame_to_can(packet))
        client.settimeout(0.2)
        with self.assertRaises(socket.timeout):
            client.recv(1)

    def test_udp_burst_is_paced_without_loss(self):
        count = 40
        start = time.monotonic()
        for i in range(count):
            self.gw.udp_send(seq_frame(i))
        got = [self.gw.bus_recv() for _ in range(count)]
        elapsed = time.monotonic() - start
        self.assertEqual([f[2][:2] if f else None for f in got], [struct.pack(">H", i) for i in range(count)])
        self.assertGreater(elapsed, (count - 1) * 0.0095, "the 10 ms pacing between CAN frames is kept")
        self.assertLess(elapsed, 3.0)

    def test_malformed_udp_packets_are_ignored(self):
        client = self.gw.connect()
        self.gw.udp_send(b"")
        self.gw.udp_send(bytes(12))
        self.gw.udp_send(bytes(14))
        self.assertIsNone(self.gw.bus_recv(0.3))
        self.assertIsNone(self.gw.udp_recv(0.2))
        client.settimeout(0.2)
        with self.assertRaises(socket.timeout):
            client.recv(1)
        self.gw.udp_send(seq_frame(1))
        self.assertIsNotNone(self.gw.bus_recv())

    def test_network_frame_boundaries_to_can(self):
        client = self.gw.connect()
        for canid, data in ((0, b""), (0x1FFFFFFF, bytes(range(8))),
                            (0xFFFFFFFF, bytes(range(8)))):
            packet = canid.to_bytes(4, "big") + bytes([len(data)]) + data.ljust(8, b"\0")
            for source in ("udp", "tcp"):
                with self.subTest(canid=canid, source=source):
                    if source == "udp":
                        self.gw.udp_send(packet)
                    else:
                        client.sendall(packet)
                    self.assertEqual(self.gw.bus_recv(), ((canid & 0x1FFFFFFF) | CAN_EFF_FLAG, len(data),
                                                          data.ljust(8, b"\0")))
        self.assertIsNone(self.gw.udp_recv(0.2))
        client.settimeout(0.2)
        with self.assertRaises(socket.timeout):
            client.recv(1)

    def test_s88_event_uses_the_regular_udp_to_can_path(self):
        client = self.gw.connect()
        packet = frame_to_net(0x00230001 | CAN_EFF_FLAG, bytes(range(8)), 8)
        self.gw.udp_send(packet)
        self.assertEqual(self.gw.bus_recv(), frame_to_can(packet))
        self.assertIsNone(self.gw.udp_recv(0.3))
        client.settimeout(0.1)
        with self.assertRaises(socket.timeout):
            client.recv(1)

    def test_tcp_connect_does_not_send_embedded_ping(self):
        client = self.gw.connect()
        client.settimeout(0.1)
        with self.assertRaises(socket.timeout):
            client.recv(1)

    def test_secondary_tcp_ascii_command_is_handled(self):
        client = self.gw.connect_ascii()
        client.sendall(b"get loco list;")
        client.settimeout(3)
        response = bytearray()
        while not response.endswith(b"\n"):
            response.extend(client.recv(4096))
        self.assertTrue(response.startswith(b"get loco listok;"))
        self.assertIn(b"111 088-1 DB AG;", response)

    # ---- TCP -> CAN
    def test_tcp_frame_reaches_the_bus(self):
        client = self.gw.connect()
        client.sendall(seq_frame(5))
        self.assertEqual(self.gw.bus_recv(), frame_to_can(seq_frame(5)))
        self.assertIsNone(self.gw.udp_recv(0.3), "TCP frames must not be forwarded to UDP")

    def test_fragmented_tcp_frame_is_reassembled(self):
        client = self.gw.connect()
        frame = seq_frame(9)
        for part in (frame[:5], frame[5:8], frame[8:]):
            client.sendall(part)
            time.sleep(0.05)
        self.assertEqual(self.gw.bus_recv(), frame_to_can(frame))
        self.assertIsNone(self.gw.bus_recv(0.3), "exactly one frame")

    def test_incomplete_tcp_frame_is_discarded_on_disconnect(self):
        client = self.gw.connect()
        client.sendall(seq_frame(8)[:12])
        client.close()
        self.assertIsNone(self.gw.bus_recv(0.3))
        replacement = self.gw.connect()
        replacement.sendall(seq_frame(9))
        self.assertEqual(self.gw.bus_recv(), frame_to_can(seq_frame(9)))
        self.assertIsNone(self.gw.bus_recv(0.2))
        self.assertIsNone(self.gw.udp_recv(0.2))

    def test_combined_tcp_frames_all_arrive_in_order(self):
        client = self.gw.connect()
        client.sendall(b"".join(seq_frame(i) for i in range(10)))
        got = [self.gw.bus_recv() for _ in range(10)]
        self.assertEqual([f[2][:2] for f in got], [struct.pack(">H", i) for i in range(10)])

    def test_tcp_burst_larger_than_the_queue_loses_nothing(self):
        # 300 frames > CAN_TX_QUEUE_LEN: the gateway must stop reading, not drop
        client = self.gw.connect()
        count = 300
        client.sendall(b"".join(seq_frame(i) for i in range(count)))
        got = [self.gw.bus_recv() for _ in range(count)]
        self.assertEqual([f[2][:2] if f else None for f in got], [struct.pack(">H", i) for i in range(count)])

    def test_unaligned_tcp_stream_keeps_every_frame(self):
        client = self.gw.connect()
        data = b"".join(seq_frame(i) for i in range(30))
        for pos in range(0, len(data), 7):    # 7 byte chunks never match the frame size
            client.sendall(data[pos:pos + 7])
        got = [self.gw.bus_recv() for _ in range(30)]
        self.assertEqual([f[2][:2] if f else None for f in got], [struct.pack(">H", i) for i in range(30)])

    # ---- CAN -> UDP / TCP
    def test_can_frame_reaches_udp_and_all_tcp_clients(self):
        clients = [self.gw.connect(), self.gw.connect(), self.gw.connect()]
        self.gw.bus_send(0x00473211, b"\x43\x53\x32\x08\x0b")
        expected = frame_to_net(0x00473211 | CAN_EFF_FLAG, b"\x43\x53\x32\x08\x0b", 5)
        self.assertEqual(self.gw.udp_recv(), expected)
        for client in clients:
            self.assertEqual(recv_exact(client, 13), expected)

    def test_can_frame_boundaries_reach_udp_and_tcp(self):
        client = self.gw.connect()
        for canid, data in ((0, b""), (0x1FFFFFFF, bytes(range(8)))):
            with self.subTest(canid=canid):
                self.gw.bus_send(canid, data)
                expected = canid.to_bytes(4, "big") + bytes([len(data)]) + data.ljust(8, b"\0")
                self.assertEqual(self.gw.udp_recv(), expected)
                self.assertEqual(recv_exact(client, 13), expected)

    def test_can_burst_reaches_every_client_in_order(self):
        clients = [self.gw.connect(), self.gw.connect()]
        count = 2000
        for i in range(count):
            self.gw.bus_send(0x00080300, struct.pack(">H", i))
        for client in clients:
            frames = split_frames(recv_exact(client, count * 13, timeout=10))
            self.assertEqual([seq_of(f) for f in frames], list(range(count)))

    def test_non_extended_can_frames_are_ignored(self):
        client = self.gw.connect()
        self.gw.bus.send(CAN_FRAME.pack(0x123, 1, bytes(8)))      # standard frame
        self.assertIsNone(self.gw.udp_recv(0.2))
        client.settimeout(0.2)
        with self.assertRaises(socket.timeout):
            client.recv(1)
        self.gw.bus_send(0x00080300, struct.pack(">H", 1))
        self.assertEqual(seq_of(recv_exact(client, 13)), 1)
        self.assertEqual(self.gw.udp_recv(), seq_frame(1))

    def test_config_stream_frames_forwarded_in_all_gateway_directions(self):
        client = self.gw.connect()
        frames = model_config_stream(b"[lokomotive]\n .name=Test\n", 0x00421234)
        for frame in frames:
            canid = int.from_bytes(frame[:4], "big")
            self.gw.bus_send(canid, frame[5:13], dlc=frame[4])
        self.assertEqual([self.gw.udp_recv() for _ in frames], frames)
        self.assertEqual(split_frames(recv_exact(client, len(frames) * 13)), frames)

        for frame in frames:
            self.gw.udp_send(frame)
        self.assertEqual([self.gw.bus_recv() for _ in frames], [frame_to_can(f) for f in frames])
        client.sendall(b"".join(frames))
        self.assertEqual([self.gw.bus_recv() for _ in frames], [frame_to_can(f) for f in frames])
        self.assertIsNone(self.gw.udp_recv(0.2))
        client.settimeout(0.2)
        with self.assertRaises(socket.timeout):
            client.recv(1)

    def test_malformed_stream_frame_is_forwarded_without_cross_network_bridge(self):
        client = self.gw.connect()
        bad = bytes([0x00, 0x42, 0x12, 0x34, 0x05]) + b"bad!!\0\0\0"
        self.gw.udp_send(bad)
        self.assertEqual(self.gw.bus_recv(), frame_to_can(bad))
        client.sendall(bad)
        self.assertEqual(self.gw.bus_recv(), frame_to_can(bad))
        self.gw.bus_send(0x00421234, bad[5:13], dlc=5)
        self.assertEqual(self.gw.udp_recv(), bad)
        self.assertEqual(recv_exact(client, 13), bad)
        self.assertIsNone(self.gw.udp_recv(0.2))
        client.settimeout(0.2)
        with self.assertRaises(socket.timeout):
            client.recv(1)

    # ---- slow and broken clients
    def test_stuck_client_does_not_stall_the_gateway(self):
        stuck = self.gw.connect(rcvbuf=2048)                       # never reads again
        good = self.gw.connect()
        count = 20000                                              # 260 KB: more than socket + queue of a stuck client
        received = bytearray()
        latency = None
        start = time.monotonic()
        good.setblocking(False)
        for i in range(count):
            self.gw.bus_send(0x00080300, struct.pack(">H", i & 0xFFFF))
            if i % 200 == 0:
                try:
                    received += good.recv(1 << 20)
                except BlockingIOError:
                    pass
            if i == count // 2:
                probe = time.monotonic()
                self.gw.udp_send(seq_frame(60000))
                self.assertIsNotNone(self.gw.bus_recv(2.0), "UDP -> CAN works while a client is stuck")
                latency = time.monotonic() - probe
        deadline = time.monotonic() + 10
        good.setblocking(True)
        while len(received) < count * 13 and time.monotonic() < deadline:
            good.settimeout(max(deadline - time.monotonic(), 0.1))
            received += good.recv(1 << 20)
        self.assertLess(latency, 1.0, "main loop must not block on the stuck client")
        self.assertLess(time.monotonic() - start, 30)
        frames = split_frames(bytes(received))
        self.assertEqual([seq_of(f) for f in frames], [i & 0xFFFF for i in range(count)])
        # the stuck client is closed by the gateway once its queue is full
        stuck.settimeout(5)
        closed = False
        try:
            while stuck.recv(1 << 16):
                pass
            closed = True
        except ConnectionError:
            closed = True
        except socket.timeout:
            pass
        self.assertTrue(closed, "stuck client must be disconnected\n" + self.gw.output())
        self.assertTrue(self.gw.alive())

    def test_reset_connection_does_not_kill_the_gateway(self):
        victim = self.gw.connect()
        good = self.gw.connect()
        victim.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
        victim.close()                                             # RST
        for i in range(200):
            self.gw.bus_send(0x00080300, struct.pack(">H", i))
            time.sleep(0.001)
        frames = split_frames(recv_exact(good, 200 * 13))
        self.assertEqual([seq_of(f) for f in frames], list(range(200)))
        self.assertTrue(self.gw.alive())

    def test_new_clients_are_accepted_after_clients_left(self):
        for _ in range(5):
            client = self.gw.connect()
            client.close()
            time.sleep(0.05)
        client = self.gw.connect()
        self.gw.bus_send(0x00080300, struct.pack(">H", 3))
        self.assertEqual(seq_of(recv_exact(client, 13)), 3)

    # ---- config data
    def test_udp_config_requests_are_answered_as_datagrams(self):
        client = self.gw.connect()
        for name, filename in ((b"loks", "lokomotive.cs2"),
                               (b"mags", "magnetartikel.cs2"),
                               (b"gbs", "gleisbild.cs2"),
                               (b"gbs-0", "gleisbilder/karben.cs2"),
                               (b"fs", "fahrstrassen.cs2"),
                               (b"lokstat", "lokomotive.sr2"),
                               (b"magstat", "magnetartikel.sr2"),
                               (b"gbsstat", "gleisbild.sr2"),
                               (b"fsstat", "fahrstrassen.sr2")):
            with self.subTest(name=name):
                request = bytes([0x00, 0x40, 0x12, 0x34, 0x08]) + name.ljust(8, b"\0")
                if filename.endswith(".sr2"):
                    content = request_udp_config_content(self, self.gw, name.decode())
                    section = {
                        b"lokstat": b"[lokstatus]\n",
                        b"magstat": b"[magnetartikel]\n",
                        b"gbsstat": b"[gleisbild]\n",
                        b"fsstat": b"[fahrstrassen]\n",
                    }[name]
                    self.assertTrue(content.startswith(section), content[:80])
                else:
                    with open(os.path.join(CONFIG_DIR, filename), "rb") as fp:
                        expected = model_config_stream(fp.read(), 0x00401234)
                    self.gw.udp_send(request)
                    self.assertEqual(self.gw.udp_recv(), bytes([0x00, 0x41]) + request[2:])
                    self.assertEqual([self.gw.udp_recv() for _ in expected], expected)
                    self.assertEqual(self.gw.bus_recv(), frame_to_can(request))
        self.assertIsNone(self.gw.bus_recv(0.2))
        self.assertIsNone(self.gw.udp_recv(0.2))
        client.settimeout(0.2)
        with self.assertRaises(socket.timeout):
            client.recv(1)

    def test_udp_unknown_config_request_has_no_stream(self):
        request = bytes([0x00, 0x40, 0x12, 0x34, 0x08]) + b"unknown\0"
        self.gw.udp_send(request)
        self.assertEqual(self.gw.udp_recv(), bytes([0x00, 0x41]) + request[2:])
        self.assertEqual(self.gw.bus_recv(), frame_to_can(request))
        self.assertIsNone(self.gw.udp_recv(0.2))

    def test_udp_config_request_with_invalid_dlc_is_not_answered(self):
        request = bytes([0x00, 0x40, 0x12, 0x34, 0x07]) + b"loks\0\0\0\0"
        self.gw.udp_send(request)
        self.assertEqual(self.gw.bus_recv(), frame_to_can(request))
        self.assertIsNone(self.gw.udp_recv(0.2))

    def test_invalid_config_request_dlc_is_not_answered(self):
        client = self.gw.connect()
        for canid in (0x00401234, 0x0040AF7E):
            for dlc in (0, 7, 9, 255):
                with self.subTest(canid=canid, dlc=dlc):
                    request = canid.to_bytes(4, "big") + bytes([dlc]) + b"loks\0\0\0\0"
                    client.sendall(request)
                    self.assertEqual(self.gw.bus_recv(), frame_to_can(request))
                    self.gw.udp_send(request)
                    self.assertEqual(self.gw.bus_recv(), frame_to_can(request))
        self.assertIsNone(self.gw.udp_recv(0.2))
        client.settimeout(0.2)
        with self.assertRaises(socket.timeout):
            client.recv(1)

    def test_tcp_track_page_request_is_answered_with_a_stream(self):
        client = self.gw.connect()
        request = bytes([0x00, 0x40, 0x12, 0x34, 0x08]) + b"gbs-0\0\0\0"
        client.sendall(request)
        self.assertEqual(recv_exact(client, 13), bytes([0x00, 0x41]) + request[2:])
        with open(os.path.join(CONFIG_DIR, "gleisbilder", "karben.cs2"), "rb") as fp:
            expected = model_config_stream(fp.read(), 0x00401234)
        self.assertEqual(split_frames(recv_exact(client, len(expected) * 13)), expected)
        self.assertEqual(self.gw.udp_recv(), bytes([0x00, 0x41]) + request[2:])
        self.assertEqual([self.gw.udp_recv() for _ in expected], expected)

    def test_config_request_is_answered_with_a_stream(self):
        client = self.gw.connect()
        other_client = self.gw.connect()
        request = bytes([0x00, 0x40, 0x12, 0x34, 0x08]) + b"loks\0\0\0\0"
        client.sendall(request)
        ack = recv_exact(client, 13)
        self.assertEqual(ack, bytes([0x00, 0x41, 0x12, 0x34, 0x08]) + b"loks\0\0\0\0", "ack has the response bit set")
        with open(os.path.join(CONFIG_DIR, "lokomotive.cs2"), "rb") as fp:
            content = fp.read()
        expected = model_config_stream(content, 0x00401234)
        got = split_frames(recv_exact(client, len(expected) * 13, timeout=10))
        self.assertEqual(got, expected)
        self.assertEqual(self.gw.bus_recv(), frame_to_can(request))
        self.assertEqual(self.gw.udp_recv(), ack)
        self.assertEqual([self.gw.udp_recv() for _ in expected], expected)
        self.assertIsNone(self.gw.udp_recv(0.2))
        self.assertIsNone(self.gw.bus_recv(0.2))
        other_client.settimeout(0.2)
        with self.assertRaises(socket.timeout):
            other_client.recv(1)

    def test_tcp_unknown_config_request_is_forwarded_unchanged(self):
        client = self.gw.connect()
        request = bytes([0x00, 0x40, 0x12, 0x34, 0x08]) + b"unknown\0"
        client.sendall(request)
        self.assertEqual(recv_exact(client, 13), bytes([0x00, 0x41]) + request[2:])
        self.assertEqual(self.gw.bus_recv(), frame_to_can(request))
        self.assertEqual(self.gw.udp_recv(), bytes([0x00, 0x41]) + request[2:])
        self.assertIsNone(self.gw.udp_recv(0.2))

    def test_tcp_copy_request_is_forwarded_unchanged(self):
        client = self.gw.connect()
        request = bytes([0x00, 0x40, 0xAF, 0x7E, 0x08]) + b"1234\0\0\0\0"
        client.sendall(request)
        self.assertEqual(recv_exact(client, 13),
                         bytes([0x00, 0x41, 0xAF, 0x7E, 0x04]) + b"copy\0\0\0\0")
        self.assertEqual(self.gw.bus_recv(), frame_to_can(request))
        self.assertEqual(self.gw.udp_recv(),
                         bytes([0x00, 0x41, 0xAF, 0x7E, 0x04]) + b"copy\0\0\0\0")
        self.assertIsNone(self.gw.udp_recv(0.2))

    def test_invalid_page_request_is_survived(self):
        client = self.gw.connect()
        for name in (b"gbs-99", b"gbs-64", b"gbs--1", b"gbs-"):
            client.sendall(bytes([0x00, 0x40, 0x12, 0x34, 0x08]) + name.ljust(8, b"\0"))
            self.assertEqual(recv_exact(client, 13)[1], 0x41)
        self.assertTrue(self.gw.alive())

    def test_stream_to_a_stuck_client_does_not_block_others(self):
        stuck = self.gw.connect(rcvbuf=2048)
        good = self.gw.connect()
        request = bytes([0x00, 0x40, 0x12, 0x34, 0x08]) + b"loks\0\0\0\0"
        with open(os.path.join(CONFIG_DIR, "lokomotive.cs2"), "rb") as fp:
            expected = model_config_stream(fp.read(), 0x00401234)
        for _ in range(10):                                        # the stuck client keeps asking, never reads
            stuck.sendall(request)
        start = time.monotonic()
        good.sendall(request)
        recv_exact(good, 13)
        got = split_frames(recv_exact(good, len(expected) * 13, timeout=10))
        self.assertEqual(got, expected)
        self.assertLess(time.monotonic() - start, 5.0)
        self.assertTrue(self.gw.alive())

    # ---- master mode (default): periodic CAN member ping
    def test_master_answers_can_ping_and_forwards_network_pings(self):
        client = self.gw.connect()
        request = bytes.fromhex("0030bf0b00") + bytes(8)
        self.gw.bus_send(0x0030bf0b, b"")
        self.assertEqual(self.gw.bus_recv(), frame_to_can(M_MASTER_PING_ANSWER))
        self.assertEqual(self.gw.udp_recv(), M_MASTER_PING_ANSWER)
        self.assertEqual(self.gw.udp_recv(), request)
        self.assertEqual(recv_exact(client, 26), M_MASTER_PING_ANSWER + request)
        self.assertIsNone(self.gw.bus_recv(0.2))

        self.gw.udp_send(request)
        self.assertEqual(self.gw.bus_recv(), frame_to_can(request))
        self.assertIsNone(self.gw.udp_recv(0.2))

        client.sendall(request)
        self.assertEqual(self.gw.bus_recv(), frame_to_can(request))
        self.assertIsNone(self.gw.udp_recv(0.2))
        client.settimeout(0.2)
        with self.assertRaises(socket.timeout):
            client.recv(1)

    def test_master_does_not_answer_nonempty_can_ping(self):
        client = self.gw.connect()
        request = bytes.fromhex("0030bf0b01") + b"\x01" + bytes(7)
        self.gw.bus_send(0x0030bf0b, b"\x01")
        self.assertEqual(self.gw.udp_recv(), request)
        self.assertEqual(recv_exact(client, 13), request)
        self.assertIsNone(self.gw.bus_recv(0.2))
        self.assertIsNone(self.gw.udp_recv(0.2))

    def test_master_does_not_reply_to_udp_ping_answer(self):
        answer = bytes.fromhex("0031634a08010203040402eeee")
        self.gw.udp_send(answer)
        self.assertEqual(self.gw.bus_recv(), frame_to_can(answer))
        self.assertIsNone(self.gw.udp_recv(0.2))

    def test_master_sends_periodic_can_ping(self):
        clients = [self.gw.connect(), self.gw.connect()]
        bootloader = self.gw.bus_recv(PING_TIME + 2.0)
        self.assertIsNotNone(bootloader, "no periodic CAN member ping within %d s" % (PING_TIME + 2))
        self.assertEqual(bootloader, frame_to_can(M_BOOTLOADER_CAN_BOUND))
        self.assertEqual(self.gw.bus_recv(), frame_to_can(M_SOFTWARE_VERSION_REQUEST_MEMBER_PING))
        self.assertEqual(self.gw.udp_recv(), M_BOOTLOADER_CAN_BOUND)
        self.assertEqual(self.gw.udp_recv(), M_SOFTWARE_VERSION_REQUEST_MEMBER_PING)
        for client in clients:
            self.assertEqual(split_frames(recv_exact(client, 26)),
                             [M_BOOTLOADER_CAN_BOUND, M_SOFTWARE_VERSION_REQUEST_MEMBER_PING])
        self.assertIsNone(self.gw.udp_recv(0.2))

    def test_master_ping_timer_runs_during_continuous_udp_activity(self):
        client = self.gw.connect()
        start = time.monotonic()
        ping_times = []
        deadline = start + 2 * PING_TIME + 2
        while len(ping_times) < 2 and time.monotonic() < deadline:
            self.gw.udp_send(b"\x00")
            frame = self.gw.bus_recv(0.02)
            if frame is not None:
                self.assertEqual(frame, frame_to_can(M_BOOTLOADER_CAN_BOUND))
                ping_times.append(time.monotonic())
                self.assertEqual(self.gw.bus_recv(), frame_to_can(M_SOFTWARE_VERSION_REQUEST_MEMBER_PING))
                self.assertEqual(self.gw.udp_recv(), M_BOOTLOADER_CAN_BOUND)
                self.assertEqual(self.gw.udp_recv(), M_SOFTWARE_VERSION_REQUEST_MEMBER_PING)
                self.assertEqual(split_frames(recv_exact(client, 26)),
                                 [M_BOOTLOADER_CAN_BOUND, M_SOFTWARE_VERSION_REQUEST_MEMBER_PING])
        self.assertEqual(len(ping_times), 2, "periodic pings stopped during UDP activity")
        self.assertGreater(ping_times[0] - start, PING_TIME - 2)
        self.assertLess(ping_times[0] - start, PING_TIME + 2)
        self.assertGreater(ping_times[1] - ping_times[0], PING_TIME - 1)
        self.assertLess(ping_times[1] - ping_times[0], PING_TIME + 1)

    # ---- lifecycle
    def test_terminates_cleanly_on_sigterm(self):
        self.gw.connect()
        self.gw.proc.send_signal(signal.SIGTERM)
        self.assertEqual(self.gw.proc.wait(5), 0)

    def check_restart_with_connected_tcp_client(self, client):
        time.sleep(0.1)
        self.gw.proc.send_signal(signal.SIGTERM)
        self.assertEqual(self.gw.proc.wait(5), 0)
        client.settimeout(2)
        self.assertEqual(client.recv(1), b"")
        ports = self.gw.ports
        self.gw.stop()
        restarted = Gateway(self, ports=ports)
        restarted.connect()
        restarted.connect_ascii()

    def test_restart_with_connected_tcp_client(self):
        self.check_restart_with_connected_tcp_client(self.gw.connect())

    def test_restart_with_connected_secondary_tcp_client(self):
        self.check_restart_with_connected_tcp_client(self.gw.connect_ascii())


class TestNativeBroadcastGateway(unittest.TestCase):
    def test_can_config_change_sends_core_stream_to_all_tcp_clients(self):
        config_dir = tempfile.mkdtemp(prefix="can2lan-config-change-")
        self.addCleanup(shutil.rmtree, config_dir, True)
        shutil.copytree(CONFIG_DIR, config_dir, dirs_exist_ok=True)
        content = b"[config]\n.name=change\n"
        with open(os.path.join(config_dir, "mags"), "wb") as fp:
            fp.write(content)
        gw = Gateway(self, config_dir=config_dir)
        self.assertIsNotNone(gw.bus_recv())
        clients = [gw.connect(), gw.connect()]
        canid = 0x00434711
        data = b"mags\0\0\0\0"
        gw.bus_send(canid, data)
        expected = model_config_stream(content, canid, broadcast=True, fill=0x11)
        forwarded = frame_to_net(canid | CAN_EFF_FLAG, data, 8)
        self.assertEqual(gw.udp_recv(), forwarded)
        for client in clients:
            self.assertEqual(split_frames(recv_exact(client, (len(expected) + 1) * 13)),
                             expected + [forwarded])

    def test_core_copy_requests_next_config_after_stream(self):
        config_dir = tempfile.mkdtemp(prefix="can2lan-core-copy-")
        self.addCleanup(shutil.rmtree, config_dir, True)
        shutil.copytree(CONFIG_DIR, config_dir, dirs_exist_ok=True)
        gw = Gateway(self, args=("-k",), config_dir=config_dir)
        self.assertIsNotNone(gw.bus_recv())
        client = gw.connect()
        client.sendall(M_CAN_PING_ANSWER)
        self.assertEqual(recv_exact(client, 13), bytes.fromhex("0040af7e08") + b"loks\0\0\0\0")
        self.assertEqual(gw.bus_recv(), frame_to_can(M_CAN_PING_ANSWER))

        content = b"[lokomotive]\n .name=copied\n"
        frames = model_config_stream(content, 0x00420300)
        client.sendall(b"".join(frames))
        self.assertEqual(recv_exact(client, 13), bytes.fromhex("0040af7e08") + b"mags\0\0\0\0")
        self.assertEqual([gw.bus_recv() for _ in frames], [frame_to_can(f) for f in frames])
        with open(os.path.join(config_dir, "lokomotive.cs2"), "rb") as fp:
            self.assertEqual(fp.read(), content)
        self.assertIsNone(gw.udp_recv(0.2))

    def test_tcp_broadcast_with_sender_hash_is_reassembled(self):
        config_dir = tempfile.mkdtemp(prefix="can2lan-broadcast-")
        self.addCleanup(shutil.rmtree, config_dir, True)
        shutil.copytree(CONFIG_DIR, config_dir, dirs_exist_ok=True)
        gw = Gateway(self, config_dir=config_dir)
        self.assertIsNotNone(gw.bus_recv())
        client = gw.connect()
        for canid, content in ((0x00424711, b"[first]\n .name=one\n"),
                               (0x0042634A, b"[second]\n .name=two\n")):
            with self.subTest(canid=canid):
                frames = model_config_stream(content, canid, broadcast=True)
                client.sendall(b"".join(frames))
                self.assertEqual([gw.bus_recv() for _ in frames], [frame_to_can(f) for f in frames])
                path = os.path.join(config_dir, "broadcast_update.cs2")
                with open(path, "rb") as fp:
                    self.assertEqual(fp.read(), content)
        self.assertIsNone(gw.udp_recv(0.2))


class TestNativeMS2Registration(unittest.TestCase):
    VERSIONS = (b"langver", b"ldbver", b"mfxver", b"mfxbver",
                b"ms2ver", b"ms2xver", b"ms2yver", b"gb2ver")

    def setUp(self):
        self.gw = Gateway(self)
        self.assertEqual(self.gw.bus_recv(), frame_to_can(M_GLEISBOX_ALL_PROTO_ENABLE))
        self.clients = [self.gw.connect(), self.gw.connect()]

    def test_can_version_requests_are_forwarded_without_ack_or_stream(self):
        for name in self.VERSIONS + (b"ffffffff",):
            with self.subTest(name=name):
                data = name.ljust(8, b"\0")
                request = bytes.fromhex("0040bf0b08") + data
                self.gw.bus_send(0x0040bf0b, data)
                self.assertEqual(self.gw.udp_recv(), request)
                for client in self.clients:
                    self.assertEqual(recv_exact(client, 13), request)
        self.assertIsNone(self.gw.bus_recv(0.2))
        self.assertIsNone(self.gw.udp_recv(0.2))
        for client in self.clients:
            client.settimeout(0.2)
            with self.assertRaises(socket.timeout):
                client.recv(1)

    def test_network_version_requests_are_forwarded_to_can_without_ack(self):
        client = self.clients[0]
        for name in self.VERSIONS:
            with self.subTest(name=name):
                request = bytes.fromhex("0040bf0b08") + name.ljust(8, b"\0")
                self.gw.udp_send(request)
                self.assertEqual(self.gw.bus_recv(), frame_to_can(request))
                client.sendall(request)
                self.assertEqual(self.gw.bus_recv(), frame_to_can(request))
        self.assertIsNone(self.gw.udp_recv(0.2))
        for client in self.clients:
            client.settimeout(0.2)
            with self.assertRaises(socket.timeout):
                client.recv(1)


class TestNativeLocoNames(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.mkdtemp(prefix="can2lan-loknamen-")
        self.addCleanup(shutil.rmtree, self.dir, True)
        shutil.copytree(CONFIG_DIR, self.dir, dirs_exist_ok=True)

    def start_gateway(self, names, slave=False):
        with open(os.path.join(self.dir, "lokomotive.cs2"), "w") as fp:
            fp.write("[lokomotive]\n")
            for i, name in enumerate(names):
                fp.write("lokomotive\n .name=%s\n .uid=0x%x\n" % (name, 0x4000 + i))
        self.gw = Gateway(self, args=("-S",) if slave else (), config_dir=self.dir)
        if not slave:
            self.assertEqual(self.gw.bus_recv(), frame_to_can(M_GLEISBOX_ALL_PROTO_ENABLE))
        self.clients = [self.gw.connect(), self.gw.connect()]

    def send_can_request(self, canid, data):
        self.gw.bus_send(canid, data)
        request = canid.to_bytes(4, "big") + b"\x08" + data
        ack = bytearray(request)
        ack[1] |= 1
        self.assertEqual(self.gw.bus_recv(), frame_to_can(bytes(ack)))
        self.assertEqual(self.gw.udp_recv(), bytes(ack))
        self.assertEqual(self.gw.udp_recv(), request)
        for client in self.clients:
            self.assertEqual(recv_exact(client, 26), bytes(ack) + request)

    def check_range(self, names, first, count):
        canid = 0x00404711
        self.send_can_request(canid, b"loknamen")
        self.send_can_request(canid, ("%d %d" % (first, count)).encode().ljust(8, b"\0"))
        content = b"[lokomotive]\n"
        for index in range(first, min(first + count, len(names))):
            content += ("lok\n .nr=%d\n .name=%s\n" % (index, names[index])).encode()
        content += ("numloks\n .wert=%d\n" % len(names)).encode()
        padded = content.ljust((len(content) + 7) // 8 * 8, b"\0")
        header = (bytes.fromhex("0042471106") + len(content).to_bytes(4, "big")
                  + crc_ccitt(padded).to_bytes(2, "big") + b"\0\0")
        frames = [header] + [bytes.fromhex("0042471108") + padded[i:i + 8]
                             for i in range(0, len(padded), 8)]
        self.assertEqual([self.gw.bus_recv(5) for _ in frames], [frame_to_can(f) for f in frames])
        self.assertEqual([self.gw.udp_recv() for _ in frames], frames)
        for client in self.clients:
            self.assertEqual(split_frames(recv_exact(client, len(frames) * 13, timeout=10)), frames)

    def check_lokliste(self, names):
        canid = 0x00404711
        self.send_can_request(canid, b"lokliste")
        content = b"[lokliste]\n .dv=0\n"
        for index, name in enumerate(names):
            content += (" .idx=%d\n .llindex=%d\n .name=%s\n" %
                        (index, index, name)).encode()
        padded = content.ljust((len(content) + 7) // 8 * 8, b"\0")
        header = (bytes.fromhex("0042471107") + len(content).to_bytes(4, "big")
                  + crc_ccitt(padded).to_bytes(2, "big") + b"\0\0")
        frames = [header] + [bytes.fromhex("0042471108") + padded[i:i + 8]
                             for i in range(0, len(padded), 8)]
        self.assertEqual([self.gw.bus_recv(5) for _ in frames], [frame_to_can(f) for f in frames])
        self.assertEqual([self.gw.udp_recv() for _ in frames], frames)
        for client in self.clients:
            self.assertEqual(split_frames(recv_exact(client, len(frames) * 13, timeout=10)), frames)

    def test_requested_ranges_keep_file_order_and_total(self):
        names = ["Zug B", "Zug A", "Zug B"]
        self.start_gateway(names)
        self.check_range(names, 0, 2)
        self.check_range(names, 2, 5)
        self.check_range(names, 8, 2)

    def test_large_range_exceeds_can_queue_without_losing_frames(self):
        names = ["Lok %03d lange Bezeichnung" % i for i in range(100)]
        self.start_gateway(names)
        self.check_range(names, 0, 100)

    def test_lokliste_is_uncompressed_dlc_seven_and_omits_entry_crc(self):
        names = ["Zug B", "Zug A", "Zug B"]
        self.start_gateway(names)
        self.check_lokliste(names)

    def test_lokliste_over_40_entries_reaches_all_can_destinations(self):
        names = ["Lok %02d" % i for i in range(41)]
        self.start_gateway(names)
        self.check_lokliste(names)

    def test_lokliste_over_1024_entries_reaches_can_bus(self):
        names = ["L%04d" % i for i in range(1025)]
        self.start_gateway(names)
        self.send_can_request(0x00404711, b"lokliste")
        content = b"[lokliste]\n .dv=0\n" + b"".join(
            (" .idx=%d\n .llindex=%d\n .name=%s\n" % (i, i, name)).encode()
            for i, name in enumerate(names)
        )
        padded = content.ljust((len(content) + 7) // 8 * 8, b"\0")
        header = (bytes.fromhex("0042471107") + len(content).to_bytes(4, "big")
                  + crc_ccitt(padded).to_bytes(2, "big") + b"\0\0")
        frames = [header] + [bytes.fromhex("0042471108") + padded[i:i + 8]
                             for i in range(0, len(padded), 8)]
        periodic = (frame_to_can(M_BOOTLOADER_CAN_BOUND),
                    frame_to_can(M_SOFTWARE_VERSION_REQUEST_MEMBER_PING))
        for expected in frames:
            frame = self.gw.bus_recv(5)
            while frame in periodic:
                frame = self.gw.bus_recv(5)
            self.assertEqual(frame, frame_to_can(expected))

    def test_lokliste_contains_more_than_1024_entries(self):
        names = ["Lok %04d mit langer Beschreibung" % i for i in range(1025)]
        self.start_gateway(names)
        client = self.clients[0]
        request = bytes.fromhex("0040471108") + b"lokliste"
        client.sendall(request)
        self.assertEqual(self.gw.bus_recv(), frame_to_can(request))
        self.assertEqual(recv_exact(client, 13), bytes.fromhex("0041471108") + b"lokliste")

        header = recv_exact(client, 13)
        self.assertEqual(header[:5], bytes.fromhex("0042471107"))
        length = int.from_bytes(header[5:9], "big")
        padded_length = (length + 7) & ~7
        self.assertGreater(padded_length // 8 * 13, TCP_TX_QUEUE_MAX)
        frames = split_frames(recv_exact(client, padded_length // 8 * 13, timeout=15))
        self.assertTrue(all(frame[:5] == bytes.fromhex("0042471108") for frame in frames))
        payload = b"".join(frame[5:] for frame in frames)
        self.assertEqual(int.from_bytes(header[9:11], "big"), crc_ccitt(payload))
        expected = b"[lokliste]\n .dv=0\n" + b"".join(
            (" .idx=%d\n .llindex=%d\n .name=%s\n" % (i, i, name)).encode()
            for i, name in enumerate(names)
        )
        self.assertEqual(payload[:length], expected)
        self.assertEqual(payload[length:], b"\0" * (padded_length - length))

    def test_disconnected_tcp_client_does_not_leave_pending_name_request(self):
        self.start_gateway(["Zug A"])
        client = self.clients[0]
        request = bytes.fromhex("0040471108") + b"loknamen"
        client.sendall(request)
        self.assertEqual(recv_exact(client, 13), bytes.fromhex("0041471108") + b"loknamen")
        self.assertEqual(self.gw.bus_recv(), frame_to_can(request))
        client.close()

        marker = seq_frame(123)
        self.clients[1].sendall(marker)
        self.assertEqual(self.gw.bus_recv(), frame_to_can(marker))
        replacement = self.gw.connect()
        followup = bytes.fromhex("0040471108") + b"0 1\0\0\0\0\0"
        replacement.sendall(followup)
        self.assertEqual(self.gw.bus_recv(), frame_to_can(followup))
        self.assertEqual(recv_exact(replacement, 13), bytes.fromhex("0041471108") + followup[5:])
        replacement.settimeout(0.3)
        with self.assertRaises(socket.timeout):
            replacement.recv(1)

    def test_slave_does_not_answer_can_name_requests(self):
        names = ["Zug A", "Zug B"]
        self.start_gateway(names, slave=True)
        request = bytes.fromhex("0040471108") + b"loknamen"
        self.gw.bus_send(0x00404711, b"loknamen")
        self.assertEqual(self.gw.udp_recv(), request)
        for client in self.clients:
            self.assertEqual(recv_exact(client, 13), request)
        self.assertIsNone(self.gw.bus_recv(0.2))
        self.assertIsNone(self.gw.udp_recv(0.2))

    def test_slave_does_not_answer_can_loco_list_requests(self):
        self.start_gateway(["Zug A", "Zug B"], slave=True)
        request = bytes.fromhex("0040471108") + b"lokliste"
        self.gw.bus_send(0x00404711, b"lokliste")
        self.assertEqual(self.gw.udp_recv(), request)
        for client in self.clients:
            self.assertEqual(recv_exact(client, 13), request)
        self.assertIsNone(self.gw.bus_recv(0.2))
        self.assertIsNone(self.gw.udp_recv(0.2))

    def test_followup_from_another_hash_is_not_used(self):
        self.start_gateway(["Zug A", "Zug B"])
        self.send_can_request(0x00404711, b"loknamen")
        other = bytes.fromhex("0040634a08") + b"0 2\0\0\0\0\0"
        self.gw.bus_send(0x0040634A, b"0 2\0\0\0\0\0")
        self.assertEqual(self.gw.udp_recv(), other)
        for client in self.clients:
            self.assertEqual(recv_exact(client, 13), other)
        self.assertIsNone(self.gw.bus_recv(0.2))
        self.assertIsNone(self.gw.udp_recv(0.2))

    def test_invalid_followup_is_not_acknowledged(self):
        self.start_gateway(["Zug A"])
        self.send_can_request(0x00404711, b"loknamen")
        invalid = bytes.fromhex("0040471108") + b"0 x\0\0\0\0\0"
        self.gw.bus_send(0x00404711, invalid[5:])
        self.assertEqual(self.gw.udp_recv(), invalid)
        for client in self.clients:
            self.assertEqual(recv_exact(client, 13), invalid)
        self.assertIsNone(self.gw.bus_recv(0.2))
        self.assertIsNone(self.gw.udp_recv(0.2))

    def test_info_streams_use_startup_snapshot(self):
        loco = ("[lokomotive]\nlokomotive\n .name=lokliste Express\n .uid=0x4005\n"
                " .adresse=0x5\n .typ=mfx\n .mfxuid=0x1234\n .av=25\n"
                " .blocks=0 0 12 16 24 100 124 204 196\n"
                " .funktionen\n ..nr=0\n ..typ=43\n"
                " .funktionen\n ..nr=1\n"
                " .funktionen_2\n ..nr=16\n ..typ=12\n .mfxAdr\n"
                " ..target=2\n ..name=3\n ..addr=324\n ..xcel=178\n"
                " ..speedtable=179\n ..volume=301\n ..numfunc=16\n ..func=65\n")
        loco += ("lokomotive\n .name=260 417-1 DB\n .uid=0x4006\n .adresse=6\n .typ=mfx\n"
                " .blocks=0 0 12 16 64 176 124 312 300 0 0 0 0 0 0 0\n")
        loco += "".join(f" .funktionen\n ..nr={i}\n ..typ=1\n" for i in range(16))
        loco += (" .funktionen_2\n ..nr=16\n ..typ=12\n"
                "lokomotive\n .name=187 004-7\n .uid=0x4007\n .adresse=7\n .typ=mfx\n"
                " .blocks=0 0 12 16 24 100 124 204 196 0 0 0 0 0 0 0\n"
                " .funktionen\n ..nr=0\n ..typ=1\n"
                " .funktionen_2\n ..nr=16\n ..typ=12\n")
        magnets = ("[magnetartikel]\nartikel\n .id=1\n .name=Weiche 1\n"
                   " .typ=rechtsweiche\n .stellung=0\n .schaltzeit=200\n .dectyp=mm2\n"
                   "artikel\n .id=3\n .name=Weiche 3\n .typ=linksweiche\n"
                   " .schaltzeit=150\n .dectyp=dcc\n")
        with open(os.path.join(self.dir, "lokomotive.cs2"), "w") as fp:
            fp.write(loco)
        with open(os.path.join(self.dir, "magnetartikel.cs2"), "w") as fp:
            fp.write(magnets)
        self.gw = Gateway(self, config_dir=self.dir)
        self.assertEqual(self.gw.bus_recv(), frame_to_can(M_GLEISBOX_ALL_PROTO_ENABLE))
        self.clients = [self.gw.connect(), self.gw.connect()]
        with open(os.path.join(self.dir, "lokomotive.cs2"), "w") as fp:
            fp.write("[lokomotive]\n")
        with open(os.path.join(self.dir, "magnetartikel.cs2"), "w") as fp:
            fp.write("[magnetartikel]\n")

        def request(data, ack=False):
            wire = bytes.fromhex("0040bf0b08") + data
            self.gw.bus_send(0x0040bf0b, data)
            if ack:
                reply = bytes.fromhex("00414b0f08") + data
                self.assertEqual(self.gw.bus_recv(), frame_to_can(reply))
                self.assertEqual(self.gw.udp_recv(), reply)
                for client in self.clients:
                    self.assertEqual(recv_exact(client, 13), reply)
            self.assertEqual(self.gw.udp_recv(), wire)
            for client in self.clients:
                self.assertEqual(recv_exact(client, 13), wire)

        def stream():
            header = self.gw.udp_recv()
            self.assertEqual(header[:5], bytes.fromhex("0042bf0b06"))
            length = int.from_bytes(header[5:9], "big")
            frames = [header] + [self.gw.udp_recv() for _ in range((length + 7) // 8)]
            self.assertEqual([self.gw.bus_recv(5) for _ in frames],
                             [frame_to_can(frame) for frame in frames])
            for client in self.clients:
                self.assertEqual(split_frames(recv_exact(client, len(frames) * 13, timeout=10)), frames)
            payload = b"".join(frame[5:] for frame in frames[1:])
            self.assertEqual(int.from_bytes(header[9:11], "big"), crc_ccitt(payload))
            return payload[:length]

        request(b"lokinfo\0")
        request(b"lokliste")
        request(b" Express", ack=True)
        info = stream()
        self.assertIn(b" .name=lokliste Express\n", info)
        self.assertIn(b" .fkt\n ..nr=0\n ..typ=43\n", info)
        self.assertIn(b" .fkt\n ..nr=1\n ..typ=0\n", info)
        self.assertIn(b" .fkt2\n ..nr2=16\n ..typ2=12\n", info)
        self.assertIn(
            b" .mfxAdr\n ..target=2\n ..name=3\n ..addr=324\n ..xcel=178\n"
            b" ..speedtable=179\n ..volume=301\n ..numfunc=16\n ..func=65\n", info)

        request(b"lokinfo\0")
        request(b"260 417-")
        request(b"1 DB\0\0\0\0", ack=True)
        info = stream()
        self.assertIn(
            b" .mfxAdr\n ..target=2\n ..name=3\n ..addr=324\n ..xcel=178\n"
            b" ..speedtable=179\n ..volume=301\n ..numfunc=16\n ..func=65\n", info)

        request(b"lokinfo\0")
        request(b"187 004-")
        request(b"7\0\0\0\0\0\0\0", ack=True)
        info = stream()
        self.assertIn(
            b" .mfxAdr\n ..target=2\n ..name=3\n ..addr=216\n ..xcel=102\n"
            b" ..speedtable=103\n ..volume=197\n ..numfunc=1\n ..func=25\n", info)

        request(b"maginfo\0")
        request(b"1 2\0\0\0\0\0", ack=True)
        info = stream()
        self.assertIn(b" .name=Weiche 1\n", info)
        self.assertNotIn(b" .name=Weiche 3\n", info)

        client = self.clients[0]
        for name, content in ((b"loks", loco.encode()), (b"mags", magnets.encode())):
            wire = bytes.fromhex("0040123408") + name.ljust(8, b"\0")
            client.sendall(wire)
            self.assertEqual(recv_exact(client, 13), bytes.fromhex("0041123408") + wire[5:])
            expected = model_config_stream(content, 0x00401234)
            self.assertEqual(split_frames(recv_exact(client, len(expected) * 13, timeout=10)), expected)
            self.assertEqual(self.gw.udp_recv(), bytes.fromhex("0041123408") + wire[5:])
            self.assertEqual([self.gw.udp_recv() for _ in expected], expected)
            self.assertEqual(self.gw.bus_recv(), frame_to_can(wire))

    def test_mfx_info_without_address_data_is_not_sent(self):
        with open(os.path.join(self.dir, "lokomotive.cs2"), "w") as fp:
            fp.write("[lokomotive]\nlokomotive\n .name=Testlok\n .uid=0x4001\n"
                     " .adresse=1\n .typ=mfx\n"
                     "lokomotive\n .name=Kurz\n .uid=0x4002\n .adresse=2\n .typ=mfx\n"
                     " .blocks=0 0 12 16 64\n"
                     "lokomotive\n .name=Kaputt\n .uid=0x4003\n .adresse=3\n .typ=mfx\n"
                     " .blocks=0 0 12 16 64 176 124 x 300\n"
                     "lokomotive\n .name=Grenze\n .uid=0x4004\n .adresse=4\n .typ=mfx\n"
                     " .blocks=0 0 12 16 64 176 124 1020 300\n")
        self.gw = Gateway(self, config_dir=self.dir)
        self.assertEqual(self.gw.bus_recv(), frame_to_can(M_GLEISBOX_ALL_PROTO_ENABLE))
        client = self.gw.connect()
        for name in (b"Testlok", b"Kurz", b"Kaputt", b"Grenze"):
            with self.subTest(name=name):
                for data in (b"lokinfo\0", name.ljust(8, b"\0"), bytes(8)):
                    self.gw.bus_send(0x0040bf0b, data)
                    wire = bytes.fromhex("0040bf0b08") + data
                    self.assertEqual(self.gw.udp_recv(), wire)
                    self.assertEqual(recv_exact(client, 13), wire)
                self.assertIsNone(self.gw.bus_recv(0.2))
                self.assertIsNone(self.gw.udp_recv(0.2))
                client.settimeout(0.2)
                with self.assertRaises(socket.timeout):
                    client.recv(1)

    def test_maginfo_network_routing_and_requester_isolation(self):
        self.start_gateway(["Zug A"])
        client, other = self.clients
        prefix = bytes.fromhex("0040bf0b08")
        for data in (b"maginfo\0", b"1 1\0\0\0\0\0"):
            client.sendall(prefix + data)
            self.assertEqual(self.gw.bus_recv(), frame_to_can(prefix + data))
        ack = bytes.fromhex("00414b0f08") + b"1 1\0\0\0\0\0"
        self.assertEqual(recv_exact(client, 13), ack)
        self.assertEqual(self.gw.udp_recv(), ack)
        header = recv_exact(client, 13)
        self.assertEqual(header[:5], bytes.fromhex("0042bf0b06"))
        count = (int.from_bytes(header[5:9], "big") + 7) // 8
        frames = [header] + split_frames(recv_exact(client, count * 13, timeout=10))
        self.assertEqual([self.gw.udp_recv() for _ in frames], frames)
        self.assertIn(b" .id=1\n", b"".join(frame[5:] for frame in frames[1:]))
        self.assertIsNone(self.gw.bus_recv(0.2))
        other.settimeout(0.2)
        with self.assertRaises(socket.timeout):
            other.recv(1)

        for data in (b"maginfo\0", b"1 1\0\0\0\0\0"):
            self.gw.udp_send(prefix + data)
            self.assertEqual(self.gw.bus_recv(), frame_to_can(prefix + data))
        self.assertEqual(self.gw.udp_recv(), ack)
        header = self.gw.udp_recv()
        self.assertEqual(header[:5], bytes.fromhex("0042bf0b06"))
        count = (int.from_bytes(header[5:9], "big") + 7) // 8
        for _ in range(count):
            self.gw.udp_recv()
        for sock in (client, other):
            sock.settimeout(0.2)
            with self.assertRaises(socket.timeout):
                sock.recv(1)


class TestNativeMfxRegistration(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.mkdtemp(prefix="can2lan-mfx-")
        self.addCleanup(shutil.rmtree, self.dir, True)
        shutil.copytree(CONFIG_DIR, self.dir, dirs_exist_ok=True)
        with open(os.path.join(self.dir, "lokomotive.cs2"), "w") as fp:
            fp.write("[lokomotive]\nlokomotive\n .name=Existing\n .uid=0x4001\n"
                     " .typ=mfx\n .adresse=1\n .sid=1\n .mfxuid=0xabcdef01\n"
                     " .dv=46481\n .blocks=0 0 12 16 24\n .futureField=retained\n"
                     " .prg\n ..unknown=retained\n")

    @staticmethod
    def net_frame(canid, dlc, data):
        return canid.to_bytes(4, "big") + bytes([dlc]) + data.ljust(8, b"\0")

    def start_gateway(self, slave=False, args=()):
        self.gw = Gateway(self, args=(("-S",) if slave else ()) + args, config_dir=self.dir)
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

    def test_new_decoder_is_bound_read_and_persisted(self):
        path = os.path.join(self.dir, "lokomotive.cs2")
        os.chmod(path, 0o640)
        with open(path) as fp:
            original = fp.read()
        original_inode = os.stat(path).st_ino
        self.start_gateway()
        discovery, verify, verify_response = self.import_decoder()

        with open(path) as fp:
            saved = fp.read()
        self.assertTrue(saved.startswith(original + "lokomotive\n"))
        self.assertEqual(os.stat(path).st_mode & 0o777, 0o640)
        self.assertNotEqual(os.stat(path).st_ino, original_inode)
        self.assertIn(".name=Engine", saved)
        self.assertIn(".uid=0x4002", saved)
        self.assertIn(".sid=0x2", saved)
        self.assertIn(".mfxuid=0x12345678", saved)
        self.assertIn("..typ=138", saved)
        self.assertIn(" .blocks=0 0 0 0 4 0 0 0 0 0 0 0 0 0 0 0\n", saved)

        self.inject_can_frame(discovery, verify)
        self.inject_can_frame(verify_response)
        self.assertIsNone(self.gw.bus_recv(0.2))
        with open(os.path.join(self.dir, "lokomotive.cs2")) as fp:
            self.assertEqual(fp.read(), saved)

        client = self.gw.connect()
        request = bytes.fromhex("0040123408") + b"loks\0\0\0\0"
        client.sendall(request)
        self.assertEqual(recv_exact(client, 13), bytes.fromhex("0041123408") + request[5:])
        expected = model_config_stream(saved.encode(), 0x00401234)
        self.assertEqual(split_frames(recv_exact(client, len(expected) * 13, timeout=10)), expected)

    def test_cs2_symbol_table_preserves_legacy_momentary_icon(self):
        self.start_gateway(args=("-F", "cs2"))
        self.import_decoder()
        with open(os.path.join(self.dir, "lokomotive.cs2")) as fp:
            self.assertIn("..typ=187", fp.read())

    def test_cs3_icons_match_v260_recording(self):
        symbols = [
            (0x03, 0x03, 0x00), (0x07, 0x07, 0x05), (0x08, 0x08, 0x00),
            (0x07, 0x25, 0x00), (0x07, 0x07, 0x05), (0x0B, 0x0B, 0x00),
            (0x03, 0x03, 0x40), (0x87, 0x25, 0x00), (0x03, 0x03, 0x80),
            (0x07, 0x07, 0x01), (0x0A, 0x0A, 0x00), (0x07, 0x29, 0x03),
            (0x87, 0x07, 0x13), (0x89, 0x09, 0x04), (0, 0, 0),
            (0x07, 0x07, 0x2F),
        ]
        expected = [1, 43, 23, 10, 43, 18, 41, 138, 42, 20, 8, 116, 220, 231, 0, 112]
        self.start_gateway()
        self.import_decoder(function_symbols=symbols)
        with open(os.path.join(self.dir, "lokomotive.cs2")) as fp:
            new_loco = fp.read().split("lokomotive\n")[-1]
        functions = new_loco.split(" .funktionen\n")[1:]
        actual = []
        for function in functions:
            types = [line for line in function.splitlines() if line.startswith(" ..typ=")]
            actual.append(int(types[0].split("=")[1]) if types else 0)
        self.assertEqual(actual, expected)

    def test_explicit_cs3_symbol_table_and_unrepresentable_icon(self):
        self.start_gateway(args=("-F", "cs3"))
        path = os.path.join(self.dir, "lokomotive.cs2")
        with open(path) as fp:
            original = fp.read()
        self.import_decoder(function_symbol=(0x07, 0x07, 0x12))
        time.sleep(0.2)
        with open(path) as fp:
            self.assertEqual(fp.read(), original)
        self.assertTrue(self.gw.alive())

    def test_cs3_icon_below_limit_preserves_momentary_bit(self):
        self.start_gateway(args=("-F", "cs3"))
        self.import_decoder(function_symbol=(0x84, 0x04, 0x02))
        with open(os.path.join(self.dir, "lokomotive.cs2")) as fp:
            self.assertIn("..typ=254", fp.read())

    def test_cs3_icon_above_byte_range_is_not_truncated(self):
        self.start_gateway()
        path = os.path.join(self.dir, "lokomotive.cs2")
        with open(path) as fp:
            original = fp.read()
        self.import_decoder(function_symbol=(0x00, 0x30, 0x00))
        time.sleep(0.2)
        with open(path) as fp:
            self.assertEqual(fp.read(), original)

    def test_invalid_symbol_table_option(self):
        for args in (("-F", "other"), ("-F",)):
            with self.subTest(args=args):
                result = subprocess.run([os.path.join(BUILD, "can2lan"), *args],
                                        stdout=subprocess.PIPE, stderr=subprocess.PIPE)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(b"-F", result.stderr)

    def test_imported_blocks_enable_lokinfo_before_and_after_restart(self):
        self.start_gateway()
        self.import_decoder(full_blocks=True)
        with open(os.path.join(self.dir, "lokomotive.cs2")) as fp:
            self.assertIn(" .blocks=0 0 0 0 64 176 0 312 300 0 0 0 0 0 0 0\n", fp.read())

        def check_lokinfo():
            for data in (b"lokinfo\0", b"Engine\0\0", bytes(8)):
                self.gw.bus_send(0x0040bf0b, data)
                if data == bytes(8):
                    ack = bytes.fromhex("00414b0f08") + data
                    self.assertEqual(self.gw.bus_recv(), frame_to_can(ack))
                    self.assertEqual(self.gw.udp_recv(), ack)
                self.assertEqual(self.gw.udp_recv(), bytes.fromhex("0040bf0b08") + data)
            header = self.gw.udp_recv()
            self.assertEqual(header[:5], bytes.fromhex("0042bf0b06"))
            length = int.from_bytes(header[5:9], "big")
            frames = [header] + [self.gw.udp_recv() for _ in range((length + 7) // 8)]
            self.assertEqual([self.gw.bus_recv(5) for _ in frames],
                             [frame_to_can(frame) for frame in frames])
            content = b"".join(frame[5:] for frame in frames[1:])[:length]
            self.assertIn(
                b" .mfxAdr\n ..target=2\n ..name=3\n ..addr=324\n ..xcel=178\n"
                b" ..speedtable=179\n ..volume=301\n ..numfunc=16\n ..func=65\n",
                content)

        check_lokinfo()
        self.gw.stop()
        self.start_gateway()
        check_lokinfo()

    def test_ambiguous_block_types_are_not_persisted(self):
        self.start_gateway()
        self.import_decoder(full_blocks=True, last_block_type=7)
        with open(os.path.join(self.dir, "lokomotive.cs2")) as fp:
            imported = fp.read().split(" .name=Engine\n", 1)[1]
        self.assertNotIn(" .blocks=", imported)

    def test_import_adds_separator_when_original_has_no_final_newline(self):
        path = os.path.join(self.dir, "lokomotive.cs2")
        with open(path, "rb") as fp:
            original = fp.read().rstrip(b"\n")
        with open(path, "wb") as fp:
            fp.write(original)
        self.start_gateway()
        self.import_decoder()
        with open(path, "rb") as fp:
            self.assertTrue(fp.read().startswith(original + b"\nlokomotive\n"))

    def test_import_removes_trailing_empty_lines_before_new_loco(self):
        path = os.path.join(self.dir, "lokomotive.cs2")
        with open(path, "rb") as fp:
            original = fp.read()
        with open(path, "ab") as fp:
            fp.write(b"\n \t\r\n ")
        self.start_gateway()
        self.import_decoder()
        with open(path, "rb") as fp:
            self.assertTrue(fp.read().startswith(original + b"lokomotive\n"))

    def test_import_preserves_config_symlink(self):
        path = os.path.join(self.dir, "lokomotive.cs2")
        target = os.path.join(self.dir, "real-lokomotive.cs2")
        os.rename(path, target)
        os.symlink("real-lokomotive.cs2", path)
        self.start_gateway()
        self.import_decoder()
        self.assertTrue(os.path.islink(path))
        with open(target) as fp:
            self.assertIn(".mfxuid=0x12345678\n", fp.read())

    def test_external_config_change_aborts_import(self):
        path = os.path.join(self.dir, "lokomotive.cs2")
        self.start_gateway()

        def external_change():
            with open(path, "a") as fp:
                fp.write(" .external=keep\n")

        discovery, _, _ = self.import_decoder(external_change)
        with open(path) as fp:
            saved = fp.read()
        self.assertIn(" .external=keep\n", saved)
        self.assertNotIn(".mfxuid=0x12345678", saved)
        self.assertFalse(any(name.startswith("lokomotive.cs2.tmp.") for name in os.listdir(self.dir)))
        bind = self.net_frame(0x00044B0F, 6, bytes.fromhex("123456780002"))
        self.inject_can_frame(discovery, bind)

    def test_existing_decoder_negative_verify_rebinds(self):
        with open(os.path.join(self.dir, "lokomotive.cs2"), "a") as fp:
            fp.write("lokomotive\n .name=260 417-1 DB\n .uid=0x4005\n"
                     " .mfxuid=0x73f4865b\n .adresse=0x5\n .typ=mfx\n .sid=0x5\n")
        with open(os.path.join(self.dir, "lokomotive.cs2"), "rb") as fp:
            original_config = fp.read()
        self.start_gateway()
        uid = bytes.fromhex("73f4865b")
        sid = bytes.fromhex("0005")
        discovery = self.net_frame(0x00030300, 5, uid + b"\x20")
        verify = self.net_frame(0x00064B0F, 6, uid + sid)
        self.inject_can_frame(discovery, verify)

        for data, dlc in ((bytes.fromhex("73f4865c0000"), 6),
                          (uid + b"\0\x06\xd1", 7),
                          (uid + b"\0\0\xd1", 7)):
            self.inject_can_frame(self.net_frame(0x0007434D, dlc, data))
            self.assertIsNone(self.gw.bus_recv(0.2))

        negative = self.net_frame(0x0007434D, 6, uid + b"\0\0")
        bind = self.net_frame(0x00044B0F, 6, uid + sid)
        self.inject_can_frame(negative, bind)
        self.inject_can_frame(self.net_frame(0x0005434D, 6, uid + b"\0\x06"))
        self.assertIsNone(self.gw.bus_recv(0.2))
        self.inject_can_frame(self.net_frame(0x0005434D, 6, uid + sid), verify)
        self.inject_can_frame(self.net_frame(0x0007434D, 7, uid + sid + b"\xeb"))
        self.assertIsNone(self.gw.bus_recv(0.2))
        with open(os.path.join(self.dir, "lokomotive.cs2"), "rb") as fp:
            self.assertEqual(fp.read(), original_config)

        self.inject_can_frame(discovery, verify)
        self.inject_can_frame(negative, bind)
        self.inject_can_frame(self.net_frame(0x0005434D, 6, uid + sid), verify)
        self.inject_can_frame(negative)
        self.assertIsNone(self.gw.bus_recv(0.2))

        next_uid = bytes.fromhex("12345678")
        next_bind = self.net_frame(0x00044B0F, 6, next_uid + b"\0\x02")
        self.inject_can_frame(self.net_frame(0x00030300, 5, next_uid + b"\x20"), next_bind)

    def test_slave_does_not_start_mfx_registration(self):
        self.start_gateway(slave=True)
        discovery = self.net_frame(0x00034711, 5, bytes.fromhex("12345678") + b"\x20")
        self.inject_can_frame(discovery)
        self.assertIsNone(self.gw.bus_recv(0.2))


class TestNativeGatewaySlave(unittest.TestCase):
    """The can2lan binary in slave mode (-S): no periodic ping, pings are answered."""

    def setUp(self):
        self.gw = Gateway(self, args=("-S",))
        # slave mode: no 60113 start sequence - the core only answers pings
        self.assertIsNone(self.gw.bus_recv(0.3), "slave must not send the 60113 start sequence")

    def test_slave_does_not_answer_can_ms2_version_request(self):
        client = self.gw.connect()
        request = bytes.fromhex("0040bf0b08") + b"langver\0"
        self.gw.bus_send(0x0040bf0b, b"langver\0")
        self.assertEqual(self.gw.udp_recv(), request)
        self.assertEqual(recv_exact(client, 13), request)
        self.assertIsNone(self.gw.bus_recv(0.2))
        self.assertIsNone(self.gw.udp_recv(0.2))

    def test_slave_sends_no_periodic_ping(self):
        self.assertIsNone(self.gw.bus_recv(PING_TIME + 1.0),
                          "slave must not send the periodic CAN member ping")
        self.assertIsNone(self.gw.udp_recv(0.2), "slave must not broadcast the bootloader frame")

    def test_slave_udp_ping_answer_is_forwarded_unchanged(self):
        answer = bytes.fromhex("0031634a08010203040402eeee")
        self.gw.udp_send(answer)
        self.assertEqual(self.gw.bus_recv(), frame_to_can(answer))
        self.assertEqual(self.gw.udp_recv(), bytes.fromhex("0030000000") + answer[5:])
        self.assertEqual(self.gw.udp_recv(), bytes.fromhex("0031634a08000000000402fff0"))
        self.assertEqual(self.gw.udp_recv(), bytes.fromhex("0031634b080000000003440000"))

    def test_slave_does_not_answer_udp_config_requests(self):
        request = bytes([0x00, 0x40, 0x12, 0x34, 0x08]) + b"loks\0\0\0\0"
        self.gw.udp_send(request)
        self.assertEqual(self.gw.bus_recv(), frame_to_can(request))
        self.assertIsNone(self.gw.udp_recv(0.2))

    def test_slave_does_not_answer_tcp_config_requests(self):
        client = self.gw.connect()
        requests = [
            bytes([0x00, 0x40, 0x12, 0x34, 0x08]) + b"loks\0\0\0\0",
            bytes([0x00, 0x40, 0x12, 0x34, 0x08]) + b"lokinfo\0",
            bytes([0x00, 0x40, 0xAF, 0x7E, 0x08]) + b"1234\0\0\0\0",
        ]
        client.sendall(b"".join(requests))
        self.assertEqual([self.gw.bus_recv() for _ in requests], [frame_to_can(r) for r in requests])
        self.assertIsNone(self.gw.udp_recv(0.2))
        client.settimeout(0.2)
        with self.assertRaises(socket.timeout):
            client.recv(1)

    def test_slave_answers_can_ping_on_all_transports(self):
        client = self.gw.connect()
        self.gw.bus_send(0x00304711, b"", dlc=0)
        request = frame_to_net(0x00304711 | CAN_EFF_FLAG, b"", 0)
        # on the bus only the answer appears (the request came from the bus)
        self.assertEqual(self.gw.bus_recv(), frame_to_can(M_CAN_PING_ANSWER))
        # UDP and TCP: the answer is sent first, then the bridged request
        self.assertEqual(self.gw.udp_recv(), M_CAN_PING_ANSWER)
        self.assertEqual(self.gw.udp_recv(), request)
        self.assertEqual(recv_exact(client, 13), M_CAN_PING_ANSWER)
        self.assertEqual(recv_exact(client, 13), request)

    def test_slave_answers_udp_ping_on_all_transports(self):
        client = self.gw.connect()
        request = frame_to_net(0x00304711 | CAN_EFF_FLAG, b"", 0)
        self.gw.udp_send(request)
        # both frames go through the paced queue: the request first, then the answer
        self.assertEqual(self.gw.bus_recv(), frame_to_can(request))
        self.assertEqual(self.gw.bus_recv(), frame_to_can(M_CAN_PING_ANSWER))
        self.assertEqual(self.gw.udp_recv(), M_CAN_PING_ANSWER)
        # UDP frames are not bridged to TCP clients, they only get the answer
        self.assertEqual(recv_exact(client, 13), M_CAN_PING_ANSWER)

    def test_slave_answers_tcp_ping_on_all_transports(self):
        client = self.gw.connect()
        request = frame_to_net(0x00304711 | CAN_EFF_FLAG, b"", 0)
        client.sendall(request)
        # the core answers before the gateway queues the request, so the
        # answer leaves the paced queue first (harmless: response bit set)
        self.assertEqual(self.gw.bus_recv(), frame_to_can(M_CAN_PING_ANSWER))
        self.assertEqual(self.gw.bus_recv(), frame_to_can(request))
        # UDP gets only the answer generated by the core, not the TCP request
        self.assertEqual(self.gw.udp_recv(), M_CAN_PING_ANSWER)
        self.assertIsNone(self.gw.udp_recv(0.3))
        # the sending TCP client only gets the answer
        self.assertEqual(recv_exact(client, 13), M_CAN_PING_ANSWER)


if __name__ == "__main__":
    unittest.main(verbosity=2)
