## CAN Gateway

This Git (OpenWRT feed) contains files to exchange data between CAN and LAN:

- can2udp only transfers CAN frames to UDP and vice versa
- can2lan is the gateway from the repository's master branch
- cs2-core contains the separate, actively developed CS2 emulation and gateway

can2udp is working fine with Rocrail and Gleisbox (60113). The can2lan aims
to emulate the CS2 CAN2LAN protocol more closely.

The cs2-core TCP listeners allow an immediate restart after connected clients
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
For mfx function icons, `cs2-core -x cs2` selects the older CS2 mapping;
`-x cs3` (the default) selects the CS3 2.61 Patch 2 mapping. In CS3 mode,
the locomotive import is aborted with a syslog error if an icon number is 128
or higher: its encoding alongside the momentary-function bit is not established.
The selection affects newly imported locomotives, not existing configuration.
`lokinfo` for an mfx locomotive is not sent unless its configuration includes
the complete `.mfxAdr` data. The current mfx import does not obtain those
addresses. MS2 compatibility of these responses still requires hardware tests.

The master GUI UID, hash and software version are temporary trace values; do
not connect this master to the same digital system, including via a gateway,
as the CS2 from which the trace was recorded.

The programm ist based on:
http://streaming.maerklin.de/public-media/cs2/cs2CAN-Protokoll-2_0.pdf

The other files are for testing or pre-alpha state.

### SRSEII builds and debugging

`make -C src can2lan cs2-core` builds both programs. The OpenWrt package
installs them as `/usr/bin/can2lan` and `/usr/bin/cs2-core`. On SRSEII
(mt76x8), installation signals can2lan and ms2-loco-list to stop, removes
their autostart entries, then enables and starts cs2-core using
`wlan0,br-lan`. The package does not install a can2lan init script;
ms2-loco-list's legacy init script is available under `/usr/share/can2udp/`.
can2lan and cs2-core use the same CAN interface and network ports and must not
run simultaneously.

The OpenWrt package selects a cs2-core init script for each supported hardware
profile. These services start cs2-core in master mode, except on WR902AC, where
the original init script did not start can2lan and cs2-core is not started.
On upgrades, the package removes the old can2lan autostart entry and enables
the cs2-core service.

On SRSEII and Banana Pi, `clone-ms2-loco` is installed but is not started or
enabled at installation; a running instance is signalled to stop on live
installations, without waiting for it to exit. Existing autostart entries are
removed on upgrade.
Its init script is available at `/usr/share/can2udp/clone-ms2-loco.init`.
To start and enable it manually:

```
cp /usr/share/can2udp/clone-ms2-loco.init /etc/init.d/clone-ms2-loco
/etc/init.d/clone-ms2-loco enable
/etc/init.d/clone-ms2-loco start
```

An upgrade removes its autostart entries again. Do not run it alongside a
master-mode cs2-core when the locomotive configuration must remain under the
core's control.

Installation replaces package-provided init scripts. Configuration defaults
are stored separately and copied to `/www/config` only when missing; existing
files are retained. Regular files under `/www/config` are made readable by
everyone and directories traversable, including in subdirectories. Symbolic
links are not followed when changing permissions. Installation preserves the
`/betatest/cs2` links and removes the accidental `/www/config/config` self-link
created by older packages.

An upgrade from an older package backs up its installed configuration files
before opkg removes them and restores them afterwards. OpenWrt 21.02's opkg
can still report missing obsolete conffiles during this one-time transition.
If the upgrade is interrupted, the backup remains under
`/var/lib/can2udp/config-upgrade` for recovery; a subsequent upgrade refuses
to overwrite it.

The VS Code launch configuration **cs2-core – SRSEII** cross-compiles with
the `omega-sdk` Docker container, stops the installed gateway services, and
starts a debug build through `gdbserver` on `gleisbox`. It requires the
existing SDK, SSH access, and `gdbserver` on the device. Source paths map
back to `src/`, including `src/cs2-core/`.
The `cs2-core` entry point is `main()` in `src/cs2-core/cs2-core.c`; the
gateway's socket and event loop runs in `gateway_run()` in
`src/cs2-core/gateway.c`.

The native integration tests in `test/test_can2lan_native.py` exercise the
new cs2-core gateway, not the restored master-branch can2lan.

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


