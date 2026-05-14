/*
 * uart_termios.c
 * ---------------
 * A demonstration program that opens a Linux serial (UART) device,
 * configures it through the POSIX termios API, transmits a test
 * message, and waits for incoming data using select() with a
 * configurable timeout.
 *
 * Build:
 *     gcc -Wall -Wextra -O2 -o uart_termios uart_termios.c
 *
 * Run (default device /dev/ttyUSB0, 115200 baud):
 *     ./uart_termios
 *
 * Or with explicit arguments:
 *     ./uart_termios /dev/ttyS0 9600
 *
 * Notes:
 *   - The serial device must be accessible to the running user.
 *     On most Linux distributions this means being a member of
 *     the "dialout" group (Debian/Ubuntu) or "uucp" (Arch/Fedora).
 *   - This program uses non-canonical (raw) mode so that bytes are
 *     delivered to the application as they arrive, without line
 *     buffering or local echo.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <termios.h>
#include <sys/select.h>
#include <sys/ioctl.h>

/* ---------- Defaults and tunable constants ------------------------- */

#define DEFAULT_DEVICE   "/dev/ttyUSB0"
#define DEFAULT_BAUDRATE 115200
#define READ_TIMEOUT_SEC 5      /* select() timeout, in seconds      */
#define READ_BUF_SIZE    256    /* size of the receive scratch buffer */
#define TEST_MESSAGE     "Hello from Linux UART!\r\n"

/* ------------------------------------------------------------------ */
/* baud_to_speed
 *
 * termios does not accept an integer baud rate directly; it expects
 * one of the speed_t constants defined in <termios.h>. This helper
 * maps the most common integer baud rates to those constants and
 * returns (speed_t)-1 for unsupported rates so the caller can detect
 * and reject the value.
 * ------------------------------------------------------------------ */
static speed_t baud_to_speed(int baud)
{
    switch (baud) {
        case 9600:    return B9600;
        case 19200:   return B19200;
        case 38400:   return B38400;
        case 57600:   return B57600;
        case 115200:  return B115200;
        case 230400:  return B230400;
        case 460800:  return B460800;
        case 921600:  return B921600;
        default:      return (speed_t)-1;
    }
}

/* ------------------------------------------------------------------ */
/* configure_uart
 *
 * Configure the already-opened serial file descriptor for:
 *     - the requested baud rate
 *     - 8 data bits
 *     - no parity
 *     - 1 stop bit                              (the classic "8N1")
 *     - no hardware (RTS/CTS) or software (XON/XOFF) flow control
 *     - raw (non-canonical) mode, no echo
 *     - VMIN = 0, VTIME = 0 so read() returns immediately. We rely
 *       on select() higher up the stack to wait for data.
 *
 * Returns 0 on success, -1 on failure (errno is preserved).
 * ------------------------------------------------------------------ */
static int configure_uart(int fd, int baudrate)
{
    struct termios tty;

    /* Snapshot the current attributes; if this fails the descriptor
     * is almost certainly not a TTY and we should not continue.    */
    if (tcgetattr(fd, &tty) != 0) {
        perror("tcgetattr");
        return -1;
    }

    speed_t speed = baud_to_speed(baudrate);
    if (speed == (speed_t)-1) {
        fprintf(stderr, "Unsupported baud rate: %d\n", baudrate);
        errno = EINVAL;
        return -1;
    }

    /* Apply the requested baud rate to both input and output sides. */
    if (cfsetispeed(&tty, speed) != 0 || cfsetospeed(&tty, speed) != 0) {
        perror("cfsetispeed/cfsetospeed");
        return -1;
    }

    /* ---- Control flags (c_cflag) ------------------------------- */
    /* Start from a known state by clearing the character-size mask
     * and then explicitly selecting 8 data bits.                  */
    tty.c_cflag &= ~CSIZE;
    tty.c_cflag |= CS8;          /* 8 data bits                    */
    tty.c_cflag &= ~PARENB;      /* no parity                      */
    tty.c_cflag &= ~CSTOPB;      /* 1 stop bit                     */
    tty.c_cflag &= ~CRTSCTS;     /* no hardware flow control       */
    tty.c_cflag |= CREAD;        /* enable receiver                */
    tty.c_cflag |= CLOCAL;       /* ignore modem status lines      */

    /* ---- Local flags (c_lflag) --------------------------------- */
    /* Disable canonical mode (line buffering), echoing, and signal
     * generation so the link behaves like a raw byte pipe.        */
    tty.c_lflag &= ~(ICANON | ECHO | ECHOE | ECHONL | ISIG);

    /* ---- Input flags (c_iflag) --------------------------------- */
    /* Disable software flow control and any kind of CR/NL massaging
     * or 8th-bit stripping. We want bytes through untouched.      */
    tty.c_iflag &= ~(IXON | IXOFF | IXANY);
    tty.c_iflag &= ~(IGNBRK | BRKINT | PARMRK | ISTRIP
                     | INLCR  | IGNCR  | ICRNL);

    /* ---- Output flags (c_oflag) -------------------------------- */
    /* Raw output: no post-processing of bytes we transmit.        */
    tty.c_oflag &= ~OPOST;
    tty.c_oflag &= ~ONLCR;

    /* ---- Control characters (c_cc) ----------------------------- */
    /* VMIN = 0, VTIME = 0: read() returns immediately with whatever
     * is available (possibly zero bytes). The timeout is enforced
     * by select() rather than by the driver.                      */
    tty.c_cc[VMIN]  = 0;
    tty.c_cc[VTIME] = 0;

    /* Flush any stale data still sitting in kernel buffers before
     * we commit the new settings.                                 */
    if (tcflush(fd, TCIOFLUSH) != 0) {
        perror("tcflush");
        /* Not fatal; continue anyway. */
    }

    /* Commit. TCSANOW = apply immediately, do not wait for the
     * output queue to drain.                                      */
    if (tcsetattr(fd, TCSANOW, &tty) != 0) {
        perror("tcsetattr");
        return -1;
    }

    return 0;
}

