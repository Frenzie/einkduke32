#!/bin/sh
# Starts EDuke32 on a Kobo in place of the reader's own software (Nickel). The game quits
# from its menu, or on the power button; the reader then reboots, which is the dependable
# way to get Nickel back.

cd "$(dirname "$0")" || exit 1

VENDOR="nickel hindenburg sickel sickel-launcher fickel strickel fontickel adobehost foxitpdf iink fmon"

sync
killall -TERM $VENDOR 2>/dev/null
# Nickel does not always go when asked, and would draw over the game if it stayed.
for _ in 1 2 3 4 5; do
	pidof nickel >/dev/null || break
	sleep 1
done
killall -KILL $VENDOR 2>/dev/null

# An empty file named "debug" next to this script makes the log list the input devices,
# every touch and button event, and every screen update.
[ -e debug ] && export EDUKE32_EINK_LOG=1
# One setting per line in a file named "settings", such as EDUKE32_EINK_ROTATION=2.
# notes.txt lists them.
if [ -e settings ]; then
	while IFS= read -r line; do
		case "$line" in
		EDUKE32_EINK_*=*) export "$line" ;;
		esac
	done <settings
fi

# Writes the log to storage early, and regularly while debugging, so that it survives a
# forced restart.
(
	sleep 10
	sync
	while [ -e debug ] && pidof eduke32 >/dev/null; do
		sleep 10
		sync
	done
) &

# Game data, settings and saved games all live in this folder.
export HOME="$PWD"
./eduke32 -usecwd -nosetup >>launcher.log 2>&1

sync
[ "$EDUKE32_NO_REBOOT" ] || reboot
