/*
 * sys/termios.h for the Nintendo Switch (libnx) target
 *
 * newlib's <termios.h> is a stub wrapper that includes this missing
 * header. QEMU's chardevs (char-stdio.c, char-serial.c) use struct
 * termios + the tc* functions for terminal handling; neither chardev
 * is used in this build (-serial null), but both must compile. The
 * compat tc* functions fail with ENOTTY.
 *
 * Copyright (c) 2026 OpenNoah
 * SPDX-License-Identifier: MIT
 */

#ifndef _NX_COMPAT_SYS_TERMIOS_H
#define _NX_COMPAT_SYS_TERMIOS_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef unsigned long tcflag_t;
typedef unsigned char cc_t;
typedef unsigned long speed_t;

#define NCCS 19

/* input modes */
#define IGNBRK  0x0001
#define BRKINT  0x0002
#define IGNPAR  0x0004
#define PARMRK  0x0008
#define INPCK   0x0010
#define ISTRIP  0x0020
#define INLCR   0x0040
#define IGNCR   0x0080
#define ICRNL   0x0100
#define IXON    0x0400
#define IXOFF   0x1000
#define IXANY   0x0800

/* output modes */
#define OPOST   0x0001
#define ONLCR   0x0004
#define OCRNL   0x0010

/* control modes */
#define CSIZE   0x0030
#define CS5     0x0000
#define CS6     0x0010
#define CS7     0x0020
#define CS8     0x0030
#define CSTOPB  0x0040
#define CREAD   0x0080
#define PARENB  0x0100
#define PARODD  0x0200
#define HUPCL   0x0400
#define CLOCAL  0x0800

/* local modes */
#define ISIG    0x0001
#define ICANON  0x0002
#define ECHO    0x0008
#define ECHOE   0x0010
#define ECHOK   0x0020
#define ECHONL  0x0040
#define NOFLSH  0x0080
#define TOSTOP  0x0100
#define IEXTEN  0x8000

#define VMIN    6
#define VTIME   5
#define TCSANOW    0
#define TCSADRAIN  1
#define TCSAFLUSH  2
#define TCOOFF     0
#define TCOON      1
#define TCIOFF     2
#define TCION      3

struct termios {
    tcflag_t c_iflag;
    tcflag_t c_oflag;
    tcflag_t c_cflag;
    tcflag_t c_lflag;
    cc_t     c_line;
    cc_t     c_cc[NCCS];
    speed_t  c_ispeed;
    speed_t  c_ospeed;
};

int tcgetattr(int fd, struct termios *termios_p);
int tcsetattr(int fd, int optional_actions, const struct termios *termios_p);
int tcflow(int fd, int action);
int tcdrain(int fd);
int tcsendbreak(int fd, int duration);
speed_t cfgetispeed(const struct termios *termios_p);
speed_t cfgetospeed(const struct termios *termios_p);
int cfsetispeed(struct termios *termios_p, speed_t speed);
int cfsetospeed(struct termios *termios_p, speed_t speed);
void cfmakeraw(struct termios *termios_p);

#ifdef __cplusplus
}
#endif

#endif /* _NX_COMPAT_SYS_TERMIOS_H */