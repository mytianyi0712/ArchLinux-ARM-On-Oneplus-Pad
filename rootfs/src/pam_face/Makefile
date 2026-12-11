# pam_face 构建：make && make install
# 目标设备已装 linux-pam 头文件与 gcc，不需要 libtool。

CC      ?= cc
CFLAGS  ?= -O2 -Wall -Wextra -fPIC -fvisibility=hidden
LDFLAGS ?= -shared -Wl,-z,relro,-z,now
DESTDIR ?=
PAMDIR  ?= /usr/lib/security

pam_face.so: pam_face.c
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $<

# The response parser is the one place where a wrong answer lets a non-match
# count as a match; test it on the build host, before anything ships.
selftest: pam_face.c
	$(CC) -O2 -Wall -Wextra -DPAM_FACE_SELFTEST -o pam_face-selftest pam_face.c \
		$(shell pkg-config --libs pam 2>/dev/null || echo -lpam)
	./pam_face-selftest
	test -f pam_face.so || $(MAKE) pam_face.so

install: pam_face.so
	install -Dm755 pam_face.so $(DESTDIR)$(PAMDIR)/pam_face.so

clean:
	rm -f pam_face.so pam_face-selftest

.PHONY: install clean selftest
