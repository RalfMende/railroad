"""Native integration tests for the original can2lan gateway."""

import binascii
import os
import platform
import shutil
import signal
import socket
import struct
import subprocess
import tempfile
import time
import unittest
import zlib

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "../.."))
SRC = os.path.join(ROOT, "src")
CONFIG = os.path.join(ROOT, "files", "maerklin", "config")
SHIM = os.path.join(ROOT, "test", "cs2-core", "native", "can_shim.c")
CAN_EFF_FLAG = 0x80000000
CAN_FRAME = struct.Struct("=IB3x8s")
PING = bytes.fromhex("00304711000000000000000000")
START_FRAMES = (
    bytes.fromhex("00360301050000000011000000"),
    bytes.fromhex("00000301060000000008070000"),
)
BUILD = None


def native_available():
    return (platform.system() == "Linux" and shutil.which("gcc")
            and os.path.exists("/usr/include/linux/can.h")
            and os.path.exists("/usr/include/zlib.h"))


def setUpModule():
    global BUILD
    if not native_available():
        return
    BUILD = tempfile.TemporaryDirectory(prefix="can2lan-native-")
    try:
        subprocess.run(
            ["gcc", "-g", "-O1", "-std=gnu99", "-I", SRC, "-o",
             os.path.join(BUILD.name, "can2lan")]
            + [os.path.join(SRC, name) for name in (
                "can2lan.c", "gio.c", "ascii-frame.c", "read-cs2-config.c", "crc-ccitt.c")]
            + ["-lz"], check=True)
        subprocess.run(
            ["gcc", "-shared", "-fPIC", "-o", os.path.join(BUILD.name, "can_shim.so"),
             SHIM, "-ldl"], check=True)
    except Exception:
        BUILD.cleanup()
        raise


def tearDownModule():
    if BUILD is not None:
        BUILD.cleanup()


def frame(can_id, data=b""):
    return can_id.to_bytes(4, "big") + bytes([len(data)]) + data.ljust(8, b"\0")


def receive_exact(sock, length):
    sock.settimeout(3)
    data = bytearray()
    while len(data) < length:
        chunk = sock.recv(length - len(data))
        if not chunk:
            raise EOFError("connection closed before the complete response")
        data.extend(chunk)
    return bytes(data)


class Gateway:
    def __init__(self, test, args=()):
        self.test = test
        self.clients = []
        self.proc = None
        self.log = tempfile.TemporaryFile()
        self.config = tempfile.TemporaryDirectory(prefix="can2lan-config-")
        shutil.copytree(CONFIG, self.config.name, dirs_exist_ok=True)
        self.bus, child = socket.socketpair(socket.AF_UNIX, socket.SOCK_DGRAM)
        self.udp_rx = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.udp_tx = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        test.addCleanup(self.close)
        test.addCleanup(child.close)
        self.udp_rx.bind(("127.0.0.1", 0))
        self.ports = {"udp_out": self.udp_rx.getsockname()[1]}
        probes = []
        try:
            for name, kind in (("udp", socket.SOCK_DGRAM), ("tcp", socket.SOCK_STREAM),
                               ("ascii", socket.SOCK_STREAM)):
                probe = socket.socket(socket.AF_INET, kind)
                probes.append(probe)
                probe.bind(("127.0.0.1", 0))
                self.ports[name] = probe.getsockname()[1]
        finally:
            for probe in probes:
                probe.close()
        env = dict(os.environ, LD_PRELOAD=os.path.join(BUILD.name, "can_shim.so"),
                   CAN_SHIM_FD=str(child.fileno()))
        for name in ("CAN_SHIM_UDP_IN", "CAN_SHIM_UDP_OUT", "CAN_SHIM_TCP", "CAN_SHIM_TCP2"):
            env.pop(name, None)
        try:
            self.proc = subprocess.Popen(
                [os.path.join(BUILD.name, "can2lan"), "-f", "-c", self.config.name,
                 "-u", str(self.ports["udp"]), "-t", str(self.ports["tcp"]),
                 "-s", str(self.ports["ascii"]), "-d", str(self.ports["udp_out"]),
                 "-b", "127.0.0.1", "-i", "vcan0", *args],
                env=env, pass_fds=(child.fileno(),), stdout=self.log, stderr=self.log)
        finally:
            child.close()
        deadline = time.monotonic() + 5
        while True:
            if self.proc.poll() is not None:
                test.fail("can2lan exited during startup: " + self.output())
            try:
                probe = socket.create_connection(("127.0.0.1", self.ports["tcp"]), timeout=0.2)
            except OSError:
                if time.monotonic() >= deadline:
                    test.fail("can2lan did not start listening: " + self.output())
                time.sleep(0.02)
                continue
            with probe:
                test.assertEqual(receive_exact(probe, 13), PING)
            break
        for expected in START_FRAMES:
            can_id, dlc, data = self.bus_recv()
            test.assertEqual((can_id, dlc, data),
                             (int.from_bytes(expected[:4], "big") | CAN_EFF_FLAG,
                              expected[4], expected[5:13]))

    def output(self):
        self.log.seek(0)
        return self.log.read().decode(errors="replace")[-2000:]

    def close(self):
        if self.proc is not None and self.proc.poll() is None:
            self.proc.send_signal(signal.SIGTERM)
            try:
                self.proc.wait(timeout=3)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait()
        for client in self.clients:
            client.close()
        self.bus.close()
        self.udp_rx.close()
        self.udp_tx.close()
        self.log.close()
        self.config.cleanup()

    def connect(self, ascii_port=False):
        client = socket.create_connection(
            ("127.0.0.1", self.ports["ascii" if ascii_port else "tcp"]), timeout=3)
        self.clients.append(client)
        if not ascii_port:
            self.test.assertEqual(receive_exact(client, 13), PING)
        return client

    def bus_send(self, can_id, data=b"", extended=True):
        if extended:
            can_id |= CAN_EFF_FLAG
        self.bus.send(CAN_FRAME.pack(can_id, len(data), data.ljust(8, b"\0")))

    def bus_recv(self, timeout=3):
        self.bus.settimeout(timeout)
        return CAN_FRAME.unpack(self.bus.recv(CAN_FRAME.size))

    def udp_send(self, packet):
        self.udp_tx.sendto(packet, ("127.0.0.1", self.ports["udp"]))

    def udp_recv(self, timeout=3):
        self.udp_rx.settimeout(timeout)
        return self.udp_rx.recv(65535)


