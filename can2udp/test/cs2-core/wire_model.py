"""Wire-format reference models; these do not execute the C implementation."""

import unittest
import zlib

CAN_ENCAP_SIZE = 13          # 4 byte CAN-ID + 1 byte DLC + 8 byte data
CAN_EFF_FLAG = 0x80000000    # extended frame format flag (SocketCAN)
CAN_EFF_MASK = 0x1FFFFFFF

# from src/cs2-core/cs2-core.c cs2_core_handle_frame(): config change broadcast detection
BC_CHANGE_MASK = 0x1FFFF00
BC_CHANGE_ID = 0x0434700

# from src/cs2-core/cs2-core.c cs2_config_send_stream(): request -> stream CAN-ID
STREAM_CLEAR_RESP = 0xFFFEFFFF
STREAM_SET_CMD = 0x00020000

# from src/cs2-core/cs2-core.c cs2_core_handle_frame(): locally answered config names
LOCAL_CONFIG_NAMES = {b"loks", b"mags", b"gbs", b"fs",
                      b"lokstat", b"magstat", b"gbsstat", b"fsstat"}

# from src/cs2-core/cs2-core.c cs2_config_reassemble(): upper bound for announced stream sizes
MAX_CONFIG_STREAM_SIZE = 4 * 1024 * 1024


def crc_ccitt(data, seed=0xFFFF):
    """CRC-16/CCITT with polynom 0x1021 and seed 0xFFFF.

    Matches CRCCCITT() in src/crc-ccitt.c and the algorithm given in the
    specification (chapter "GUI Informationsuebertragung").
    """
    crc = seed
    for byte in data:
        crc ^= byte << 8
        for _ in range(8):
            if crc & 0x8000:
                crc = ((crc << 1) ^ 0x1021) & 0xFFFF
            else:
                crc = (crc << 1) & 0xFFFF
    return crc


def frame_to_net(can_id, data, dlc=None, filters=()):
    """Model of frame_to_net() in src/cs2-core/gio.c.

    Returns the 13-byte UDP/TCP packet, or None if a filter matches.
    filters: iterable of (mask, id) pairs (only active filters).
    """
    if dlc is None:
        dlc = len(data)
    # filter check happens on the raw can_id (including flags), as in C
    for mask, fid in filters:
        if (can_id & mask) == fid:
            return None
    can_id &= CAN_EFF_MASK
    frame = bytearray(CAN_ENCAP_SIZE)
    frame[0:4] = can_id.to_bytes(4, "big")
    frame[4] = dlc
    frame[5:5 + dlc] = data[:dlc]
    return bytes(frame)


def can_receive_path(can_id, dlc, data, filters=()):
    """Model of the CAN receive path: main() of src/cs2-core/gateway.c forwards every
    EFF frame to UDP and all TCP clients and additionally passes it to
    cs2_core_handle_can_frame() / cs2_core_handle_frame() in src/cs2-core/cs2-core.c.

    Returns ("broadcast", packet) for config change broadcasts (forwarded and
    answered with a config data stream to all TCP clients),
    ("forward", packet) for regular forwarding to UDP and TCP clients,
    or None for frames that are not forwarded.
    """
    if not (can_id & CAN_EFF_FLAG):
        return None  # only EFF frames are valid
    if (can_id & BC_CHANGE_MASK) == BC_CHANGE_ID and dlc == 8:
        return ("broadcast", frame_to_net(can_id, data, dlc, filters))
    return ("forward", frame_to_net(can_id, data, dlc, filters))


def send_tcp_config_data(content, canid, broadcast=False, fill=0):
    """Model of cs2_config_send_stream() in src/cs2-core/cs2-core.c with CRC|COMPRESSED.

    Returns the list of 13-byte TCP frames: one start frame (DLC 6, or
    DLC 7 with fill byte for broadcasts) followed by DLC 8 data frames.
    """
    deflated = zlib.compress(content)  # zlib format, wbits 15 - as in C
    out = len(content).to_bytes(4, "big") + deflated
    padded = out + b"\x00" * ((-len(out)) % 8)
    crc = crc_ccitt(padded)
    stream_id = (canid & STREAM_CLEAR_RESP) | STREAM_SET_CMD

    header = bytearray(CAN_ENCAP_SIZE)
    header[0:4] = stream_id.to_bytes(4, "big")
    header[4] = 7 if broadcast else 6
    header[5:9] = len(out).to_bytes(4, "big")
    header[9:11] = crc.to_bytes(2, "big")
    if broadcast:
        header[11] = fill
    frames = [bytes(header)]

    for i in range(0, len(padded), 8):
        frame = bytearray(CAN_ENCAP_SIZE)
        frame[0:4] = stream_id.to_bytes(4, "big")
        frame[4] = 8
        frame[5:13] = padded[i:i + 8]
        frames.append(bytes(frame))
    return frames


def frame_to_can(packet):
    """Model of frame_to_can() in src/cs2-core/gio.c.

    Converts a 13-byte UDP/TCP packet into a SocketCAN frame tuple
    (can_id, dlc, data). The CAN-ID is masked to 29 bit and the EFF flag
    is set. The pacing logic (TIME_WAIT_US) is not modelled.
    """
    can_id = (int.from_bytes(packet[0:4], "big") & CAN_EFF_MASK) | CAN_EFF_FLAG
    dlc = packet[4]
    return (can_id, dlc, bytes(packet[5:13]))


