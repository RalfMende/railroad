"""Tests for the corresponding cs2-core C source file."""

from wire_model import *
from native_support import *
import native_support

setUpModule = native_support.setUpModule
tearDownModule = native_support.tearDownModule

class TestConfigDataStream(unittest.TestCase):
    """Config data stream CAN -> TCP (cs2_config_send_stream_data)."""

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
    """Config data stream reception TCP -> file (cs2_config_reassemble)."""

    CONTENT = b"[lokomotive]\nname\n .name=BR 140\n"

    def _stream_frames(self, content=CONTENT, canid=0x00424B0F):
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
        header[0:4] = (0x00424B0F).to_bytes(4, "big")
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

    def test_config_file_path_is_bounded_and_confined(self):
        with open(os.path.join(self.dir, "lokomotive.cs2"), "wb") as fp:
            fp.write(b"[lokomotive]\n")
        outside = os.path.join(os.path.dirname(self.dir), "outside.cs2")
        with open(outside, "wb") as fp:
            fp.write(b"outside")
        self.addCleanup(lambda: os.path.exists(outside) and os.unlink(outside))

        self.assertEqual(self.send([], name=b"lokomotive.cs2"), 0)
        self.assertEqual(self.send([], name=b"../outside.cs2"), -1)
        self.assertEqual(self.send([], name=b"a" * 2048), -1)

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

    def test_uncompressed_stream_uses_same_framing(self):
        for content in (b"", b"x", b"12345678", b"123456789"):
            for broadcast in (False, True):
                with self.subTest(length=len(content), broadcast=broadcast):
                    self.write("lokomotive.cs2", content)
                    c = Client(self)
                    flags = CRC | (BCCHANGE if broadcast else 0)
                    self.assertEqual(self.send([c], flags=flags, fill=0x75), 0)
                    padded = content.ljust((len(content) + 7) // 8 * 8, b"\0")
                    header = (bytes.fromhex("00421234") + bytes([7 if broadcast else 6])
                              + len(content).to_bytes(4, "big")
                              + crc_ccitt(padded).to_bytes(2, "big")
                              + bytes([0x75 if broadcast else 0, 0]))
                    frames = [header] + [bytes.fromhex("0042123408") + padded[i:i + 8]
                                         for i in range(0, len(padded), 8)]
                    pump([c], len(frames) * 13)
                    self.assertEqual(split_frames(bytes(c.received)), frames)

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
class TestNativeStreamSenderInput(LibTestCase):
    def send_data(self, data, length, batch, flags=0, fail=None):
        calls = []

        @native_support.CONFIG_SEND_CALLBACK
        def send(_arg, destination, frame, size):
            calls.append((destination, ctypes.string_at(frame, size)))
            return -1 if fail and fail(destination, len(calls)) else 0

        destinations = (ctypes.c_int * 2)(1, 2)
        buffer = ctypes.create_string_buffer(data) if data is not None else None
        result = native_support.LIB.cs2_config_send_stream_data(
            buffer, length, 0x00401234, destinations, len(destinations), flags, 0,
            batch, send, None)
        return result, calls

    def test_batch_size_boundaries_and_invalid_input(self):
        data = b"123456789"
        padded = data.ljust(16, b"\0")
        header = (bytes.fromhex("0042123406") + len(data).to_bytes(4, "big")
                  + crc_ccitt(padded).to_bytes(2, "big") + b"\0\0")
        frames = [header] + [bytes.fromhex("0042123408") + padded[i:i + 8]
                             for i in (0, 8)]
        for batch, sizes in ((1, [13, 13, 13]), (107, [13, 26])):
            with self.subTest(batch=batch):
                result, calls = self.send_data(data, len(data), batch)
                self.assertEqual(result, 0)
                for destination in (1, 2):
                    packets = [packet for target, packet in calls if target == destination]
                    self.assertEqual([len(packet) for packet in packets], sizes)
                    self.assertEqual(split_frames(b"".join(packets)), frames)
        for batch in (-1, 0, 108):
            with self.subTest(invalid_batch=batch):
                result, calls = self.send_data(data, len(data), batch)
                self.assertEqual(result, -1)
                self.assertEqual(calls, [])
        data = bytes(range(256)) * 3 + bytes(range(96))
        result, calls = self.send_data(data, len(data), 107)
        self.assertEqual(result, 0)
        for destination in (1, 2):
            packets = [packet for target, packet in calls if target == destination]
            self.assertEqual([len(packet) for packet in packets], [13, 107 * 13, 13])
            frames = split_frames(b"".join(packets))
            self.assertEqual(b"".join(frame[5:] for frame in frames[1:]), data)
        result, calls = self.send_data(None, 0, 1)
        self.assertEqual(result, 0)
        self.assertEqual(calls, [
            (destination, bytes.fromhex("004212340600000000ffff0000"))
            for destination in (1, 2)
        ])
        result, calls = self.send_data(None, 1, 1)
        self.assertEqual(result, -1)
        self.assertEqual(calls, [])

    def test_compressed_data_size_limit(self):
        data = b"x" * MAX_CONFIG_STREAM_SIZE
        result, calls = self.send_data(data, len(data), 107, flags=COMPRESSED)
        self.assertEqual(result, 0)
        for destination in (1, 2):
            frames = split_frames(b"".join(packet for target, packet in calls if target == destination))
            length = int.from_bytes(frames[0][5:9], "big")
            payload = b"".join(frame[5:] for frame in frames[1:])
            self.assertEqual(int.from_bytes(frames[0][9:11], "big"), crc_ccitt(payload))
            self.assertEqual(int.from_bytes(payload[:4], "big"), len(data))
            self.assertEqual(zlib.decompress(payload[4:length]), data)
        result, calls = self.send_data(data + b"x", len(data) + 1, 1, flags=COMPRESSED)
        self.assertEqual(result, -1)
        self.assertEqual(calls, [])

    def test_failed_destination_does_not_stop_other_destination(self):
        data = b"123456789"
        for failed_call in (1, 2):
            with self.subTest(failed_call=failed_call):
                result, calls = self.send_data(
                    data, len(data), 1,
                    fail=lambda destination, call: destination == 1 and call == failed_call)
                self.assertEqual(result, -1)
                self.assertEqual(len([packet for target, packet in calls if target == 1]), failed_call)
                frames = split_frames(b"".join(packet for target, packet in calls if target == 2))
                self.assertEqual(len(frames), 3)
                self.assertEqual(frames[0][:5], bytes.fromhex("0042123406"))
                self.assertEqual(b"".join(frame[5:] for frame in frames[1:]), data.ljust(16, b"\0"))


@unittest.skipUnless(native_support.native_available(), "native tests need Linux, gcc, zlib and SocketCAN headers")
class TestNativeStreamReception(StreamReceptionFixture, LibTestCase):
    def test_encoding_change_aborts_and_releases_stream(self):
        frames = self.frames()
        self.assertEqual(self.feed(frames[:1]), [1])
        with quiet_stderr():
            result = native_support.LIB.test_config_reassemble_raw(
                ctypes.byref(self.cfg), frames[1])
        self.assertEqual(result, 0)
        self.assertFalse(self.cfg.start or self.cfg.stream)
        self.assertFalse(self.cfg.stream_data or self.cfg.decoded_data)
        self.assertEqual(self.content(), self.ORIGINAL)
        self.feed(frames)
        self.assertEqual(self.content(), self.CONTENT)

    def test_invalid_encoding_aborts_and_receiver_recovers(self):
        frames = self.frames()
        for encoding in (-1, 2):
            with self.subTest(encoding=encoding):
                self.assertEqual(self.feed(frames[:1]), [1])
                with quiet_stderr():
                    result = native_support.LIB.test_config_reassemble_encoding(
                        ctypes.byref(self.cfg), frames[1], encoding)
                self.assertEqual(result, 0)
                self.assertFalse(self.cfg.start or self.cfg.stream)
                self.assertFalse(self.cfg.stream_data or self.cfg.decoded_data)
                self.assertEqual(self.content(), self.ORIGINAL)
        self.feed(frames)
        self.assertEqual(self.content(), self.CONTENT)

    def test_compressed_header_requires_length_prefix_and_valid_zlib(self):
        for length in range(4):
            with self.subTest(length=length):
                header = bytearray(self.frames()[0])
                header[5:9] = length.to_bytes(4, "big")
                self.assertEqual(self.feed([bytes(header)]), [0])
                self.assertFalse(self.cfg.start or self.cfg.stream)
                self.assertFalse(self.cfg.stream_data or self.cfg.decoded_data)
                self.assertEqual(self.content(), self.ORIGINAL)
        self.assertEqual(self.feed(self.compressed_frames(b"", 0))[-1], 0)
        self.assertFalse(self.cfg.stream_data or self.cfg.decoded_data)
        self.assertEqual(self.content(), self.ORIGINAL)
        self.feed(self.frames())
        self.assertEqual(self.content(), self.CONTENT)

    def test_uncompressed_stream_roundtrip_and_crc_failure(self):
        for content in (b"", b"x", b"12345678", b"123456789"):
            for dlc in (6, 7):
                with self.subTest(length=len(content), dlc=dlc):
                    padded = content.ljust((len(content) + 7) // 8 * 8, b"\0")
                    header = (bytes.fromhex("00424b0f") + bytes([dlc])
                              + len(content).to_bytes(4, "big")
                              + crc_ccitt(padded).to_bytes(2, "big") + b"\0\0")
                    frames = [header] + [bytes.fromhex("00424b0f08") + padded[i:i + 8]
                                         for i in range(0, len(padded), 8)]
                    with quiet_stderr():
                        results = [native_support.LIB.test_config_reassemble_raw(
                            ctypes.byref(self.cfg), frame) for frame in frames]
                    self.assertTrue(all(results))
                    self.assertEqual(self.content(), content)
                    bad_header = bytearray(header)
                    bad_header[9] ^= 1
                    with quiet_stderr():
                        results = [native_support.LIB.test_config_reassemble_raw(
                            ctypes.byref(self.cfg), frame)
                            for frame in [bytes(bad_header)] + frames[1:]]
                    self.assertEqual(results[-1], 0)
                    self.assertEqual(self.content(), content)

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

    def test_successful_copy_requests_next_config(self):
        peer = self.start_copy()
        self.assertEqual(self.feed(self.frames())[-1], 1)
        self.assertEqual(self.content(), self.CONTENT)
        self.assertEqual(recv_exact(peer, 13),
                         bytes.fromhex("00404b0f08") + b"mags\0\0\0\0")
        self.assertEqual(self.cfg.state, 1)
        self.assertEqual(self.cfg.next, 2)

    def test_copy_uses_its_own_hash_for_requests_and_responses(self):
        self.cfg.guihash = 0x634A
        peer = self.start_copy()
        frames = model_config_stream(self.CONTENT, 0x0042634A)
        self.assertEqual(self.feed(frames)[-1], 1)
        self.assertEqual(self.content(), self.CONTENT)
        self.assertEqual(recv_exact(peer, 13), bytes.fromhex("0040634a08") + b"mags\0\0\0\0")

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
        self.assertEqual([gw.udp_recv() for _ in expected], expected)
        for client in clients:
            self.assertEqual(split_frames(recv_exact(client, (len(expected) + 1) * 13)),
                             [forwarded] + expected)

    def test_core_copy_requests_next_config_after_stream(self):
        config_dir = tempfile.mkdtemp(prefix="can2lan-core-copy-")
        self.addCleanup(shutil.rmtree, config_dir, True)
        shutil.copytree(CONFIG_DIR, config_dir, dirs_exist_ok=True)
        gw = Gateway(self, args=("-k",), config_dir=config_dir)
        self.assertIsNotNone(gw.bus_recv())
        client = gw.connect()
        client.sendall(M_MASTER_PING_ANSWER)
        first_request = bytes.fromhex("00404b0f08") + b"loks\0\0\0\0"
        self.assertEqual(recv_exact(client, 13), first_request)
        self.assertEqual(gw.bus_recv(), frame_to_can(M_MASTER_PING_ANSWER))
        self.assertEqual(gw.bus_recv_packet(), first_request)
        self.assertEqual(gw.udp_recv(), first_request)

        raw = b"[lokliste]\n" + b"x" * 50
        padded = raw.ljust((len(raw) + 7) // 8 * 8, b"\0")
        broadcast = ([bytes.fromhex("0042030007") + len(raw).to_bytes(4, "big")
                      + crc_ccitt(padded).to_bytes(2, "big") + b"\0\0"]
                     + [bytes.fromhex("0042030008") + padded[i:i + 8]
                        for i in range(0, len(padded), 8)])
        for frame in broadcast:
            gw.bus_send(int.from_bytes(frame[:4], "big"), frame[5:], frame[4])
        self.assertEqual([gw.udp_recv() for _ in broadcast], broadcast)
        self.assertEqual(split_frames(recv_exact(client, len(broadcast) * 13)), broadcast)
        self.assertFalse(os.path.exists(os.path.join(config_dir, "broadcast_update.cs2")))

        content = b"[lokomotive]\n .name=copied\n"
        frames = model_config_stream(content, 0x00424B0F)
        client.sendall(b"".join(frames))
        next_request = bytes.fromhex("00404b0f08") + b"mags\0\0\0\0"
        self.assertEqual(recv_exact(client, 13), next_request)
        self.assertEqual([gw.bus_recv() for _ in frames], [frame_to_can(f) for f in frames])
        self.assertEqual(gw.bus_recv_packet(), next_request)
        self.assertEqual(gw.udp_recv(), next_request)
        with open(os.path.join(config_dir, "lokomotive.cs2"), "rb") as fp:
            self.assertEqual(fp.read(), content)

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

