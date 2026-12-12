"""Tests for the corresponding cs2-core C source file."""

from wire_model import *
from native_support import *
import native_support

setUpModule = native_support.setUpModule
tearDownModule = native_support.tearDownModule

class TestCrcCcitt(unittest.TestCase):
    """CRC model sanity checks (spec: poly 0x1021, seed 0xFFFF)."""

    def test_standard_check_value(self):
        # CRC-16/CCITT-FALSE check value for "123456789"
        self.assertEqual(crc_ccitt(b"123456789"), 0x29B1)

    def test_empty_input_returns_seed(self):
        self.assertEqual(crc_ccitt(b""), 0xFFFF)


class TestConfigDataStream(unittest.TestCase):
    """Config data stream CAN -> TCP (cs2_config_send_stream in cs2-core.c)."""

    CONTENT = b"[lokomotive]\nname\n .name=BR 140\n"
    REQ_ID = 0x00401234  # config data request CAN-ID (command 0x20)

    def test_start_frame_layout(self):
        frames = send_tcp_config_data(self.CONTENT, self.REQ_ID)
        header = frames[0]
        self.assertEqual(header[4], 6)  # DLC 6: answer to a config request
        out = len(self.CONTENT).to_bytes(4, "big") + zlib.compress(self.CONTENT)
        self.assertEqual(int.from_bytes(header[5:9], "big"), len(out))
        padded = out + b"\x00" * ((-len(out)) % 8)
        self.assertEqual(int.from_bytes(header[9:11], "big"), crc_ccitt(padded))
        self.assertEqual(header[11], 0)
        self.assertEqual(header[12], 0)

    def test_stream_can_id_transformation(self):
        # response bit cleared, command 0x20 (request) -> 0x21 (stream)
        frames = send_tcp_config_data(self.CONTENT, self.REQ_ID)
        self.assertEqual(frames[0][0:4], bytes([0x00, 0x42, 0x12, 0x34]))

    def test_stream_can_id_clears_response_bit(self):
        frames = send_tcp_config_data(self.CONTENT, self.REQ_ID | 0x00010000)
        self.assertEqual(frames[0][0:4], bytes([0x00, 0x42, 0x12, 0x34]))

    def test_data_frames_dlc_8(self):
        frames = send_tcp_config_data(self.CONTENT, self.REQ_ID)
        for frame in frames[1:]:
            self.assertEqual(frame[4], 8)
            self.assertEqual(frame[0:4], frames[0][0:4])

    def test_data_frame_count_and_padding(self):
        frames = send_tcp_config_data(self.CONTENT, self.REQ_ID)
        out = len(self.CONTENT).to_bytes(4, "big") + zlib.compress(self.CONTENT)
        padded_len = len(out) + ((-len(out)) % 8)
        self.assertEqual(len(frames) - 1, padded_len // 8)
        payload = b"".join(f[5:13] for f in frames[1:])
        self.assertEqual(len(payload), padded_len)
        self.assertEqual(payload[padded_len - ((-len(out)) % 8 or 8):][: ((-len(out)) % 8)],
                         b"\x00" * ((-len(out)) % 8))

    def test_crc_covers_length_field_and_padding(self):
        frames = send_tcp_config_data(self.CONTENT, self.REQ_ID)
        payload = b"".join(f[5:13] for f in frames[1:])
        announced_crc = int.from_bytes(frames[0][9:11], "big")
        self.assertEqual(crc_ccitt(payload), announced_crc)

    def test_roundtrip(self):
        frames = send_tcp_config_data(self.CONTENT, self.REQ_ID)
        header = frames[0]
        stream_len = int.from_bytes(header[5:9], "big")
        payload = b"".join(f[5:13] for f in frames[1:])[:stream_len]
        inflated_size = int.from_bytes(payload[:4], "big")
        content = zlib.decompress(payload[4:])
        self.assertEqual(content, self.CONTENT)
        self.assertEqual(len(content), inflated_size)

    def test_empty_content(self):
        frames = send_tcp_config_data(b"", self.REQ_ID)
        payload = b"".join(f[5:13] for f in frames[1:])
        self.assertEqual(crc_ccitt(payload), int.from_bytes(frames[0][9:11], "big"))
        stream_len = int.from_bytes(frames[0][5:9], "big")
        self.assertEqual(zlib.decompress(payload[4:stream_len]), b"")

    def test_broadcast_start_frame(self):
        # config change broadcast (cs2-core.c): DLC 7, reserved byte = can_id & 0xFF
        frames = send_tcp_config_data(self.CONTENT, 0x00434711, broadcast=True, fill=0x11)
        header = frames[0]
        self.assertEqual(header[4], 7)
        self.assertEqual(header[11], 0x11)
        self.assertEqual(header[12], 0)

    def test_broadcast_stream_roundtrip(self):
        frames = send_tcp_config_data(self.CONTENT, 0x00434711, broadcast=True, fill=0x11)
        stream_len = int.from_bytes(frames[0][5:9], "big")
        payload = b"".join(f[5:13] for f in frames[1:])[:stream_len]
        self.assertEqual(zlib.decompress(payload[4:]), self.CONTENT)


class TestStreamReception(unittest.TestCase):
    """Config data stream reception TCP -> file (cs2_config_reassemble in cs2-core.c)."""

    CONTENT = b"[lokomotive]\nname\n .name=BR 140\n"

    def _stream_frames(self, content=CONTENT, canid=0x00420300):
        return send_tcp_config_data(content, canid)

    def test_valid_stream_roundtrip(self):
        rx = ReassembleData()
        result = None
        for frame in self._stream_frames():
            result = rx.feed(frame)
        self.assertEqual(result, self.CONTENT)

    def test_stream_via_fragmented_tcp_reads(self):
        # full path: TCP reassembly -> stream reception
        tcp_rx = TcpRxBuf()
        stream_rx = ReassembleData()
        wire = b"".join(self._stream_frames())
        result = None
        cut = CAN_ENCAP_SIZE + 7
        for frame in tcp_rx.feed(wire[:cut]) + tcp_rx.feed(wire[cut:]):
            result = stream_rx.feed(frame)
        self.assertEqual(result, self.CONTENT)

    def test_broadcast_start_frame_accepted(self):
        rx = ReassembleData()
        frames = send_tcp_config_data(self.CONTENT, 0x00434711, broadcast=True, fill=0x11)
        result = None
        for frame in frames:
            result = rx.feed(frame)
        self.assertEqual(result, self.CONTENT)

    def test_invalid_dlc_aborts_stream(self):
        rx = ReassembleData()
        frames = self._stream_frames()
        rx.feed(frames[0])  # start frame
        bad = bytearray(frames[1])
        bad[4] = 5  # DLC 5 is not valid within a stream
        with self.assertRaises(ReassembleData.StreamAborted):
            rx.feed(bytes(bad))
        self.assertFalse(rx.active)

    def test_crc_mismatch_aborts(self):
        rx = ReassembleData()
        frames = [bytearray(f) for f in self._stream_frames()]
        frames[1][5] ^= 0xFF  # corrupt the first payload byte
        with self.assertRaises(ReassembleData.StreamAborted):
            for frame in frames:
                rx.feed(bytes(frame))

    def test_oversized_announcement_aborts(self):
        rx = ReassembleData()
        header = bytearray(CAN_ENCAP_SIZE)
        header[0:4] = (0x00420300).to_bytes(4, "big")
        header[4] = 6
        header[5:9] = (MAX_CONFIG_STREAM_SIZE + 1).to_bytes(4, "big")
        with self.assertRaises(ReassembleData.StreamAborted):
            rx.feed(bytes(header))
        self.assertFalse(rx.active)

    def test_frames_without_active_stream_ignored(self):
        rx = ReassembleData()
        frame = bytes([0x00, 0x42, 0x03, 0x00, 0x08]) + bytes(8)
        self.assertIsNone(rx.feed(frame))


@unittest.skipUnless(native_support.native_available(), "native tests need Linux, gcc, zlib and SocketCAN headers")
class TestNativeCoreStart(LibTestCase):
    def test_start_frame_sent_to_all_transports(self):
        pairs = [socket.socketpair() for _ in range(3)]
        for pair in pairs:
            for sock in pair:
                self.addCleanup(sock.close)
        self.assertEqual(native_support.LIB.test_core_send_start_frames(*[pair[0].fileno() for pair in pairs]), 0)
        for _, peer in pairs:
            self.assertEqual(recv_exact(peer, 13), M_GLEISBOX_ALL_PROTO_ENABLE)

    def test_start_frame_reports_udp_failure_and_still_sends_tcp(self):
        can, can_peer = socket.socketpair()
        tcp, tcp_peer = socket.socketpair()
        for sock in (can, can_peer, tcp, tcp_peer):
            self.addCleanup(sock.close)
        with quiet_stderr():
            self.assertEqual(native_support.LIB.test_core_send_start_frames(can.fileno(), -1, tcp.fileno()), -1)
        self.assertEqual(recv_exact(can_peer, 13), M_GLEISBOX_ALL_PROTO_ENABLE)
        self.assertEqual(recv_exact(tcp_peer, 13), M_GLEISBOX_ALL_PROTO_ENABLE)


@unittest.skipUnless(native_support.native_available(), "native tests need Linux, gcc, zlib and SocketCAN headers")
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
        return native_support.LIB.test_config_send_stream(name, self.dir.encode() + b"/", canid or self.REQ_ID, fds,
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
        native_support.LIB.tcp_tx_flush_all()
        self.assertLess(time.monotonic() - start, 1.0, "queueing a stream must not block the gateway")
        expected = model_config_stream(content, self.REQ_ID)
        self.assertGreater(native_support.LIB.tcp_tx_pending(c.fd), 0)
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
        self.assertTrue(native_support.LIB.tcp_tx_dead(stuck.fd))
        self.assertIn(-1, results)
        self.assertFalse(native_support.LIB.tcp_tx_dead(first.fd))
        self.assertFalse(native_support.LIB.tcp_tx_dead(last.fd))
        for client in (first, last):
            frames = split_frames(bytes(client.received))
            self.assertEqual(frames, expected * 3)


@unittest.skipUnless(native_support.native_available(), "native tests need Linux, gcc, zlib and SocketCAN headers")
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
            return [native_support.LIB.test_config_reassemble(ctypes.byref(self.cfg), frame) for frame in frames]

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
        for dlc in (*range(6), *range(9, 16)):
            for prefix in (frames[:1], frames[:2]):
                with self.subTest(dlc=dlc, received=len(prefix)):
                    self.feed(prefix)
                    bad = bytearray(frames[1])
                    bad[4] = dlc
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


@unittest.skipUnless(native_support.native_available(), "native tests need Linux, gcc, zlib and SocketCAN headers")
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


@unittest.skipUnless(native_support.native_available(), "native tests need Linux, gcc, zlib and SocketCAN headers")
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


@unittest.skipUnless(native_support.native_available(), "native tests need Linux, gcc, zlib and SocketCAN headers")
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


@unittest.skipUnless(native_support.native_available(), "native tests need Linux, gcc, zlib and SocketCAN headers")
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


@unittest.skipUnless(native_support.native_available(), "native tests need Linux, gcc, zlib and SocketCAN headers")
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


@unittest.skipUnless(native_support.native_available(), "native tests need Linux, gcc, zlib and SocketCAN headers")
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
                     " .blocks=0 0 12 16 64 176 124 1020 300\n"
                     "lokomotive\n .name=Soundfehler\n .uid=0x4005\n .adresse=5\n .typ=mfx\n"
                     " .blocks=0 0 12 20 64 176 196 312 301\n")
        self.gw = Gateway(self, config_dir=self.dir)
        self.assertEqual(self.gw.bus_recv(), frame_to_can(M_GLEISBOX_ALL_PROTO_ENABLE))
        client = self.gw.connect()
        for name in (b"Testlok", b"Kurz", b"Kaputt", b"Grenze", b"Soundfehler"):
            with self.subTest(name=name):
                for data in (b"lokinfo\0", name[:8].ljust(8, b"\0"), name[8:].ljust(8, b"\0")):
                    self.gw.bus_send(0x0040bf0b, data)
                    wire = bytes.fromhex("0040bf0b08") + data
                    self.assertEqual(self.gw.udp_recv(), wire)
                    self.assertEqual(recv_exact(client, 13), wire)
                self.assertIsNone(self.gw.bus_recv(0.2))
                self.assertIsNone(self.gw.udp_recv(0.2))
                client.settimeout(0.2)
                with self.assertRaises(socket.timeout):
                    client.recv(1)

    def _request_teun_hocks(self, sound_block, blocks_after_functions):
        blocks = " .blocks=0 0 12 20 64 176 196 312 %d 336 0 0 0 360 0 0\n" % sound_block
        functions = "".join(" .funktionen\n ..nr=%d\n" % i for i in range(16))
        with open(os.path.join(self.dir, "lokomotive.cs2"), "w") as fp:
            fp.write("[lokomotive]\nlokomotive\n .name=BR 120 TeunHocks\n"
                     " .uid=0x4002\n .adresse=0x2\n .typ=mfx\n"
                     " .sid=0x2\n .mfxuid=0x73f6de98\n"
                     + (functions + blocks if blocks_after_functions else blocks + functions))
        self.gw = Gateway(self, config_dir=self.dir)
        self.assertEqual(self.gw.bus_recv(), frame_to_can(M_GLEISBOX_ALL_PROTO_ENABLE))
        client = self.gw.connect()
        for data in (b"lokinfo\0", b"BR 120 T"):
            self.gw.bus_send(0x0040bf0b, data)
            self.assertEqual(self.gw.udp_recv(), bytes.fromhex("0040bf0b08") + data)
        return client

    def _check_teun_hocks_stream(self, sound_block, after):
        client = self._request_teun_hocks(sound_block, after)
        self.gw.bus_send(0x0040bf0b, b"eunHocks")
        self.assertEqual(self.gw.bus_recv(), frame_to_can(
            bytes.fromhex("00414b0f08") + b"eunHocks"))
        self.assertEqual(self.gw.udp_recv(), bytes.fromhex("00414b0f08") + b"eunHocks")
        self.assertEqual(self.gw.udp_recv(), bytes.fromhex("0040bf0b08") + b"eunHocks")
        header = self.gw.udp_recv()
        self.assertEqual(header[:5], bytes.fromhex("0042bf0b06"))
        length = int.from_bytes(header[5:9], "big")
        frames = [self.gw.udp_recv() for _ in range((length + 7) // 8)]
        stream = [header] + frames
        self.assertEqual([self.gw.bus_recv(5) for _ in stream],
                         [frame_to_can(frame) for frame in stream])
        prefix = bytes.fromhex("0040bf0b08")
        requests = [prefix + b"lokinfo\0", prefix + b"BR 120 T",
                    bytes.fromhex("00414b0f08") + b"eunHocks", prefix + b"eunHocks"]
        self.assertEqual(split_frames(recv_exact(client, (len(requests) + len(stream)) * 13)),
                         requests + stream)
        padded = b"".join(frame[5:] for frame in frames)
        self.assertEqual(int.from_bytes(header[9:11], "big"), crc_ccitt(padded))
        payload = padded[:length]
        self.assertIn(b" .name=BR 120 TeunHocks\n", payload)
        expected_volume = sound_block + 1 if sound_block else 0
        self.assertIn(
            (b" .mfxAdr\n ..target=2\n ..name=3\n ..addr=324\n ..xcel=178\n"
             b" ..speedtable=179\n ..volume=%d\n ..numfunc=16\n ..func=65\n") % expected_volume,
            payload)
        client.close()
        self.gw.stop()

    def test_sixteen_byte_loco_name_and_blocks_position(self):
        for after in (False, True):
            with self.subTest(blocks_after_functions=after):
                self._check_teun_hocks_stream(300, after)

    def test_lokinfo_for_locomotive_without_sound_block(self):
        for after in (False, True):
            with self.subTest(blocks_after_functions=after):
                self._check_teun_hocks_stream(0, after)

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


@unittest.skipUnless(native_support.native_available(), "native tests need Linux, gcc, zlib and SocketCAN headers")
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


