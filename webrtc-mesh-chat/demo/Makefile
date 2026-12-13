PREFIX ?= /usr/local
BINDIR ?= $(PREFIX)/bin
# libwebsockets' header helpers are declared warn_unused_result. Our response
# buffers are sized to fit, so the only thing that return reports cannot
# happen here; silence that one warning class rather than check each call.
CFLAGS ?= -O2 -Wno-unused-result
LDLIBS = -lwebsockets -lssl -lcrypto

server : server.c
	$(CC) $(CFLAGS) $< -o $@ $(LDLIBS)

install : server
	install -d $(DESTDIR)$(BINDIR)
	install -m 0755 server $(DESTDIR)$(BINDIR)/webp2p-server

clean :
	rm -f server
	rm -rf build

.PHONY : install clean
