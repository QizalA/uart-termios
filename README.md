# uart-termios

A small, well-commented C program that opens a Linux serial (UART) device,
configures it through the POSIX `termios` API, transmits a test message,
and waits for incoming data using `select()` with a configurable timeout.

It is intended as a clear, reusable reference for anyone learning serial
I/O on Linux — every termios flag is explained inline.

## Demo

![uart-termios running in a terminal](docs/screenshot.png)

## Features

- Configures baud rate, data bits, parity, stop bits, and flow control
  (default: **115200 8N1**, no flow control).
- Transmits a configurable test message.
- Receives incoming data with a `select()`-based timeout (non-blocking
  multiplexed I/O).
- Prints received bytes both as text and as a hex dump.
- Gracefully reports the common failure modes: missing device,
  permission denied, busy device, non-TTY paths, short writes,
  interrupted system calls.
- Single cleanup path — the file descriptor is always closed.

## Requirements

- Linux (or any POSIX system with `termios`)
- A C compiler (`gcc` or `clang`)
- A serial device you can read/write: a USB-to-serial adapter
  (`/dev/ttyUSB0`), a USB CDC device (`/dev/ttyACM0`), an on-board UART
  (`/dev/ttyS0`), or a pseudo-terminal pair from `socat`.

## Build

```bash
gcc -Wall -Wextra -O2 -o uart_termios uart_termios.c
```

## Run

Default device `/dev/ttyUSB0` at 115200 baud:

```bash
./uart_termios
```

Or pass a device path and baud rate explicitly:

```bash
./uart_termios /dev/ttyS0 9600
./uart_termios /dev/ttyACM0 115200
```

Supported baud rates: 9600, 19200, 38400, 57600, 115200, 230400,
460800, 921600. (Add more in `baud_to_speed()` if needed.)

## Permissions

On most distributions serial devices are owned by group `dialout`
(Debian/Ubuntu) or `uucp` (Arch/Fedora). Add your user once:

```bash
sudo usermod -aG dialout "$USER"
```

Then **log out and back in**, or start a new shell with the group
already active:

```bash
newgrp dialout
groups        # verify 'dialout' is listed
```

## Testing without hardware

You can exercise the full transmit/receive path using `socat` to make
a pair of linked pseudo-terminals:

```bash
# Terminal A — leave running:
socat -d -d pty,raw,echo=0 pty,raw,echo=0
# Note the two paths it prints, e.g. /dev/pts/3 and /dev/pts/4
```

```bash
# Terminal B — act as the "remote" device:
cat /dev/pts/4 &
echo "hello back" > /dev/pts/4
```

```bash
# Terminal C — run the program against the other end:
./uart_termios /dev/pts/3 115200
```

## Testing with real hardware

The quickest end-to-end check on a USB-serial adapter is a **TX/RX
loopback**: short the adapter's TX and RX pins together with a jumper
wire. Anything the program transmits will be echoed straight back into
its receive path, and you should see the test message appear in the
output.

## Project layout

```
.
├── uart_termios.c     # the program
├── README.md          # this file
├── LICENSE            # MIT
├── .gitignore
└── docs/
    └── screenshot.png
```

## License

MIT — see `LICENSE`.
