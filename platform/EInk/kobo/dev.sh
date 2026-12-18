#!/bin/sh
# Builds EDuke32 for e-ink readers and runs it in an emulated reader.
# Everything this downloads or builds lives in .eink/ at the top of the repository,
# unless EINK_EMULATOR points at an existing eink-emulator checkout.
# See platform/EInk/notes.txt.
set -eu

ROOT=$(cd "$(dirname "$0")/../../.." && pwd)
WORK=$ROOT/.eink
EMULATOR=${EINK_EMULATOR:-$WORK/eink-emulator}
EMULATOR_COMMIT=a991abe
MACHINE=${EINK_MACHINE:-eduke32}
# The port on this computer that reaches the emulated reader's SSH server. Another value
# lets a second emulated reader run next to one on the usual ports.
SSH_PORT=${EINK_SSH_PORT:-2222}
# This model needs no dump from a real device: its firmware is a download from Kobo, and
# it is a Clara BW inside.
MODEL=tolino-shine-5
FIRMWARE=5.12.232736
DEVICE_DIR=/mnt/onboard/.adds/eduke32
# What package.sh stages for the release archive.
STAGED=$WORK/package/kobo/.adds/eduke32

on_device() {
	ssh -i "$EMULATOR/build/ssh/id_ed25519" -p "$SSH_PORT" -F /dev/null -o LogLevel=ERROR \
		-o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null root@127.0.0.1 "$@"
}

qmp() {
	python3 "$EMULATOR/scripts/eink-qmp.py" --machine "$MACHINE" "$@"
}

setup() {
	mkdir -p "$WORK"
	if [ ! -d "$EMULATOR" ]; then
		git clone https://github.com/katadelos/eink-emulator "$EMULATOR"
		git -C "$EMULATOR" checkout -q "$EMULATOR_COMMIT"
		# The submodule is listed with an SSH address, which needs a GitHub account.
		git -C "$EMULATOR" config submodule.qemu.url https://github.com/katadelos/qemu.git
		git -C "$EMULATOR" submodule update --init --depth 1 qemu
	fi
	(cd "$EMULATOR" && ./eink build)
	if [ ! -d "$EMULATOR/machines/$MACHINE" ]; then
		(cd "$EMULATOR" && ./eink create "$MACHINE" --model "$MODEL" --firmware "$FIRMWARE")
	fi
}

# Cross-compiles (fetching the toolchain the first time) and stages the reader's files.
package() {
	"$ROOT/platform/EInk/kobo/package.sh"
}

boot() {
	mkdir -p "$WORK"
	(cd "$EMULATOR" && ./eink run "$MACHINE" --headless --qmp-socket --serial-socket \
		--ssh-port "$SSH_PORT" --wifi-ssh-port "$((SSH_PORT + 1))" --telnet-port "$((SSH_PORT + 101))") \
		>"$WORK/emulator.log" 2>&1 &
	echo "booting; waiting for SSH"
	until on_device true 2>/dev/null; do sleep 5; done
	echo "the reader is up"
}

stop() {
	on_device 'killall -TERM eduke32.sh eduke32' 2>/dev/null || true
}

deploy() {
	package
	stop
	on_device "mkdir -p $DEVICE_DIR"
	tar -C "$STAGED" -c . | on_device "tar -C $DEVICE_DIR -x"
	if [ -n "${EDUKE32_GRP:-}" ]; then
		on_device "cat >$DEVICE_DIR/$(basename "$EDUKE32_GRP")" <"$EDUKE32_GRP"
	fi
}

run() {
	deploy
	on_device "EDUKE32_NO_REBOOT=1 $DEVICE_DIR/eduke32.sh </dev/null >/dev/null 2>&1 &"
}

case "${1:-}" in
setup | package | boot | deploy | run | stop) "$1" ;;
shell) shift && on_device "$@" ;;
# shot FILE.png
shot) qmp screendump "$2" >/dev/null && echo "$2" ;;
# tap X Y, in screen pixels
tap) qmp tap "$2" "$3" >/dev/null ;;
off) qmp quit >/dev/null ;;
*)
	echo "usage: $0 setup|package|boot|deploy|run|stop|shell [COMMAND]|shot FILE|tap X Y|off" >&2
	exit 1
	;;
esac
