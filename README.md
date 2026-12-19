## DESCRIPTION
A hotkey daemon that operates directly on input devices.

## INSTALLATION

```
sudo make install
```

Dependencies: libevdev

hkd must have read access to its input devices and read/write access to
`/dev/uinput`, for instance by being run from a user in the `input` group.
This is not completely without risk: access to all keyboard input may mean
access to passwords. Do not take these risks unless you fully understand them.

## CONFIGURATION
You configure hkd by editing `config.h`, recompiling, and restarting, like
[suckless](https://suckless.org/philosophy) software. Some example bindings
are provided.

See [linux/input-event-codes.h](https://github.com/torvalds/linux/blob/master/include/uapi/linux/input-event-codes.h)
for a list of available key codes or use the [evtest](https://gitlab.freedesktop.org/libevdev/evtest)
command to see device events printed to the terminal.

Bindings run once per press by default. Add `.repeat = 1` to enable repeats
while the same modifiers are held. Bindings involving only modifier keys will
execute their command when the modifier keys are released.

## USAGE
```
hkd [-a | -t VT] [-p PID] DEVICE...
```

By default, hkd only listens to its input devices when one virtual terminal is
active: `XDG_VTNR` if it exists, falling back to the controlling Linux virtual
console. You can explicitly bind it to a VT using `-t` (`-t 2` selects tty2).
Alternatively, use `-a` to launch a VT-agnostic instance that listens to all
input on its devices, e.g. for a boot service. hkd listens by grabbing the
device, so only one instance can listen to a given device at a time.

Use stable device paths under `/dev/input/by-id/` or `/dev/input/by-path/`.
hkd retries missing paths once per second. A busy grab is retried after 50 ms,
then once per second if contention persists.

`-p PID` causes hkd to exit when the specified process terminates (requires
Linux 5.3 or later). For a text console, start hkd from the login shell and
pass its PID:

```sh
hkd -p "$$" /dev/input/by-id/usb-Keyboard-event-kbd &
```

For a graphical session, save the PID in an environment variable before
`exec`ing, then pass that PID. E.g. if using Mango:

```sh
export HKD_SESSION_PID=$$
exec mango
```

Then in your Mango config:

```
exec_once=hkd -p "$HKD_SESSION_PID" /dev/input/by-id/usb-Keyboard-event-kbd
```

To launch graphical applications, hkd must inherit the display environment, for
instance by being launched from the window manager or compositor.