/* ------------------------------------------------------------------ */
/* uart_write_all
 *
 * write(2) is allowed to perform a short write, especially on slow
 * serial links. This wrapper loops until the entire buffer has been
 * handed to the kernel, retrying on EINTR.
 *
 * Returns the total number of bytes written, or -1 on a hard error.
 * ------------------------------------------------------------------ */
static ssize_t uart_write_all(int fd, const void *buf, size_t len)
{
    const char *p = (const char *)buf;
    size_t      remaining = len;

    while (remaining > 0) {
        ssize_t n = write(fd, p, remaining);
        if (n < 0) {
            if (errno == EINTR) continue;   /* interrupted, retry  */
            perror("write");
            return -1;
        }
        p         += n;
        remaining -= (size_t)n;
    }
    return (ssize_t)len;
}

/* ------------------------------------------------------------------ */
/* uart_read_with_timeout
 *
 * Wait at most `timeout_sec` seconds for data to arrive on `fd`.
 * If data arrives, drain everything currently available and print
 * it to stdout (both as raw bytes and as a hex dump).
 *
 * Return values:
 *      >0  : number of bytes received
 *       0  : timed out, no data
 *      -1  : error
 * ------------------------------------------------------------------ */
static ssize_t uart_read_with_timeout(int fd, int timeout_sec)
{
    fd_set         readfds;
    struct timeval tv;
    unsigned char  buf[READ_BUF_SIZE];
    ssize_t        total = 0;

    for (;;) {
        FD_ZERO(&readfds);
        FD_SET(fd, &readfds);

        /* select() updates tv on Linux, so reset it each iteration
         * to keep the semantics "up to timeout_sec of total idle". */
        tv.tv_sec  = timeout_sec;
        tv.tv_usec = 0;

        int rv = select(fd + 1, &readfds, NULL, NULL, &tv);

        if (rv < 0) {
            if (errno == EINTR) continue;   /* signal, retry       */
            perror("select");
            return -1;
        }
        if (rv == 0) {
            /* Timeout. If we already received some data, that is a
             * successful (partial) read; otherwise report timeout. */
            if (total == 0) {
                printf("[timeout] no data received within %d s\n",
                       timeout_sec);
            }
            return total;
        }

        /* Data is ready. Drain the kernel buffer in one read().   */
        ssize_t n = read(fd, buf, sizeof(buf) - 1);
        if (n < 0) {
            if (errno == EINTR) continue;
            perror("read");
            return -1;
        }
        if (n == 0) {
            /* Should not normally happen on a serial device, but
             * handle it cleanly: treat as end-of-stream.          */
            break;
        }

        /* NUL-terminate so we can also print it as text, then echo
         * the bytes both ways for visibility.                     */
        buf[n] = '\0';
        printf("[recv %zd byte%s] \"%s\"\n",
               n, (n == 1 ? "" : "s"), (char *)buf);
        printf("    hex:");
        for (ssize_t i = 0; i < n; i++)
            printf(" %02X", buf[i]);
        printf("\n");

        total += n;

        /* Loop back into select() so we can collect any further
         * bytes that arrive within the timeout window. Comment out
         * this `continue` if you prefer to return after the first
         * successful read.                                        */
    }

    return total;
}

