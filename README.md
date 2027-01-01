# moth

Moth is a lightweight application launcher for Wayland, based on dmenu and
forked from the original [sewn/mew](https://codeberg.org/sewn/mew) project.

When launched, `moth` searches the directories in `$PATH` for executable
regular files, displays their names, and launches the selected command. It
does not read menu items from standard input or parse desktop application
files. Duplicate command names are shown only once.

By default, the prompt shows the default audio output volume, battery capacity
from `/sys/class/power_supply/BAT0/capacity`, and local time in the format
`volume · battery% · time`. Volume is read from `wpctl`; unavailable values
are displayed as `N/A`. Use `-p` to override the status prompt.

## Building

To build and install moth, ensure that the following dependencies are
installed:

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
callbacks. PATH discovery uses directory-relative executable checks, avoids
temporary full-path allocations, and skips metadata lookups for regular
entries when the filesystem provides reliable directory entry types. Command
names are stored in a contiguous item array, sorted and deduplicated once.
Case-insensitive search precomputes lowercase names only when `-i` is used.
The common one-token filter path avoids a per-item token loop.

The Wayland event loop handles socket backpressure and reads keyboard-repeat
timer expirations so an expired timer cannot keep the process spinning. The
default build uses `-O2`; custom `CFLAGS` can override or extend it.