def udp_receive_path(packet, filters=()):
    """Model of the UDP receive path in main() of src/cs2-core/gateway.c.

    Returns ("can", frame) for every valid packet or None for packets that
    are not exactly 13 bytes long.
    """
    if len(packet) != CAN_ENCAP_SIZE:
        return None
    return ("can", frame_to_can(packet))


def check_data(frame):
    """Model of the logical processing of cs2_core_handle_frame() in
    src/cs2-core/cs2-core.c (formerly check_data() in src/can2lan.c).

    The gateway forwards every received frame; the core additionally answers
    requests. Takes a 13-byte TCP frame and returns (answered, frame_out):
    answered is True if the core handles the frame locally (config data
    request for a name served by can2lan, copy request, config stream of an
    initiated copy request), frame_out is the frame as forwarded by the
    gateway afterwards.

    Modelled branches (verified against the C code):
    - 0x40 config data request: ack with response bit set in a copy; the
      names loks, mags, gbs, gbs-N, fs, lokstat, magstat, gbsstat, fsstat
      and the copy request 0x0040af7e are answered locally, every other
      name is only acknowledged. The original request is forwarded to CAN.
    - 0x42 config data stream: a broadcast start (DLC 7) accepts the sender
      hash; the copy response uses 0x0300. This stateless model cannot
      determine whether a data frame belongs to an active broadcast.
    - everything else (including 0x30/0x31 pings): forwarded unchanged.
    """
    out = bytearray(frame)
    canid = int.from_bytes(frame[0:4], "big")
    cmd = canid & 0xFFFF0000
    if cmd == 0x00400000:
        if frame[4] != 8:
            return False, bytes(out)
        if canid == 0x0040AF7E:
            return True, bytes(out)
        name = bytes(frame[5:13]).split(b"\x00")[0]
        if name in LOCAL_CONFIG_NAMES or name.startswith(b"gbs-"):
            return True, bytes(out)
        return False, bytes(out)
    if cmd == 0x00420000:
        return frame[4] == 7 or (canid & 0xFFFF) == 0x0300, bytes(out)
    return False, bytes(out)


class ReassembleData:
    """Model of cs2_config_reassemble() in src/cs2-core/cs2-core.c (stream reception).

    Implements the announced-length checks, the DLC abort rule and the
    CRC verification of cs2_config_write(). Returns the inflated content on
    success, None while the stream is in progress, and raises
    StreamAborted on any protocol violation.
    """

    class StreamAborted(Exception):
        pass

    def __init__(self):
        self.active = False
        self.deflated_size = 0
        self.crc = 0
        self.buf = bytearray()
        self.stream_hash = None

    def feed(self, packet):
        can_id = int.from_bytes(packet[0:4], "big")
        dlc = packet[4]
        if (can_id & 0xFFFF0000) != 0x00420000:
            return None
        hash_value = can_id & 0xFFFF
        if self.active and hash_value != self.stream_hash:
            return None
        if (dlc == 6 and hash_value == 0x0300) or dlc == 7:
            # stream start: announced deflated size and CRC
            self.deflated_size = int.from_bytes(packet[5:9], "big")
            self.crc = int.from_bytes(packet[9:11], "big")
            if self.deflated_size > MAX_CONFIG_STREAM_SIZE:
                self._abort()
                raise self.StreamAborted("announced deflated size exceeds limit")
            self.active = True
            self.stream_hash = hash_value
            self.buf = bytearray()
            return None
        if dlc == 8 and self.active:
            self.buf.extend(packet[5:13])
            if len(self.buf) >= self.deflated_size:
                self.active = False
                return self._finish()
            return None
        if self.active:
            self._abort()
            raise self.StreamAborted(f"unexpected DLC {dlc}")
        return None

    def _abort(self):
        self.active = False
        self.buf = bytearray()

    def _finish(self):
        # cs2_config_write(): verify CRC before inflating and writing
        if crc_ccitt(bytes(self.buf)) != self.crc:
            raise self.StreamAborted("CRC mismatch")
        inflated_size = int.from_bytes(self.buf[:4], "big")
        try:
            decompressor = zlib.decompressobj()
            content = decompressor.decompress(bytes(self.buf[4:self.deflated_size]))
        except zlib.error as exc:
            raise self.StreamAborted("invalid compressed data") from exc
        if not decompressor.eof or decompressor.unused_data or len(content) != inflated_size:
            raise self.StreamAborted("incomplete stream or size mismatch")
        return content


class TcpRxBuf:
    """Model of struct tcp_rx_buf / tcp_rx_feed / tcp_rx_reset in can2lan.c."""

    def __init__(self):
        self.data = bytearray()

    def reset(self):
        self.data = bytearray()

    def feed(self, data):
        """Append data, return list of complete 13-byte frames."""
        self.data.extend(data)
        frames = []
        while len(self.data) >= CAN_ENCAP_SIZE:
            frames.append(bytes(self.data[:CAN_ENCAP_SIZE]))
            del self.data[:CAN_ENCAP_SIZE]
        return frames


def make_frames(count):
    """Build count frames; frame i has bytes i*13+k (deterministic content)."""
    return bytes((i * CAN_ENCAP_SIZE + k) & 0xFF
                 for i in range(count)
                 for k in range(CAN_ENCAP_SIZE))




















