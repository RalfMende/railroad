#!/bin/bash
set -e
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
S=/work/openwrt-sdk-21.02.7-ramips-mt76x8_gcc-8.4.0_musl.Linux-x86_64/staging_dir
T=$S/target-mipsel_24kc_musl/usr
DOCKER=/usr/local/bin/docker
SSH_OPTS="-o BatchMode=yes -o ConnectTimeout=10"

$DOCKER cp "$ROOT/src/." omega-sdk:/work/can2udp-debug-src/
$DOCKER exec omega-sdk bash -c "
  cd /work/can2udp-debug-src
  export STAGING_DIR=$S PATH=$S/toolchain-mipsel_24kc_gcc-8.4.0_musl/bin:\$PATH
  make -B cs2-core CC=mipsel-openwrt-linux-musl-gcc CFLAGS='-g -O0 -I$T/include -L$T/lib'
  cp cs2-core/cs2-core cs2-core-debug"
$DOCKER cp omega-sdk:/work/can2udp-debug-src/cs2-core-debug /tmp/cs2-core-debug

ssh $SSH_OPTS root@gleisbox '
  set -e
  [ ! -x /etc/init.d/can2lan ] || /etc/init.d/can2lan stop || true
  [ ! -x /etc/init.d/cs2-core ] || /etc/init.d/cs2-core stop
  if [ -f /tmp/cs2-core-gdbserver.pid ]; then
    pid=$(cat /tmp/cs2-core-gdbserver.pid)
    case "$pid" in
      ""|*[!0-9]*) echo "Invalid debug server PID" >&2; exit 1 ;;
    esac
    if [ -r "/proc/$pid/cmdline" ] && grep -q /tmp/cs2-core-debug "/proc/$pid/cmdline"; then
      kill "$pid"
    fi
    rm -f /tmp/cs2-core-gdbserver.pid
  fi'
scp $SSH_OPTS /tmp/cs2-core-debug root@gleisbox:/tmp/cs2-core-debug
ssh $SSH_OPTS root@gleisbox '
  set -e
  chmod +x /tmp/cs2-core-debug
  nohup /usr/bin/gdbserver 127.0.0.1:2345 /tmp/cs2-core-debug -T30 -m -c /www/config -b wlan0,br-lan -f -v >/tmp/cs2-core-gdbserver.log 2>&1 </dev/null &
  pid=$!
  echo "$pid" >/tmp/cs2-core-gdbserver.pid
  sleep 1
  kill -0 "$pid" || { cat /tmp/cs2-core-gdbserver.log >&2; exit 1; }'

pgrep -f "L 0.0.0.0:2346" >/dev/null || \
  ssh -f -g -N $SSH_OPTS -o ExitOnForwardFailure=yes -L 0.0.0.0:2346:127.0.0.1:2345 root@gleisbox
sleep 1
