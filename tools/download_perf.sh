#!/bin/sh

if [ -z "${BOARD_IP_ADDR}" ]
then
	echo "The environment variable BOARD_IP_ADDR is not set." >&2
	exit 1
fi

scp build-pynq/perf/build/perf root@${BOARD_IP_ADDR}:/usr/local/bin
