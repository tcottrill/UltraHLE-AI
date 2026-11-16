#!/bin/sh
# UltraHLE Flatpak launcher (the manifest's command).
#
#   flatpak run io.github.tcottrill.UltraHLE                 (ROM picker)
#   flatpak run io.github.tcottrill.UltraHLE <rom> [command ; command ...]
#
# UltraHLE keeps ultra.ini, ultra.log, startup.log, saves/, states/ and snap/
# in one folder, its "home" ($ULTRAHLE_HOME, see src/linux/ui_linux.cpp).
# /app is read only, so that is the app's data folder:
#   ~/.var/app/io.github.tcottrill.UltraHLE/data/ultrahle/
# ROMs go in ~/UltraHLE/roms (made here), outside the data folder so that
# 'flatpak uninstall --delete-data' never takes them.
set -e

DATA_DIR="${XDG_DATA_HOME:-$HOME/.local/share}/ultrahle"
APP_DATA="/app/share/ultrahle"
USER_DIR="$HOME/UltraHLE"

mkdir -p "$DATA_DIR"

# ultra.ini: a link to the packaged one, so an update brings its new game
# settings. Replace the link with a real file to keep your own edits.
if [ ! -f "$DATA_DIR/ultra.ini" ] || [ -L "$DATA_DIR/ultra.ini" ]; then
    ln -sfn "$APP_DATA/ultra.ini" "$DATA_DIR/ultra.ini"
fi

mkdir -p "$USER_DIR/roms"
# rewritten each start, so it describes the installed version
cp "$APP_DATA/README.txt" "$USER_DIR/README.txt"
ln -sfn "$DATA_DIR/ultra.log" "$USER_DIR/ultra.log" 2>/dev/null || true

export ULTRAHLE_HOME="$DATA_DIR"
export ULTRAHLE_ASSETS="$APP_DATA/assets"
export ULTRAHLE_ROMS="$USER_DIR/roms"   # the ROM picker's folder
exec /app/bin/ultrahle "$@"
