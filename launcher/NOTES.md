First public version.

**What's in it**
- Launcher that builds the game from your own US disc image (SLUS-20517)
- Display, graphics, HDR and control settings in the launcher
- Tools for copying saves over and for repairing the install
- Add to Steam button, so a Steam Controller works (start Haven from Steam)
- The launcher finds new versions by itself

**Fixed since the test build (0.1.0)**
- Loading the automatic save at the start of the mines no longer puts you out of bounds
  (if you have that save, delete `saves\exact_spots\slot00.bin` once, or just save again)

**Good to know**
- No game files are included. You need your own copy.
- Windows may warn about an unknown program, because the launcher is not signed.
- HDR is new. Please report how it looks on your screen.
- Known problem: a pause of just under a second when a save loads.