@unittest.skipUnless(native_available(), "native tests need Linux, gcc, zlib and SocketCAN headers")
class TestCan2Lan(unittest.TestCase):
    def start_gateway(self, args=()):
        self.gw = Gateway(self, args)

    def test_usage_lists_legacy_options(self):
        result = subprocess.run([os.path.join(BUILD.name, "can2lan"), "-h"],
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        self.assertEqual(result.returncode, 0)
        for option in (b"-u ", b"-t ", b"-s ", b"-d ", b"-g ", b"-x "):
            self.assertIn(option, result.stderr)

    def test_start_sequence(self):
        self.start_gateway()
        self.assertIsNone(self.gw.proc.poll())

    def test_udp_frame_reaches_can(self):
        self.start_gateway()
        packet = frame(0x00473211, b"\x43\x53\x32\x08\x0b")
        self.gw.udp_send(packet)
        self.assertEqual(self.gw.bus_recv(),
                         (0x00473211 | CAN_EFF_FLAG, 5, packet[5:13]))

    def test_udp_invalid_lengths_are_ignored(self):
        self.start_gateway()
        for packet in (bytes(12), bytes(14)):
            self.gw.udp_send(packet)
        with self.assertRaises(socket.timeout):
            self.gw.bus_recv(0.2)
        self.gw.udp_send(frame(0x00080123, b"\x01"))
        self.assertEqual(self.gw.bus_recv()[0], 0x00080123 | CAN_EFF_FLAG)

    def test_tcp_connection_receives_ping_and_frames_reach_can_and_udp(self):
        self.start_gateway()
        client = self.gw.connect()
        packet = frame(0x00080123, b"\x01\x02")
        client.sendall(packet)
        self.assertEqual(self.gw.bus_recv(), (0x00080123 | CAN_EFF_FLAG, 2, packet[5:13]))
        self.assertEqual(self.gw.udp_recv(), packet)

    def test_can_frame_reaches_udp_and_all_tcp_clients(self):
        self.start_gateway()
        clients = [self.gw.connect(), self.gw.connect()]
        packet = frame(0x00473211, b"\x43\x53\x32\x08\x0b")
        self.gw.bus_send(0x00473211, packet[5:10])
        self.assertEqual(self.gw.udp_recv(), packet)
        for client in clients:
            self.assertEqual(receive_exact(client, 13), packet)

    def test_can_id_and_data_boundaries(self):
        self.start_gateway()
        client = self.gw.connect()
        for can_id, data in ((0, b""), (0x1fffffff, bytes(range(8)))):
            with self.subTest(can_id=can_id):
                self.gw.bus_send(can_id, data)
                self.assertEqual(self.gw.udp_recv(), frame(can_id, data))
                self.assertEqual(receive_exact(client, 13), frame(can_id, data))

    def test_standard_can_frame_is_not_forwarded(self):
        self.start_gateway()
        self.gw.bus_send(0x123, b"\x01", extended=False)
        with self.assertRaises(socket.timeout):
            self.gw.udp_recv(0.2)
        self.gw.bus_send(0x123, b"\x01")
        self.assertEqual(self.gw.udp_recv(), frame(0x123, b"\x01"))

    def test_udp_s88_event_is_forwarded_to_udp_and_tcp_not_can(self):
        self.start_gateway()
        client = self.gw.connect()
        packet = frame(0x00230000, bytes(range(8)))
        self.gw.udp_send(packet)
        self.assertEqual(self.gw.udp_recv(), packet)
        self.assertEqual(receive_exact(client, 13), packet)
        with self.assertRaises(socket.timeout):
            self.gw.bus_recv(0.2)

    def test_exclusion_filter_only_blocks_matching_can_frames(self):
        self.start_gateway(("-x", "0x00FF0000 0x00170000"))
        client = self.gw.connect()
        self.gw.bus_send(0x00171234, b"\x01")
        with self.assertRaises(socket.timeout):
            self.gw.udp_recv(0.2)
        client.settimeout(0.2)
        with self.assertRaises(socket.timeout):
            client.recv(1)
        self.gw.bus_send(0x00181234, b"\x02")
        self.assertEqual(self.gw.udp_recv(), frame(0x00181234, b"\x02"))
        self.assertEqual(receive_exact(client, 13), frame(0x00181234, b"\x02"))

    def test_ms1_workaround_changes_forwarded_tcp_frame(self):
        self.start_gateway(("-m",))
        client = self.gw.connect()
        client.sendall(frame(0x0C000123, b"\x00"))
        self.assertEqual(self.gw.bus_recv(), (0x0C000123 | CAN_EFF_FLAG, 1, b"\x03" + bytes(7)))
        self.assertEqual(self.gw.udp_recv(), frame(0x0C000123, b"\x03"))

    def test_fake_ping_option_answers_tcp_ping(self):
        self.start_gateway(("-g",))
        client = self.gw.connect()
        client.sendall(PING)
        answer = bytes.fromhex("0031030008000000000402ffff")
        self.assertEqual(receive_exact(client, 13), answer)
        self.assertEqual(self.gw.bus_recv(), (0x00310300 | CAN_EFF_FLAG, 8, answer[5:13]))
        self.assertEqual(self.gw.udp_recv(), answer)

    def test_copy_option_requests_locomotives_after_member_ping(self):
        self.start_gateway(("-k",))
        client = self.gw.connect()
        client.sendall(bytes.fromhex("0031030008000000000402ffff"))
        self.assertEqual(receive_exact(client, 13), frame(0x0040af7e, b"loks\0\0\0\0"))

    def test_ascii_listener_returns_locomotive_list(self):
        self.start_gateway()
        client = self.gw.connect(ascii_port=True)
        client.sendall(b"get loco list;")
        client.settimeout(3)
        response = bytearray()
        while not response.endswith(b"\n"):
            chunk = client.recv(4096)
            self.assertTrue(chunk, "ASCII connection closed before the response")
            response.extend(chunk)
        self.assertTrue(response.startswith(b"get loco listok;"))
        self.assertIn(b"111 088-1 DB AG;", response)

    def test_tcp_config_request_returns_zlib_stream(self):
        self.start_gateway()
        client = self.gw.connect()
        request = frame(0x00401234, b"loks\0\0\0\0")
        client.sendall(request)
        self.assertEqual(receive_exact(client, 13), frame(0x00411234, b"loks\0\0\0\0"))
        header = receive_exact(client, 13)
        self.assertEqual(header[:5], bytes.fromhex("0042123406"))
        size = int.from_bytes(header[5:9], "big")
        expected_crc = int.from_bytes(header[9:11], "big")
        payload = bytearray()
        for _ in range((size + 7) // 8):
            packet = receive_exact(client, 13)
            self.assertEqual(packet[:5], bytes.fromhex("0042123408"))
            payload.extend(packet[5:13])
        self.assertEqual(binascii.crc_hqx(payload, 0xffff), expected_crc)
        content = zlib.decompress(payload[4:size])
        with open(os.path.join(self.gw.config.name, "lokomotive.cs2"), "rb") as fp:
            self.assertEqual(content, fp.read())
        self.assertEqual(int.from_bytes(payload[:4], "big"), len(content))

    def test_sigterm_stops_gateway(self):
        self.start_gateway()
        self.gw.proc.send_signal(signal.SIGTERM)
        self.assertEqual(self.gw.proc.wait(timeout=3), 0)


@unittest.skipUnless(native_available(), "native tests need Linux, gcc, zlib and SocketCAN headers")
class TestKnownLimitations(unittest.TestCase):
    def setUp(self):
        self.gw = Gateway(self)

    @unittest.expectedFailure
    def test_fragmented_tcp_frame_is_reassembled(self):
        client = self.gw.connect()
        packet = frame(0x00080123, b"\x01\x02")
        client.sendall(packet[:5])
        with self.assertRaises(socket.timeout):
            self.gw.bus_recv(0.2)
        client.sendall(packet[5:])
        self.assertEqual(self.gw.bus_recv(0.5),
                         (0x00080123 | CAN_EFF_FLAG, 2, packet[5:13]))
