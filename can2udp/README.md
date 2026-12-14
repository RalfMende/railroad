## CAN Gateway

`src/Makefile` builds these gateways and related MS2 services, as well as
additional CAN/CS2 utilities, hardware tools, simulators and tests. The OpenWrt
package installs selected programs; init scripts configure service startup.

### can2udp

Transfers CAN frames to and from UDP. It works with Rocrail and the Gleisbox
(60113).

```text
can2udp [options]
```

- `-l <port>`: UDP listening port (default `15731`).
- `-d <port>`: UDP destination port (default `15730`).
- `-b <address>`: broadcast address (default `255.255.255.255`).
- `-i <interface>`: CAN interface (default `can0`).
- `-f`: run in the foreground.
- `-v`: verbose output (in the foreground).
- `-h`, `-?`: show usage.

### can2lan

Legacy CAN-to-LAN gateway with UDP and TCP support; it aims to emulate the CS2
CAN2LAN protocol more closely.

```text
can2lan [options]
```

- `-c <directory>`: configuration directory.
- `-u <port>`: UDP listening port (default `15731`).
- `-t <port>`: TCP listening port (default `15731`).
- `-s <port>`: second TCP listening port (default `15732`).
- `-d <port>`: UDP destination port (default `15730`).
- `-b <address|interface>`: broadcast address or interface (defaults to
  `255.255.255.255` and `br-lan`).
- `-i <interface>`: CAN interface (default `can0`).
- `-k`: use a connected CAN member as the configuration source.
- `-g`: send periodic CAN member pings.
- `-T <seconds>`: startup broadcast retry timeout (default 10 seconds).
- `-m`: enable the MS1 workaround.
- `-x "<mask> <id>"`: exclude matching CAN-to-LAN frames, for example
  `-x "0x00FF0000 0x00170000"`.
- `-f`: run in the foreground.
- `-v`: verbose output (in the foreground).
- `-h`, `-?`: show usage.

### cs2-core

CS2 emulation and CAN/UDP/TCP gateway. It runs as a CS2 in master mode by
default; `-s` makes it act as a central station in slave mode toward a Mobile
Station.

```text
cs2-core -c <config_directory> [options]
```

- `-c <directory>`: configuration directory.
- `-b <address|interface>`: broadcast address or interface (defaults to
  `255.255.255.255` and `br-lan`).
- `-i <interface>`: CAN interface (default `can0`).
- `-k`: use a connected CAN member as the configuration source.
- `-s`: run in slave mode (default: master mode).
- `-p <list>`: track protocols in master mode, comma-separated, e.g.
  `mm2,mfx,dcc` (default: all; ignored in slave mode).
- `-x <cs2|cs3>`: mfx function symbol table (default `cs2`).
- `-t <seconds>`: startup broadcast retry timeout (default 10 seconds).
- `-m`: enable the MS1 workaround.
- `-f`: run in the foreground.
- `-v`: verbose output (in the foreground).
- `-h`, `-?`: show usage.

### clone-ms2-loco

Reads locomotive data from an MS2 and updates the locomotive configuration.
It can be triggered by the `Lokliste` locomotive's F0 button or run at an
interval.

```text
clone-ms2-loco [options]
```

- `-c <directory>`: locomotive configuration directory (default `/www/config`).
- `-i <interface>`: CAN interface (default `can0`).
- `-t <seconds>`: repeat interval; `0` runs once and exits.
- `-l <pin>`: LED pin, e.g. Banana Pi `PI14` is `270`.
- `-p <pin>`: push-button pin, e.g. Banana Pi `PI10` is `266`.
- `-k`: use the `Lokliste` locomotive's F0 button as the trigger.
- `-m <d|h>`: print mfx addresses in decimal or hexadecimal.
- `-n`: obsolete compatibility option; the MS2 version is selected
  automatically.
- `-f`: run in the foreground.
- `-v`: verbose output.
- `-h`, `-?`: show usage.

### ms2-loco-list

Answers MS2 requests for locomotive lists and locomotive information from the
configuration. The legacy init script starts it as a daemon.

```text
ms2-loco-list [options]
```

- `-c <directory>`: locomotive configuration directory (default `/www/config`).
- `-i <interface>`: CAN interface (default `can0`).
- `-d`: run as a daemon.
- `-g`: simulate a GUI to force the Mobile Station into CS slave mode.
- `-m`: simulate a master MS2 to force the MS2 into slave mode.
- `-w`: enable the TrainController workaround for functions F16-F31.
- `-h`, `-?`: show usage.

The programs are based on the
[CS2 CAN protocol specification](http://streaming.maerklin.de/public-media/cs2/cs2CAN-Protokoll-2_0.pdf).
Other `src` targets are for testing or in pre-alpha state.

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

### Using under Debian/Ubuntu

To compile can2udp under Debian/Ubuntu you need to install some libs:
```
sudo apt install zlib1g-dev libpcap-dev
cd src
make
```


