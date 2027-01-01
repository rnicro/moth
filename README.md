# moth

Moth is a lightweight dynamic menu for Wayland, based on dmenu and forked from the original [sewn/mew](https://codeberg.org/sewn/mew) project.

When launched, `moth` searches the directories in `$PATH` for executable programs, displays them in its menu, and runs the selected program. It does not read menu items from standard input.

## Building

To build and install moth, ensure that the following dependencies are installed:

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
