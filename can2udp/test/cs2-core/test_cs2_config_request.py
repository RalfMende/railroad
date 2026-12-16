"""Tests for the corresponding cs2-core C source file."""

from wire_model import *
from native_support import *
import native_support

setUpModule = native_support.setUpModule
tearDownModule = native_support.tearDownModule


def add_track_page_id(config_dir):
    path = os.path.join(config_dir, "gleisbild.cs2")
    with open(path, "rb") as fp:
        content = fp.read()
    marker = b"seite\n .name=karben"
    if marker not in content:
        raise AssertionError("expected karben track page in fixture")
    with open(path, "wb") as fp:
        fp.write(content.replace(marker, b"seite\n .id=0\n .name=karben", 1))


@unittest.skipUnless(native_support.native_available(), "native tests need Linux, gcc, zlib and SocketCAN headers")
class TestNativeStatusStreams(unittest.TestCase):
    def setUp(self):
        self.temp_dir = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp_dir.cleanup)
        self.config_dir = os.path.join(self.temp_dir.name, "config")
        shutil.copytree(CONFIG_DIR, self.config_dir)
        add_track_page_id(self.config_dir)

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
        self.assertEqual(start, frame_to_can(M_GLEISBOX_ALL_PROTO_ENABLE))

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
        self.assertEqual(start, frame_to_can(M_GLEISBOX_ALL_PROTO_ENABLE))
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
                add_track_page_id(config_dir)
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
                self.assertEqual(start, frame_to_can(M_GLEISBOX_ALL_PROTO_ENABLE))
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
        self.assertEqual(start, frame_to_can(M_GLEISBOX_ALL_PROTO_ENABLE))

        client = gw.connect()
        request = bytes([0x00, 0x40, 0x12, 0x34, 0x08]) + b"magstat\0"
        client.sendall(request)
        ack = recv_exact(client, 13)
        self.assertEqual(ack, bytes([0x00, 0x41]) + request[2:])
        self.assertEqual(gw.bus_recv(), frame_to_can(request))
        self.assertEqual(gw.bus_recv_packet(), ack)
        header = recv_exact(client, 13, timeout=60)
        self.assertEqual(gw.bus_recv_packet(), header)
        self.assertEqual(header[:2], b"\x00\x42")
        stream_length = int.from_bytes(header[5:9], "big")
        self.assertGreater(stream_length, 0x8000)
        padded_length = (stream_length + 7) & ~7
        stream = bytearray()
        periodic = (M_BOOTLOADER_CAN_BOUND, M_SOFTWARE_VERSION_REQUEST_MEMBER_PING)
        while len(stream) < padded_length:
            frame = recv_exact(client, 13, timeout=180)
            if frame in periodic:
                self.assertEqual(gw.bus_recv_packet(), frame)
                continue
            self.assertEqual(frame[4], 8)
            self.assertEqual(gw.bus_recv_packet(), frame)
            stream.extend(frame[5:13])
        content = zlib.decompress(stream[4:stream_length])
        self.assertEqual(content.count(b"artikel\n"), 16000)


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
        self.gw = Gateway(self, args=("-s",) if slave else (), config_dir=self.dir)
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

    def test_empty_range_and_malformed_range_recovery(self):
        names = ["Zug A"]
        self.start_gateway(names)
        self.check_range(names, 0, 0)
        for data in (b"0 \0\0\0\0\0\0", b"0 -1\0\0\0\0", b"0 1x\0\0\0\0",
                     b"0 1\0x\0\0\0"):
            with self.subTest(data=data):
                self.send_can_request(0x00404711, b"loknamen")
                request = bytes.fromhex("0040471108") + data
                self.gw.bus_send(0x00404711, data)
                self.assertEqual(self.gw.udp_recv(), request)
                for client in self.clients:
                    self.assertEqual(recv_exact(client, 13), request)
                self.assertIsNone(self.gw.bus_recv(0.2))
                self.assertIsNone(self.gw.udp_recv(0.2))
        self.check_range(names, 0, 1)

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
        self.assertEqual(self.gw.bus_recv_packet(), bytes.fromhex("0041471108") + b"lokliste")

        header = recv_exact(client, 13, timeout=60)
        self.assertEqual(self.gw.bus_recv_packet(), header)
        self.assertEqual(header[:5], bytes.fromhex("0042471107"))
        length = int.from_bytes(header[5:9], "big")
        padded_length = (length + 7) & ~7
        self.assertGreater(padded_length // 8 * 13, TCP_TX_QUEUE_MAX)
        frames = []
        periodic = (M_BOOTLOADER_CAN_BOUND, M_SOFTWARE_VERSION_REQUEST_MEMBER_PING)
        for _ in range(padded_length // 8):
            frame = recv_exact(client, 13, timeout=180)
            while frame in periodic:
                self.assertEqual(self.gw.bus_recv_packet(), frame)
                frame = recv_exact(client, 13, timeout=180)
            self.assertEqual(self.gw.bus_recv_packet(), frame)
            frames.append(frame)
        self.assertTrue(all(frame[:5] == bytes.fromhex("0042471108") for frame in frames))
        payload = b"".join(frame[5:] for frame in frames)
        self.assertEqual(int.from_bytes(header[9:11], "big"), crc_ccitt(payload))
        expected = b"[lokliste]\n .dv=0\n" + b"".join(
            (" .idx=%d\n .llindex=%d\n .name=%s\n" % (i, i, name)).encode()
            for i, name in enumerate(names)
        )
        self.assertEqual(payload[:length], expected)
        self.assertEqual(payload[length:], b"\0" * (padded_length - length))

    def test_name_request_survives_disconnect_and_answers_all_clients(self):
        self.start_gateway(["Zug A"])
        client = self.clients[0]
        request = bytes.fromhex("0040471108") + b"loknamen"
        client.sendall(request)
        initial_ack = bytes.fromhex("0041471108") + b"loknamen"
        self.assertEqual(recv_exact(client, 13), initial_ack)
        self.assertEqual(self.gw.bus_recv(), frame_to_can(request))
        self.assertEqual(self.gw.bus_recv_packet(), initial_ack)
        client.close()

        marker = seq_frame(123)
        self.clients[1].sendall(marker)
        self.assertEqual(self.gw.bus_recv(), frame_to_can(marker))
        replacement = self.gw.connect()
        followup = bytes.fromhex("0040471108") + b"0 1\0\0\0\0\0"
        replacement.sendall(followup)
        self.assertEqual(self.gw.bus_recv(), frame_to_can(followup))
        ack = bytes.fromhex("0041471108") + followup[5:]
        content = b"[lokomotive]\nlok\n .nr=0\n .name=Zug A\nnumloks\n .wert=1\n"
        padded = content.ljust((len(content) + 7) // 8 * 8, b"\0")
        header = (bytes.fromhex("0042471106") + len(content).to_bytes(4, "big")
                  + crc_ccitt(padded).to_bytes(2, "big") + bytes(2))
        stream = [header] + [
            bytes.fromhex("0042471108") + padded[i:i + 8]
            for i in range(0, len(padded), 8)
        ]
        self.assertEqual(recv_exact(self.clients[1], 13), bytes.fromhex("0041471108") + b"loknamen")
        for recipient in (replacement, self.clients[1]):
            self.assertEqual(recv_exact(recipient, 13), ack)
            self.assertEqual(split_frames(recv_exact(recipient, len(stream) * 13)), stream)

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

    def test_ms2_unnumbered_functions_and_mfx_name_can_be_served(self):
        with open(os.path.join(self.dir, "lokomotive.cs2"), "w") as fp:
            fp.write("[lokomotive]\nlokomotive\n .name=MS2\n .uid=0x4005\n"
                     " .adresse=0x3c\n .typ=mfx\n .mfxuid=0x73f4865b\n"
                     " .funktionen\n ..typ=1\n .funktionen\n ..typ=5\n"
                     " .funktionen_2\n ..typ2=18\n"
                     " .mfxAdr\n ..target=2\n ..name3\n ..addr=2\n"
                     " ..xcel=178\n ..speedtable=179\n ..volume=301\n"
                     " ..numfunc=0\n ..func=65\n")
        self.gw = Gateway(self, config_dir=self.dir)
        self.assertEqual(self.gw.bus_recv(), frame_to_can(M_GLEISBOX_ALL_PROTO_ENABLE))
        self.clients = [self.gw.connect(), self.gw.connect()]
        for data in (b"lokinfo\0", b"MS2\0\0\0\0\0"):
            self.gw.bus_send(0x00404711, data)
            wire = bytes.fromhex("0040471108") + data
            self.assertEqual(self.gw.udp_recv(), wire)
            for client in self.clients:
                self.assertEqual(recv_exact(client, 13), wire)
        wire = bytes.fromhex("0040471108") + bytes(8)
        ack = bytes.fromhex("00414b0f08") + bytes(8)
        self.gw.bus_send(0x00404711, bytes(8))
        self.assertEqual(self.gw.bus_recv(), frame_to_can(ack))
        self.assertEqual(self.gw.udp_recv(), ack)
        self.assertEqual(self.gw.udp_recv(), wire)
        for client in self.clients:
            self.assertEqual(recv_exact(client, 26), ack + wire)
        header = self.gw.udp_recv()
        self.assertEqual(header[:5], bytes.fromhex("0042471106"))
        length = int.from_bytes(header[5:9], "big")
        frames = [header] + [self.gw.udp_recv() for _ in range((length + 7) // 8)]
        self.assertEqual([self.gw.bus_recv(5) for _ in frames], [frame_to_can(f) for f in frames])
        payload = b"".join(frame[5:] for frame in frames[1:])
        self.assertEqual(int.from_bytes(header[9:11], "big"), crc_ccitt(payload))
        self.assertIn(b" .adresse=0x5\n", payload)
        self.assertNotIn(b" .adresse=0x3c\n", payload)
        self.assertIn(b" .fkt\n ..nr=0\n ..typ=1\n", payload)
        self.assertIn(b" .fkt\n ..nr=1\n ..typ=5\n", payload)
        self.assertIn(b" .fkt2\n ..nr2=16\n ..typ2=18\n", payload)
        self.assertIn(b" ..name=3\n", payload)

    def test_info_streams_use_startup_snapshot(self):
        loco = ("[lokomotive]\nlokomotive\n .name=lokliste Express\n .uid=0x4005\n"
                " .adresse=0x3c\n .sid=0x9\n .typ=mfx\n .mfxuid=0x1234\n .av=25\n"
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
                "lokomotive\n .name=187 004-7\n .uid=0x4007\n .typ=mfx\n"
                " .blocks=0 0 12 16 24 100 124 204 196 0 0 0 0 0 0 0\n"
                " .funktionen\n ..nr=0\n ..typ=1\n"
                " .funktionen_2\n ..nr=16\n ..typ=12\n"
                " .prg\n ..adresse=100\n ..sid=3\n")
        loco += ("lokomotive\n .name=DCC\n .uid=0xc006\n .adresse=0x3c\n"
                 " .sid=0x9\n .typ=dcc\n .future=keep\n")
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
        self.assertIn(b" .adresse=0x5\n", info)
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
        self.assertIn(b" .adresse=0x7\n", info)
        self.assertIn(
            b" .mfxAdr\n ..target=2\n ..name=3\n ..addr=216\n ..xcel=102\n"
            b" ..speedtable=103\n ..volume=197\n ..numfunc=1\n ..func=25\n", info)

        request(b"maginfo\0")
        request(b"1 2\0\0\0\0\0", ack=True)
        info = stream()
        self.assertIn(b" .name=Weiche 1\n", info)
        self.assertNotIn(b" .name=Weiche 3\n", info)

        client = self.clients[0]
        saved_loco = loco.replace("[lokomotive]\n", "[lokomotive]\nsession\n .id=1\n", 1)
        saved_loco = saved_loco.replace(" .adresse=0x3c\n .sid=0x9\n .typ=mfx\n",
                                        " .adresse=0x5\n .sid=0x5\n .typ=mfx\n")
        saved_loco = saved_loco.replace("lokomotive\n .name=260 417-1 DB\n",
                                        "lokomotive\n .sid=0x6\n .name=260 417-1 DB\n")
        saved_loco = saved_loco.replace("lokomotive\n .name=187 004-7\n",
                                        "lokomotive\n .adresse=0x7\n .sid=0x7\n"
                                        " .name=187 004-7\n")
        for name, content in ((b"loks", saved_loco.encode()), (b"mags", magnets.encode())):
            wire = bytes.fromhex("0040123408") + name.ljust(8, b"\0")
            client.sendall(wire)
            ack = bytes.fromhex("0041123408") + wire[5:]
            self.assertEqual(recv_exact(client, 13), ack)
            expected = model_config_stream(content, 0x00401234)
            self.assertEqual(split_frames(recv_exact(client, len(expected) * 13, timeout=10)), expected)
            self.assertEqual(self.gw.udp_recv(), ack)
            self.assertEqual([self.gw.udp_recv() for _ in expected], expected)
            self.assertEqual(self.gw.bus_recv(), frame_to_can(wire))
            self.assertEqual(self.gw.bus_recv_packet(), ack)
            self.assertEqual([self.gw.bus_recv_packet() for _ in expected], expected)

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

    def test_maginfo_responses_are_distributed_to_all_network_clients(self):
        self.start_gateway(["Zug A"])
        client, other = self.clients
        prefix = bytes.fromhex("0040bf0b08")
        ack = bytes.fromhex("00414b0f08") + b"1 1\0\0\0\0\0"

        def verify_stream():
            self.assertEqual(self.gw.udp_recv(), ack)
            self.assertEqual(self.gw.bus_recv_packet(), ack)
            header = self.gw.udp_recv()
            self.assertEqual(header[:5], bytes.fromhex("0042bf0b06"))
            count = (int.from_bytes(header[5:9], "big") + 7) // 8
            frames = [header] + [self.gw.udp_recv() for _ in range(count)]
            self.assertEqual([self.gw.bus_recv_packet() for _ in frames], frames)
            self.assertIn(b" .id=1\n", b"".join(frame[5:] for frame in frames[1:]))
            expected = ack + b"".join(frames)
            self.assertEqual(recv_exact(client, len(expected)), expected)
            self.assertEqual(recv_exact(other, len(expected)), expected)

        client.sendall(prefix + b"maginfo\0")
        self.assertEqual(self.gw.bus_recv(), frame_to_can(prefix + b"maginfo\0"))
        client.sendall(prefix + b"1 1\0\0\0\0\0")
        self.assertEqual(self.gw.bus_recv(), frame_to_can(prefix + b"1 1\0\0\0\0\0"))
        verify_stream()

        for data in (b"maginfo\0", b"1 1\0\0\0\0\0"):
            self.gw.udp_send(prefix + data)
            self.assertEqual(self.gw.bus_recv(), frame_to_can(prefix + data))
        verify_stream()

