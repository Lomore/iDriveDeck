#!/bin/sh
set -eu
cd "$(dirname "$0")"

export QNX_HOST="${QNX_HOST:-/opt/qnx650/host/linux/x86}"
export QNX_TARGET="${QNX_TARGET:-/opt/qnx650/target/qnx6}"
export QNX_CONFIGURATION="${QNX_CONFIGURATION:-/etc/qnx}"
export PATH="$QNX_HOST/usr/bin:$PATH"

mkdir -p out
qcc -V4.4.2,gcc_ntoarmv7le -Wc,-std=c99 -include stddef.h \
    -mno-unaligned-access -Wall -Wextra -Werror \
    -Isrc/common -Isrc/ipc -Isrc/workers -O2 \
    src/workers/bootmod3_suite_worker.c \
    src/common/gauge_core.c src/common/diag_link.c src/common/most/*.c \
    -Lout -lm -lsocket -o out/bootmod3-qnx

qcc -V4.4.2,gcc_ntoarmv7le -Wc,-std=c99 -include stddef.h \
    -mno-unaligned-access -Wall -Wextra -Werror \
    -Isrc/common -Isrc/ipc -Isrc/workers -O2 \
    src/workers/most_contention_logger.c \
    src/common/gauge_core.c src/common/diag_link.c src/common/most/*.c \
    -Lout -lm -lsocket -o out/most-contention-logger-qnx

qcc -V4.4.2,gcc_ntoarmv7le -Wc,-std=c99 -include stddef.h \
    -mno-unaligned-access -Wall -Wextra -Werror \
    -Isrc/common -Isrc/ipc -Isrc/workers -O2 \
    src/workers/boost_deck_worker.c src/workers/boost_tone.c \
    src/common/gauge_core.c src/common/diag_link.c src/common/most/*.c \
    -Lout -lm -lsocket -o out/boostdeck-collector-qnx

qcc -V4.4.2,gcc_ntoarmv7le -Wc,-std=c99 -include stddef.h \
    -mno-unaligned-access -Wall -Wextra -Werror \
    -Isrc/common -Isrc/ipc -Isrc/workers -O2 \
    src/workers/shift_deck_worker.c \
    src/common/gauge_core.c src/common/diag_link.c src/common/most/*.c \
    -Lout -lm -lsocket -o out/shift-deck-qnx

qcc -V4.4.2,gcc_ntoarmv7le -Wc,-std=c99 -include stddef.h \
    -mno-unaligned-access -Wall -Wextra -Werror \
    -Isrc/common -Isrc/ipc -Isrc/workers -O2 \
    src/workers/warm_deck_worker.c \
    src/common/gauge_core.c src/common/diag_link.c src/common/most/*.c \
    -Lout -lm -lsocket -o out/warmdeck-collector-qnx
