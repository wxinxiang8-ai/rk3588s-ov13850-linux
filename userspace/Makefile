CC ?= gcc
RKAIQ_INC ?= /usr/include/rkaiq/common
KERNEL_UAPI ?=
CFLAGS ?= -Wall -Wextra -Werror -O2
LDFLAGS ?= -ldl

ifeq ($(strip $(KERNEL_UAPI)),)
INCFLAGS = -I$(RKAIQ_INC)
else
INCFLAGS = -idirafter $(KERNEL_UAPI) -idirafter $(KERNEL_UAPI)/linux
endif

PREFIX ?= /usr/local
SYSTEMD_DIR ?= /etc/systemd/system

.PHONY: all install clean

all: aiq-mainline-compat.so rkaiq-topology-check

aiq-mainline-compat.so: aiq-mainline-compat.c
	$(CC) $(CFLAGS) -fPIC -shared $(INCFLAGS) $< $(LDFLAGS) -o $@

rkaiq-topology-check: aiq-mainline-compat.c
	$(CC) $(CFLAGS) -DAIQ_TOPOLOGY_PROBE $(INCFLAGS) $< $(LDFLAGS) -o $@

install: all
	install -d $(DESTDIR)$(PREFIX)/lib
	install -d $(DESTDIR)$(PREFIX)/libexec
	install -d $(DESTDIR)$(PREFIX)/sbin
	install -d $(DESTDIR)$(SYSTEMD_DIR)/rkaiq_3A.service.d
	install -m 0755 aiq-mainline-compat.so $(DESTDIR)$(PREFIX)/lib/aiq-mainline-compat.so
	install -m 0755 rkaiq-topology-check $(DESTDIR)$(PREFIX)/libexec/rkaiq-topology-check
	install -m 0755 isp_mjpeg_server.py $(DESTDIR)$(PREFIX)/libexec/isp_mjpeg_server.py
	install -m 0755 rkaiq-mainline-start $(DESTDIR)$(PREFIX)/sbin/rkaiq-mainline-start
	install -m 0755 ov13850-capture $(DESTDIR)$(PREFIX)/sbin/ov13850-capture
	install -m 0755 ov13850-preview-start $(DESTDIR)$(PREFIX)/sbin/ov13850-preview-start
	install -m 0644 systemd/rkaiq-mainline.conf $(DESTDIR)$(SYSTEMD_DIR)/rkaiq_3A.service.d/mainline.conf

clean:
	rm -f aiq-mainline-compat.so rkaiq-topology-check
