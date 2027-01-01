# moth

Moth is a lightweight desktop application launcher for Wayland, based on
[dmenu](https://tools.suckless.org/dmenu/) and forked from
[sewn/mew](https://codeberg.org/sewn/mew).

When launched, `moth` discovers application desktop entries under
`$XDG_DATA_HOME/applications` and each `$XDG_DATA_DIRS/applications`
directory, displays their names, and launches the selected entry. It does not
read menu items from standard input or scan `$PATH` for arbitrary commands.

The launcher observes desktop-file precedence by ID, ignores hidden and
non-displayable entries, checks `TryExec`, and expands the common `Exec`
field codes. Entries marked `Terminal=true` are launched through
`$TERMINAL`, falling back to `foot -e`.

The prompt displays the default audio output volume, `BAT0` battery capacity,
and local time in the format `volume · battery% · time`. Volume is obtained
from `wpctl`; unavailable values are shown as `N/A`. The `-p` option
overrides this status prompt.

## Building

To build and install moth, ensure that these dependencies are installed:

* fcft
* pixman
* tllist
* pkg-config
* wayland
* wayland-protocols
* xkbcommon

Then run:

```sh
make
sudo make install
```

The installation provides a single executable: `moth`.

## Performance

The event loop blocks while idle and redraws are coalesced through Wayland frame
callbacks. Desktop entries are scanned once at startup, with duplicate desktop
file IDs resolved in XDG directory precedence order. Case-insensitive search
precomputes lowercase application names once at startup.

The default build uses `-O2`; custom `CFLAGS` can override or extend it.
