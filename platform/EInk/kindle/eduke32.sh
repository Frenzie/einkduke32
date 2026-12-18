#!/bin/sh
# Starts EDuke32 on a Kindle from KUAL. The Kindle's own software stays in memory, paused,
# and gets the screen back when the game is quit from its menu or with the power button.

cd "$(dirname "$0")" || exit 1

# The status bar and the window manager would draw over the game, and the USB storage
# service would take the storage away from it when a cable is plugged in. The screen
# saver would come up over it too, as the Kindle sees no touches while the game runs.
[ -f /etc/upstart/statusbar.conf ] && stop statusbar
lipc-set-prop com.lab126.pillow disableEnablePillow disable
lipc-set-prop com.lab126.powerd preventScreenSaver 1
killall -STOP awesome volumd

# An empty file named "debug" next to this script makes the log list the input devices,
# every touch and button event, and every screen update.
[ -e debug ] && export EDUKE32_EINK_LOG=1
# One setting per line in a file named "settings", such as EDUKE32_EINK_ROTATION=3.
# notes.txt lists them.
if [ -e settings ]; then
	while IFS= read -r line; do
		case "$line" in
		EDUKE32_EINK_*=*) export "$line" ;;
		esac
	done <settings
fi

# Game data, settings and saved games all live in this folder.
export HOME="$PWD"
./eduke32 -usecwd -nosetup >>launcher.log 2>&1

sync
killall -CONT awesome volumd
lipc-set-prop com.lab126.powerd preventScreenSaver 0
[ -f /etc/upstart/statusbar.conf ] && start statusbar
lipc-set-prop com.lab126.pillow disableEnablePillow enable
lipc-set-prop com.lab126.appmgrd start app://com.lab126.booklet.home
