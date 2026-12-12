#!/bin/bash
set -e
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
PROGRAM="${1:-cs2-core}"
MODE="${2:-master}"
case "$PROGRAM" in
  cs2-core) BINARY=cs2-core/cs2-core ;;
  can2lan) BINARY=can2lan ;;
  *) echo "Unknown debug program: $PROGRAM" >&2; exit 1 ;;
esac
case "$PROGRAM:$MODE" in
  cs2-core:master|cs2-core:slave|can2lan:master) ;;
  *) echo "Unsupported debug mode $MODE for $PROGRAM" >&2; exit 1 ;;
esac
DEBUG_BINARY="$PROGRAM-debug"
S=/work/openwrt-sdk-21.02.7-ramips-mt76x8_gcc-8.4.0_musl.Linux-x86_64/staging_dir
T=$S/target-mipsel_24kc_musl/usr
DOCKER=/usr/local/bin/docker
SSH_OPTS="-o BatchMode=yes -o ConnectTimeout=10"

$DOCKER cp "$ROOT/src/." omega-sdk:/work/can2udp-debug-src/
$DOCKER exec omega-sdk bash -c "
  cd /work/can2udp-debug-src
  export STAGING_DIR=$S PATH=$S/toolchain-mipsel_24kc_gcc-8.4.0_musl/bin:\$PATH
  make -B $PROGRAM CC=mipsel-openwrt-linux-musl-gcc CFLAGS='-g -O0 -I$T/include -L$T/lib'
  cp $BINARY $DEBUG_BINARY"
$DOCKER cp "omega-sdk:/work/can2udp-debug-src/$DEBUG_BINARY" "/tmp/$DEBUG_BINARY"

ssh $SSH_OPTS root@gleisbox '
  set -e
  [ ! -x /etc/init.d/can2lan ] || /etc/init.d/can2lan stop || true
  [ ! -x /etc/init.d/cs2-core ] || /etc/init.d/cs2-core stop
  for program in can2lan cs2-core; do
    pidfile="/tmp/$program-gdbserver.pid"
    [ -f "$pidfile" ] || continue
    pid=$(cat "$pidfile")
    case "$pid" in
      ""|*[!0-9]*) echo "Invalid debug server PID" >&2; exit 1 ;;
    esac
    if [ -r "/proc/$pid/cmdline" ] &&
       grep -q -F gdbserver "/proc/$pid/cmdline" &&
       grep -q -F "/tmp/$program-debug" "/proc/$pid/cmdline"; then
      kill "$pid"
      for attempt in 1 2 3 4 5; do
        if [ ! -r "/proc/$pid/cmdline" ] ||
           ! grep -q -F gdbserver "/proc/$pid/cmdline" ||
           ! grep -q -F "/tmp/$program-debug" "/proc/$pid/cmdline"; then
          break
        fi
        sleep 1
      done
      if [ -r "/proc/$pid/cmdline" ] &&
         grep -q -F gdbserver "/proc/$pid/cmdline" &&
         grep -q -F "/tmp/$program-debug" "/proc/$pid/cmdline"; then
        echo "Debug server $pid did not stop" >&2
        exit 1
      fi
    fi
    rm -f "$pidfile"
  done'
scp $SSH_OPTS "/tmp/$DEBUG_BINARY" "root@gleisbox:/tmp/$DEBUG_BINARY"
ssh $SSH_OPTS root@gleisbox "sh -s -- '$PROGRAM' '$MODE'" <<'REMOTE'
  set -e
  program=$1
  mode=$2
  set --
  if [ "$mode" = slave ]; then
    set -- -S
  fi
  chmod +x "/tmp/$program-debug"
  nohup /usr/bin/gdbserver 127.0.0.1:2345 "/tmp/$program-debug" -T30 -m -c /www/config -b wlan0,br-lan -f -v "$@" >"/tmp/$program-gdbserver.log" 2>&1 </dev/null &
  pid=$!
  echo "$pid" >"/tmp/$program-gdbserver.pid"
  sleep 1
  kill -0 "$pid" || { cat "/tmp/$program-gdbserver.log" >&2; exit 1; }
REMOTE

pgrep -f "L 0.0.0.0:2346" >/dev/null || \
  ssh -f -g -N $SSH_OPTS -o ExitOnForwardFailure=yes -L 0.0.0.0:2346:127.0.0.1:2345 root@gleisbox
sleep 1
