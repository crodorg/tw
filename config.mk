# tw version
VERSION = 0.1

PREFIX = /usr/local
MANPREFIX = ${PREFIX}/share/man

CPPFLAGS = -D_XOPEN_SOURCE=700 -DVERSION=\"${VERSION}\"
CFLAGS = -std=c99 -pedantic -Wall -Wextra -Os ${CPPFLAGS}
LDFLAGS =
CC = cc
