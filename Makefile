# tw - watch and drive transmission-daemon
# See LICENSE file for copyright and license details.

include config.mk

all: tw

config.h:
	cp config.def.h $@

tw: tw.c config.h config.mk
	${CC} ${CFLAGS} -o $@ tw.c ${LDFLAGS}

tw-test: tw.c config.h config.mk
	${CC} ${CFLAGS} -Wno-unused-function -Wno-unused-variable -DTWTEST -o $@ tw.c ${LDFLAGS}

test: tw tw-test
	./test/run

clean:
	rm -f tw tw-test

install: all
	mkdir -p ${DESTDIR}${PREFIX}/bin
	cp -f tw ${DESTDIR}${PREFIX}/bin
	chmod 755 ${DESTDIR}${PREFIX}/bin/tw
	mkdir -p ${DESTDIR}${MANPREFIX}/man1
	sed "s/VERSION/${VERSION}/g" <tw.1 >${DESTDIR}${MANPREFIX}/man1/tw.1
	chmod 644 ${DESTDIR}${MANPREFIX}/man1/tw.1

uninstall:
	rm -f ${DESTDIR}${PREFIX}/bin/tw ${DESTDIR}${MANPREFIX}/man1/tw.1

.PHONY: all test clean install uninstall
