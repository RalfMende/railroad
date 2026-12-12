## CAN Gateway

This Git (OpenWRT feed) contains files to exchange data between CAN and LAN:

- can2udp only transfers CAN frames to UDP and vice versa
- can2lan does the same as can2udp, but also listen on TCP

can2udp is working fine with Rocrail and Gleisbox (60113). The can2lan aims
to emulate the CS2 CAN2LAN protocol more closely.

The can2lan TCP listeners allow an immediate restart after connected clients
have been disconnected. When upgrading from an older version, the first
restart may still have to wait for existing TCP connections to leave TIME_WAIT.

MS2 firmware, language and locomotive database updates are not supported;
in master mode the core does not answer their version requests. CAN requests are still
forwarded to UDP and TCP clients. Whether an MS2 completes registration
without those answers has not yet been verified on real hardware.

In master mode, locomotive and magnet configuration files are loaded at
startup and retained in memory. MS2 `loknamen`, `lokliste`, `lokinfo` and
`maginfo`, and complete `loks` and `mags` responses use this snapshot.
Changes made directly to the files become visible after a restart; newly
registered mfx locomotives are added to the snapshot and persisted.
`lokinfo` for an mfx locomotive is not sent unless its configuration includes
the complete `.mfxAdr` data. The current mfx import does not obtain those
addresses. MS2 compatibility of these responses still requires hardware tests.

The master GUI UID, hash and software version are temporary trace values; do
not connect this master to the same digital system, including via a gateway,
as the CS2 from which the trace was recorded.

The programm ist based on:
http://streaming.maerklin.de/public-media/cs2/cs2CAN-Protokoll-2_0.pdf

The other files are for testing or pre-alpha state.

### Using
```
Usage: can2udp -l <port> -d <port> -i <can interface>
   Version 0.93

         -l <port>           listening UDP port for the server - default 15731
         -d <port>           destination UDP port for the server - default 15730
         -b <broadcast_addr> broadcast address - default 255.255.255.255
         -i <can int>        can interface - default can0
         -f                  running in foreground
         -v                  verbose output (in foreground)
```
```
Usage: can2lan -c <config_dir> -u <udp_port> -t <tcp_port> -d <udp_dest_port> -i <can interface>
   Version 1.85

         -c <config_dir>     set the config directory
         -u <port>           listening UDP port for the server - default 15731
         -t <port>           listening TCP port for the server - default 15731
         -s <port>           second listening TCP server port - default 15732
         -d <port>           destination UDP port for the server - default 15730
         -b <bcast_addr/int> broadcast address or interface - default 255.255.255.255/br-lan
         -i <can int>        CAN interface - default can0
         -k                  use a connected CAN member as config source
         -g                  send peridoic CAN member ping
         -T                  timeout starting can2lan in sec - default 10 sec
         -m                  doing MS1 workaround - default: don't do it
         -x                  excluding mask/filter CAN->LAN e.g. "0x00FF0000 0x00170000"
         -f                  running in foreground
         -v                  verbose output (in foreground)

```

### Using under Debian/Ubuntu

To compile can2udp under Debian/Ubuntu you need to install some libs:
```
sudo apt install zlib1g-dev libpcap-dev
cd src
make
```


