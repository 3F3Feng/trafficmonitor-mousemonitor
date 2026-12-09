# Changelog

## 1.2.1
- **Pick the right device when several SteelSeries peripherals are connected.** The plugin now
  enumerates every collection that matches VID + vendor usage page, logs each one
  (`hid candidate 0: pid=1852 in=65 out=65 ...`), and only accepts a candidate that actually
  answers the battery query - a keyboard that carries the same vendor page stays silent and is
  skipped instead of being mistaken for the mouse.
- New `[device] pid` and `[device] path_contains` options pin a specific device; `path_contains`
  distinguishes two mice of the same model.  With a single candidate nothing changes.

## 1.2.0
- **Switch DPI presets from the right-click menu.** Right-click the DPI item, open the
  `MouseMonitor` submenu and pick a preset; the current one is checked. The plugin resends the
  device's own sensitivity table (`0x6D` wireless / `0x2D` wired) with the chosen preset active,
  so the CPI values themselves are never modified.
- The new level is committed to the mouse's onboard flash right away (`0x51 0x00` / `0x11 0x00`),
  so it survives power-off and moving the mouse to another machine.
- The item text and the menu checkmark update immediately after a switch.
- GG is not a live source for the active preset (`batch_resolution.active_level_index` only ever
  reflects what GG itself last deployed), so the displayed level is driven by the plugin state
  once you switch from the menu.
- Dropped the hand-rolled `TrackPopupMenu` approach in favour of TrafficMonitor's own context
  menu (plugin command API): no extra popup window, no foreground-window juggling.

## 1.1.1
- The SteelSeries GG REST port is no longer hard-coded. GG reassigns it on every start, so a
  fixed `gg_port` silently broke the DPI item after a reboot (`connect err=12002/12029`).
  `gg_port = 0` (default) now reads the live address from
  `%ProgramData%\SteelSeries\GG\coreProps.json` (`encryptedAddress`) and re-reads it whenever
  the DPI poll runs, so restarting GG no longer needs a TrafficMonitor restart.

## 1.1.0
- Settings moved into `MouseMonitor.ini` (colours, DPI range/hue, poll intervals, device ids).
- Device support generalised from two hard-coded PIDs to any SteelSeries HID collection on the
  vendor usage page; both battery command bytes (`0xD2` wireless / `0x92` wired) are tried and
  the working one is remembered.
- Battery percentage falls back to a raw percentage when a firmware does not use 5 % steps.
- SteelSeries GG device id auto-detection (`gg_device_id = 0`) and configurable REST port.

## 1.0.0
- First working build: battery percentage with a green fill bar plus charging bolt, and the
  active DPI with a full-width hue-coded fill.
- Text rendered through GDI+ with ClearType so it matches the native TrafficMonitor items.
