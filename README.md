# xhaze

A small and safe X11 screen locker.

No prompt, no theme, no config file: run `xhaze`, the screen goes black and
the pointer becomes a padlock. Type your password, press Return.

```
xhaze        # lock, black screen
xhaze -t     # lock input only, screen stays visible
```

The padlock changes colour: white (locked), blue (typing), amber (checking),
red (wrong password).

## Why another locker

- **Locks input before drawing anything**, and refuses to lock (exit 1) when a
  device cannot be grabbed, instead of leaving you with a fake lock.
- **A crash never unlocks.** PAM runs in a short-lived child process for each
  attempt; if a module crashes or hangs, the attempt fails and the screen
  stays locked.
- **Every input device is held**: all keyboards and pointers, touchscreens
  and floating devices (XInput 2.2), including ones plugged in while locked.
- **Your keyboard layout just works**: AZERTY, dead keys (`^` + `e` = `ê`),
  AltGr (`€`), via xkbcommon.
- **No setuid**, password kept in locked memory and wiped after each attempt,
  core dumps disabled.
- **Tiny**: about 1,000 lines of C, only depends on xcb, xkbcommon and PAM.

Coming in 0.2: blur of the screen behind the lock, computed in memory, never
written to disk, and only after the screen is already locked.

## Install

Ubuntu 22.04, 24.04 and 26.04, Linux Mint 21 and 22 (amd64, arm64), from the
[PPA](https://launchpad.net/~20syldev/+archive/ubuntu/xhaze):

```
sudo add-apt-repository ppa:20syldev/xhaze
sudo apt update
sudo apt install xhaze
```

If you installed it from source before, run `sudo make uninstall` first: the
copy in `/usr/local` would hide the package.

## Build from source

Debian / Ubuntu / Mint:

```
sudo apt install build-essential pkg-config libxcb1-dev libxcb-xinput-dev libxcb-xkb-dev \
    libxkbcommon-dev libxkbcommon-x11-dev libpam0g-dev
make
sudo make install          # /usr/local/bin/xhaze, man page, bash completion, /etc/pam.d/xhaze
```

On Arch or Fedora, edit `pam/xhaze` to `auth include system-auth` before
installing. `xhaze` refuses to start without its PAM file, so a missing file
can never lock you out.

## Lock on idle and before sleep

```
xss-lock --transfer-sleep-lock -- xhaze
```

## Trying it safely

While testing a build, keep a way out:

```
( sleep 60; pkill -x xhaze ) & ./xhaze
```

## Tests

```
sudo apt install xvfb xdotool xinput x11-utils x11-xkb-utils x11-xserver-utils
make check
```

Runs a keyboard layout unit test and integration tests on a private Xvfb
display, with a test PAM service: wrong password, crashed PAM process,
signals, device hotplug, layout changes, editing keys, grab refusal. Test binaries are built
with AddressSanitizer and UndefinedBehaviorSanitizer.

## Limits

Like every X11 locker, xhaze cannot stop a process of the same user from
killing it, nor a switch to another virtual terminal. See `man xhaze`,
section *SECURITY NOTES*.

