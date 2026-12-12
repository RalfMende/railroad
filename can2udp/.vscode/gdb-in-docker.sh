#!/bin/bash
GDB=/work/openwrt-sdk-21.02.7-ramips-mt76x8_gcc-8.4.0_musl.Linux-x86_64/staging_dir/toolchain-mipsel_24kc_gcc-8.4.0_musl/bin/mipsel-openwrt-linux-musl-gdb
echo "$(date) args: $*" >> /tmp/gdb-in-docker.log
if [ "$#" -eq 1 ]; then
  read -r -a command <<< "$1"
  set -- "${command[@]}"
fi
if [ "$1" = gdb ]; then
  shift
  exec /usr/local/bin/docker exec -i omega-sdk "$GDB" "$@"
fi
exec /usr/local/bin/docker exec -i omega-sdk "$@"
