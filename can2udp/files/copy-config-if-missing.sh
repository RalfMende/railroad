#!/bin/sh

source=$1
target=$2

if [ -e "$target" ] || [ -L "$target" ]; then
	exit 0
fi

mkdir -p "$(dirname "$target")" || exit 1
if [ -L "$source" ]; then
	link=$(readlink "$source") || exit 1
	ln -sn "$link" "$target"
	exit $?
fi
if [ ! -f "$source" ]; then
	echo "Missing configuration source: $source" >&2
	exit 1
fi

temp=$(mktemp "${target}.can2udp.XXXXXX") || exit 1
if ! cp -p "$source" "$temp"; then
	rm -f "$temp"
	exit 1
fi
if ! ln -n "$temp" "$target"; then
	rm -f "$temp"
	exit 1
fi
rm -f "$temp" || exit 1
