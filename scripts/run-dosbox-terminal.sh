#!/bin/sh

set -eu

output=${DOSBOX_TERMINAL_OUTPUT:-kitty}
case "$output" in
    kitty|terminal) ;;
    *)
        echo "DOSBOX_TERMINAL_OUTPUT must be 'kitty' or 'terminal'" >&2
        exit 2
        ;;
esac

if [ ! -t 0 ] || [ ! -t 1 ]; then
    echo "DOSBox-X terminal output requires both stdin and stdout to be TTYs." >&2
    exit 1
fi

script_dir=$(CDPATH='' cd -P "$(dirname "$0")" && pwd)
source_root=$(dirname "$script_dir")
binary=${DOSBOX_X_BINARY:-$source_root/src/dosbox-x}
log=${DOSBOX_TERMINAL_LOG:-${PWD:-.}/dosbox-terminal.log}

if [ ! -x "$binary" ]; then
    echo "DOSBox-X binary is not executable: $binary" >&2
    echo "Set DOSBOX_X_BINARY to the terminal-enabled build." >&2
    exit 1
fi

exec "$binary" -set "sdl output=$output" "$@" 2>>"$log"
