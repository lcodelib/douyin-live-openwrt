#!/bin/sh
# 在 OpenWrt Chaos Calmer 15.05 路由器上执行。
# 先把本目录放到 /tmp，再执行：sh /tmp/douyin-live-cc15/install.sh
set -e

SOURCE=$0
case "$SOURCE" in
/*) ;;
*) SOURCE=$(pwd)/$SOURCE ;;
esac
HERE=$(CDPATH= cd -- "$(dirname "$SOURCE")" && pwd)

PROG="$HERE/douyin-live"
INIT_SRC="$HERE/douyin-live.init"
CONF_SRC="$HERE/douyin-live.conf"
INIT_DST=/etc/init.d/douyin-live
BIN_DST=/usr/bin/douyin-live
CONFDIR=/etc/douyin-live
CONF_DST=$CONFDIR/douyin-live.conf

if [ ! -f "$PROG" ] && [ ! -x "$BIN_DST" ]; then
	echo "在 $HERE 没有找到 douyin-live。请把程序和 install.sh 放在同一目录。" >&2
	echo "该目录现在有：" >&2
	ls -l "$HERE" >&2
	exit 1
fi
if [ ! -f "$INIT_SRC" ] && [ ! -f "$INIT_DST" ]; then
	echo "在 $HERE 没有找到 douyin-live.init" >&2
	exit 1
fi
if [ ! -f "$CONF_DST" ] && [ ! -f "$CONF_SRC" ]; then
	echo "在 $HERE 没有找到 douyin-live.conf" >&2
	exit 1
fi

if [ -f "$PROG" ]; then
	mv "$PROG" "$BIN_DST"
fi
chmod 755 "$BIN_DST"
mkdir -p "$CONFDIR"
if [ ! -f "$CONF_DST" ]; then
	mv "$CONF_SRC" "$CONF_DST"
fi
if [ -f "$INIT_SRC" ]; then
	mv "$INIT_SRC" "$INIT_DST"
fi
chmod 755 "$INIT_DST"
"$INIT_DST" enable
"$INIT_DST" restart
echo "已安装并设置开机启动。配置页 http://路由器IP:8888/"
