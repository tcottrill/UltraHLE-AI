UltraHLE
========
Put N64 ROMs (.z64, .v64, .n64 or .zip) in roms/. Starting UltraHLE
without a ROM opens the desktop ROM browser. Double-click a game to play,
or use File > Open. File > Refresh ROM List rescans the folder.

    flatpak run io.github.tcottrill.UltraHLE ~/UltraHLE/roms/<game>.z64

F5 starts, Esc stops and returns to the browser, and F7 pauses/resumes.
F6/F9 quicksave/quickload; Shift+F6/F9 open save/load dialogs.
F10/F12 screenshot; F11 or Alt+Enter fullscreen.

Gamepad shortcuts (Back is View on the Steam Deck):
Back+Start stops, Back+RB saves, Back+LB loads, Back+Y screenshots,
Back+X toggles fullscreen. The desktop browser uses keyboard/mouse.

Saves, states, screenshots and logs are in:
~/.var/app/io.github.tcottrill.UltraHLE/data/ultrahle/
ultra.log here links to that log. No ROMs are bundled.