/* ------------------------------------------------------------------ */
/* main
 *
 * Glue: parse arguments, open the device, configure it, transmit
 * the test message, and then wait for a reply. Cleans up the file
 * descriptor on every exit path.
 * ------------------------------------------------------------------ */
int main(int argc, char *argv[])
{
    const char *device   = (argc > 1) ? argv[1] : DEFAULT_DEVICE;
    int         baudrate = (argc > 2) ? atoi(argv[2]) : DEFAULT_BAUDRATE;
    int         fd       = -1;
    int         exit_code = EXIT_FAILURE;

    printf("UART demo\n"
           "  device : %s\n"
           "  baud   : %d\n"
           "  format : 8N1, no flow control\n"
           "  timeout: %d s\n\n",
           device, baudrate, READ_TIMEOUT_SEC);

    /*
     * Open flags:
     *   O_RDWR     : we need both directions.
     *   O_NOCTTY   : do not make this terminal the controlling TTY
     *                of the process; prevents stray Ctrl-C on the
     *                line from killing us.
     *   O_NONBLOCK : open() itself returns immediately even if the
     *                modem-status lines are not asserted. We do NOT
     *                want non-blocking reads in general, so we clear
     *                that flag once the device is open.
     */
    fd = open(device, O_RDWR | O_NOCTTY | O_NONBLOCK);
    if (fd < 0) {
        /* Distinguish the most common failure modes for the user.  */
        switch (errno) {
            case ENOENT:
                fprintf(stderr,
                        "Error: device '%s' does not exist.\n", device);
                break;
            case EACCES:
                fprintf(stderr,
                        "Error: permission denied opening '%s'.\n"
                        "Hint:  add your user to the 'dialout' group "
                        "(Debian/Ubuntu) or 'uucp' (Arch/Fedora),\n"
                        "       or run with sudo.\n", device);
                break;
            case EBUSY:
                fprintf(stderr,
                        "Error: device '%s' is busy.\n", device);
                break;
            default:
                fprintf(stderr,
                        "Error opening '%s': %s\n",
                        device, strerror(errno));
        }
        return EXIT_FAILURE;
    }

    /* Clear O_NONBLOCK now that the device is open. We rely on
     * select() for I/O multiplexing, not on EAGAIN.               */
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0 || fcntl(fd, F_SETFL, flags & ~O_NONBLOCK) < 0) {
        perror("fcntl");
        goto cleanup;
    }

    /* Sanity check: is this actually a terminal device? */
    if (!isatty(fd)) {
        fprintf(stderr,
                "Error: '%s' is not a TTY/serial device.\n", device);
        goto cleanup;
    }

    /* Apply the line discipline configuration. */
    if (configure_uart(fd, baudrate) != 0) {
        fprintf(stderr, "Failed to configure UART.\n");
        goto cleanup;
    }

    /* ---- Transmit the test message ----------------------------- */
    const char *msg = TEST_MESSAGE;
    size_t      msg_len = strlen(msg);

    printf("Transmitting %zu bytes: \"", msg_len);
    for (size_t i = 0; i < msg_len; i++) {
        /* Show \r and \n as escapes for readability. */
        if      (msg[i] == '\r') printf("\\r");
        else if (msg[i] == '\n') printf("\\n");
        else                     putchar(msg[i]);
    }
    printf("\"\n");

    if (uart_write_all(fd, msg, msg_len) < 0) {
        fprintf(stderr, "Failed to transmit test message.\n");
        goto cleanup;
    }

    /* Block until the bytes have actually left the UART hardware.
     * Without this the program could close the fd while the FIFO
     * still holds data, especially at low baud rates.             */
    if (tcdrain(fd) != 0) {
        perror("tcdrain");
        /* Non-fatal; continue. */
    }

    /* ---- Wait for a reply -------------------------------------- */
    printf("\nWaiting up to %d second(s) for incoming data...\n",
           READ_TIMEOUT_SEC);

    ssize_t got = uart_read_with_timeout(fd, READ_TIMEOUT_SEC);
    if (got < 0) {
        fprintf(stderr, "Read failed.\n");
        goto cleanup;
    }

    printf("\nDone. Total received: %zd byte%s.\n",
           got, (got == 1 ? "" : "s"));
    exit_code = EXIT_SUCCESS;

cleanup:
    if (fd >= 0) {
        /* Best-effort flush, then close. We deliberately ignore the
         * return value of tcflush() during shutdown.              */
        tcflush(fd, TCIOFLUSH);
        close(fd);
    }
    return exit_code;
}
