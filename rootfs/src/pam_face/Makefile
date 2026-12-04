# pam_face 构建：make && make install
# 目标设备已装 linux-pam 头文件与 gcc，不需要 libtool。

CC      ?= cc
CFLAGS  ?= -O2 -Wall -Wextra -fPIC -fvisibility=hidden
LDFLAGS ?= -shared -Wl,-z,relro,-z,now
DESTDIR ?=
PAMDIR  ?= /usr/lib/security

pam_face.so: pam_face.c
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $<

install: pam_face.so
	install -Dm755 pam_face.so $(DESTDIR)$(PAMDIR)/pam_face.so

clean:
	rm -f pam_face.so

.PHONY: install clean
